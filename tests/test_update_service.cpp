// App updates (Q5): the service's check, download and cancel, with the
// runtimes' own list and downloader over a fake transport.

#include "floserver/core/paths.h"
#include "floserver/core/runtime_service.h"
#include "floserver/core/update_service.h"

#include "test_util.h"

#include <doctest/doctest.h>

#include <atomic>
#include <functional>
#include <thread>

using namespace floserver::core;
using namespace test_util;
using namespace std::chrono;

namespace {

const SigningKey kKey(0x46);
const std::string kKeyId = "update-test";
const ManifestSource kSource{"https://cdn.example.org/manifest.json", "https://cdn.example.org/manifest.json.sig"};

std::string msi_url(const std::string& version) {
    return "https://cdn.example.org/app/" + version + "/FloServer-" + version + "-x64.msi";
}

// The fake, except that an installer marked held sends its first bytes and
// then waits until the download is cancelled (or let go), as a slow line would.
class HoldingTransport final : public HttpTransport {
public:
    FakeTransport fake;
    std::atomic<bool> hold{false};
    std::atomic<bool> holding{false};  // a held download is waiting now

    HttpReply get(const std::string& url, const HttpLimits& limits, const HttpBody& body) override {
        if (!hold || !url.ends_with(".msi")) {
            return fake.get(url, limits, body);
        }
        bool sent = false;
        return fake.get(url, limits, [&](std::span<const std::uint8_t> chunk) {
            if (!sent) {
                sent = true;
                return body(chunk);
            }
            holding = true;
            while (hold && (limits.cancel == nullptr || !limits.cancel->load())) {
                std::this_thread::sleep_for(milliseconds(5));
            }
            holding = false;
            return body(chunk);
        });
    }
};

struct World {
    TempDir tmp;
    std::shared_ptr<HoldingTransport> transport = std::make_shared<HoldingTransport>();
    std::string msi = std::string("MSI installer bytes, ") + std::string(200, 'x');
    std::unique_ptr<RuntimeService> runtimes;
    std::int64_t sequence = 1;

    // The list, with `app` as its "app" entry (none when null), and `apps`
    // as its "apps" (none when null).
    void publish(const nlohmann::json& app, const nlohmann::json& apps = nullptr) {
        nlohmann::json doc = {{"schema", 1},
                              {"sequence", sequence++},
                              {"expires", "2026-12-01T00:00:00Z"},
                              {"runtimes", nlohmann::json::array()}};
        if (!app.is_null()) {
            doc["app"] = app;
        }
        if (!apps.is_null()) {
            doc["apps"] = apps;
        }
        const std::string bytes = doc.dump();
        transport->fake.serve(kSource.manifest_url, {200, bytes});
        transport->fake.serve(kSource.signature_url, {200, kKey.sign(bytes, kKeyId)});
    }

    [[nodiscard]] nlohmann::json app(const std::string& version, const std::string& bytes) const {
        return {{"version", version},
                {"platform", "windows-x86_64"},
                {"urls", {msi_url(version)}},
                {"size", bytes.size()},
                {"sha256", sha256_hex(bytes)},
                {"notes_url", "https://floserver.org/news/" + version}};
    }

    void serve_msi(const std::string& version, const std::string& bytes) {
        transport->fake.serve(msi_url(version), {200, bytes});
    }

    World() {
        RuntimeServiceConfig c;
        c.data_dir = tmp.path();
        c.platform = "windows-x64";
        c.keys = {{kKeyId, kKey.pub}};
        c.source = kSource;
        c.now = [] { return *parse_utc_time("2026-11-05T09:00:00Z"); };
        c.sleep = [](milliseconds) {};
        runtimes = std::make_unique<RuntimeService>(c, transport);
    }

    [[nodiscard]] UpdateServiceConfig config(milliseconds first_delay = hours{1}) const {
        UpdateServiceConfig c;
        c.data_dir = tmp.path();
        c.current_version = "1.1.0";
        RuntimeService* r = runtimes.get();
        c.fetch_list = [r](std::string& error) { return r->fresh_list(error); };
        c.now = [] { return *parse_utc_time("2026-11-05T09:12:00Z"); };
        c.first_delay = first_delay;
        return c;
    }

    [[nodiscard]] fs::path updates() const { return updates_dir(tmp.path()); }
};

// The status once `done` says so (within 5 s).
nlohmann::json wait_until(const UpdateService& u, const std::function<bool(const nlohmann::json&)>& done) {
    for (int i = 0; i < 500; ++i) {
        nlohmann::json s = u.status();
        if (done(s)) {
            return s;
        }
        std::this_thread::sleep_for(milliseconds(10));
    }
    FAIL("the update service didn't get there: " << u.status().dump());
    return {};
}

nlohmann::json wait_for_state(const UpdateService& u, const char* state) {
    return wait_until(u, [state](const nlohmann::json& s) { return s["state"] == state; });
}

// Checks, then waits for the check to end.
nlohmann::json check_and_wait(UpdateService& u, const char* state) {
    std::string error;
    REQUIRE(u.check(error));
    // A check that's asked is under way at once or within a moment.
    return wait_until(u, [state](const nlohmann::json& s) {
        return s["state"] == state && s.contains("last_checked");
    });
}

// Checks, then waits until that check has finished, as flo update does:
// the count of finished checks moves on.
nlohmann::json check_finished(UpdateService& u) {
    const auto before = u.status()["checks"].get<std::uint64_t>();
    std::string error;
    std::uint64_t wait_for = 0;
    REQUIRE(u.check(error, &wait_for));
    CHECK(wait_for == before + 1);  // nothing under way here
    return wait_until(u, [wait_for](const nlohmann::json& s) { return s["checks"].get<std::uint64_t>() >= wait_for; });
}

}  // namespace

TEST_CASE("updates: a newer app is downloaded, checked and kept ready") {
    World w;
    w.publish(w.app("1.2.0", w.msi));
    w.serve_msi("1.2.0", w.msi);
    // Left from before: an older installer, and one cut off mid-way.
    write_file(w.updates() / "FloServer-1.1.0-x64.msi", "old");
    write_file(w.updates() / "FloServer-1.2.0-x64.msi.part", "cut");

    UpdateService u(w.config(), w.transport);
    CHECK_FALSE(fs::exists(w.updates() / "FloServer-1.2.0-x64.msi.part"));  // gone at once
    nlohmann::json s = u.status();
    CHECK(s["state"] == "idle");
    CHECK(s["available"] == true);
    CHECK(s["current"] == "1.1.0");
    CHECK_FALSE(s.contains("last_checked"));

    u.start();
    s = check_and_wait(u, "ready");
    INFO(s.dump(2));
    CHECK(s["version"] == "1.2.0");
    CHECK(s["size"] == w.msi.size());
    CHECK(s["done"] == w.msi.size());
    CHECK(s["sha256"] == sha256_hex(w.msi));
    CHECK(s["notes_url"] == "https://floserver.org/news/1.2.0");
    CHECK(s["last_checked"] == "2026-11-05T09:12:00Z");
    CHECK_FALSE(s.contains("error"));
    const fs::path ready = w.updates() / "FloServer-1.2.0-x64.msi";
    CHECK(s["file"] == path_to_utf8(ready));
    CHECK(read_file(ready) == w.msi);
    // The stale installer went; only the ready one is there.
    CHECK_FALSE(fs::exists(w.updates() / "FloServer-1.1.0-x64.msi"));
    CHECK(std::distance(fs::directory_iterator(w.updates()), fs::directory_iterator()) == 1);
    CHECK(w.transport->fake.requests(msi_url("1.2.0")) == 1);

    // Checked again: the ready file is kept, not fetched again.
    s = check_and_wait(u, "ready");
    CHECK(w.transport->fake.requests(msi_url("1.2.0")) == 1);
    CHECK(read_file(ready) == w.msi);

    // Nothing to cancel once it's ready.
    CHECK_FALSE(u.cancel());
}

TEST_CASE("updates: nothing newer leaves nothing behind") {
    World w;
    UpdateService u(w.config(), w.transport);
    u.start();

    SUBCASE("a list without an app") {
        w.publish(nullptr);
    }
    SUBCASE("the same version") {
        w.publish(w.app("1.1.0", w.msi));
    }
    SUBCASE("an older version") {
        w.publish(w.app("1.0.9", w.msi));
    }
    SUBCASE("another platform's app") {
        nlohmann::json app = w.app("1.2.0", w.msi);
        app["platform"] = "windows-arm64";
        w.publish(app);
    }
    w.serve_msi("1.2.0", w.msi);
    // The installer this version came from, kept from before the update.
    write_file(w.updates() / "FloServer-1.1.0-x64.msi", w.msi);

    const nlohmann::json s = check_and_wait(u, "idle");
    INFO(s.dump(2));
    CHECK_FALSE(s.contains("version"));
    CHECK_FALSE(s.contains("file"));
    CHECK(s["last_checked"] == "2026-11-05T09:12:00Z");
    CHECK(fs::is_empty(w.updates()));
    CHECK(w.transport->fake.requests(msi_url("1.2.0")) == 0);
}

TEST_CASE("updates: a file that doesn't match the signed list isn't kept") {
    World w;
    w.publish(w.app("1.2.0", w.msi));
    w.serve_msi("1.2.0", w.msi + "tampered");
    UpdateService u(w.config(), w.transport);
    u.start();

    const nlohmann::json s = check_and_wait(u, "failed");
    INFO(s.dump(2));
    CHECK_FALSE(s.value("error", std::string()).empty());
    CHECK(s["version"] == "1.2.0");
    CHECK_FALSE(s.contains("file"));
    CHECK(fs::is_empty(w.updates()));
}

TEST_CASE("updates: a list that can't be had is a failed check, said plainly") {
    const World w;  // nothing served
    UpdateService u(w.config(), w.transport);
    u.start();
    std::string error;
    REQUIRE(u.check(error));
    const nlohmann::json s = wait_for_state(u, "failed");
    CHECK_FALSE(s.value("error", std::string()).empty());
    CHECK_FALSE(s.contains("last_checked"));  // never read
}

TEST_CASE("updates: cancel stops the download; only a check starts it again") {
    World w;
    w.publish(w.app("1.2.0", w.msi));
    w.serve_msi("1.2.0", w.msi);
    w.transport->hold = true;
    UpdateService u(w.config(), w.transport);
    u.start();
    std::string error;
    REQUIRE(u.check(error));

    nlohmann::json s = wait_until(u, [&](const nlohmann::json& j) { return j["state"] == "downloading" && w.transport->holding; });
    INFO(s.dump(2));
    CHECK(s["version"] == "1.2.0");
    CHECK(s["size"] == w.msi.size());
    CHECK(s["done"].get<std::uint64_t>() > 0);
    CHECK(s["done"].get<std::uint64_t>() < w.msi.size());
    CHECK_FALSE(s.contains("file"));
    // Asking again while it downloads changes nothing.
    REQUIRE(u.check(error));

    CHECK(u.cancel());
    s = wait_for_state(u, "idle");
    CHECK(s["version"] == "1.2.0");  // still offered, not downloaded
    CHECK_FALSE(s.contains("done"));
    CHECK(fs::is_empty(w.updates()));  // the .part went with it
    // Nothing starts again by itself.
    std::this_thread::sleep_for(milliseconds(100));
    CHECK(u.status()["state"] == "idle");
    CHECK(w.transport->fake.requests(msi_url("1.2.0")) == 1);
    CHECK_FALSE(u.cancel());

    // updates.check does.
    w.transport->hold = false;
    s = check_and_wait(u, "ready");
    CHECK(read_file(w.updates() / "FloServer-1.2.0-x64.msi") == w.msi);
    CHECK(w.transport->fake.requests(msi_url("1.2.0")) == 2);
}

TEST_CASE("updates: the first check comes by itself after the delay") {
    World w;
    w.publish(w.app("1.2.0", w.msi));
    w.serve_msi("1.2.0", w.msi);
    UpdateService u(w.config(milliseconds(0)), w.transport);
    u.start();
    const nlohmann::json s = wait_for_state(u, "ready");
    CHECK(s["version"] == "1.2.0");
}

TEST_CASE("updates: stopping during a download ends it at once") {
    World w;
    w.publish(w.app("1.2.0", w.msi));
    w.serve_msi("1.2.0", w.msi);
    w.transport->hold = true;
    auto u = std::make_unique<UpdateService>(w.config(), w.transport);
    u->start();
    std::string error;
    REQUIRE(u->check(error));
    wait_until(*u, [&](const nlohmann::json&) { return w.transport->holding.load(); });
    u.reset();  // stops and waits: the held transfer sees the cancel
    CHECK(fs::is_empty(w.updates()));
}

TEST_CASE("updates: none where there's no transport") {
    const World w;
    UpdateService u(w.config(), nullptr);
    u.start();
    const nlohmann::json s = u.status();
    CHECK(s["available"] == false);
    CHECK(s["state"] == "failed");
    CHECK(s["error"] == "updates aren't available on this platform yet");
    std::string error;
    CHECK_FALSE(u.check(error));
    CHECK(error == "updates aren't available on this platform yet");
    CHECK_FALSE(u.cancel());
}

TEST_CASE("updates: the installer's name") {
    CHECK(UpdateService::file_name("1.2.0") == "FloServer-1.2.0-x64.msi");
    CHECK(UpdateService::file_name("1.2.0", kAppPlatformLinux) == "FloServer-1.2.0-linux-x64.tar.gz");
}

TEST_CASE("updates (D36.13): Linux takes its package from \"apps\", never the Windows installer") {
    World w;
    const std::string package = std::string("tar.gz bytes, ") + std::string(300, 'y');
    const std::string url = "https://cdn.example.org/app/1.3.0/FloServer-1.3.0-linux-x64.tar.gz";
    const nlohmann::json package_entry = {{"version", "1.3.0"},
                                          {"platform", "linux-x86_64"},
                                          {"urls", {url}},
                                          {"size", package.size()},
                                          {"sha256", sha256_hex(package)}};
    w.transport->fake.serve(url, {200, package});
    w.serve_msi("1.4.0", w.msi);
    UpdateServiceConfig c = w.config();
    c.platform = std::string(kAppPlatformLinux);
    UpdateService u(c, w.transport);
    u.start();

    // Only a newer Windows installer: nothing for Linux.
    w.publish(w.app("1.4.0", w.msi));
    CHECK(u.status()["checks"] == 0);
    nlohmann::json s = check_finished(u);
    CHECK(s["state"] == "idle");
    CHECK_FALSE(s.contains("version"));
    CHECK(s["checks"] == 1);
    CHECK(w.transport->fake.requests(msi_url("1.4.0")) == 0);

    // Both: Linux downloads its own.
    w.publish(w.app("1.4.0", w.msi), nlohmann::json::array({package_entry}));
    s = check_finished(u);
    INFO(s.dump(2));
    CHECK(s["checks"] == 2);
    CHECK(s["state"] == "ready");
    CHECK(s["version"] == "1.3.0");
    const fs::path ready = w.updates() / "FloServer-1.3.0-linux-x64.tar.gz";
    CHECK(s["file"] == path_to_utf8(ready));
    CHECK(read_file(ready) == package);
    CHECK(w.transport->fake.requests(msi_url("1.4.0")) == 0);
}

TEST_CASE("updates: versions compare as numbers, 1.10.0 after 1.9.0") {
    World w;
    w.publish(w.app("1.10.0", w.msi));
    w.serve_msi("1.10.0", w.msi);
    UpdateServiceConfig c = w.config();
    c.current_version = "1.9.0";
    UpdateService u(c, w.transport);
    u.start();
    const nlohmann::json s = check_and_wait(u, "ready");
    CHECK(s["version"] == "1.10.0");
}

TEST_CASE("updates: an installer already here at the list's size and hash is used without downloading") {
    World w;
    w.publish(w.app("1.2.0", w.msi));
    w.serve_msi("1.2.0", w.msi);
    write_file(w.updates() / "FloServer-1.2.0-x64.msi", w.msi);
    UpdateService u(w.config(), w.transport);
    CHECK(u.status()["state"] == "idle");  // not trusted before a check has read the list
    u.start();
    const nlohmann::json s = check_and_wait(u, "ready");
    CHECK(s["file"] == path_to_utf8(w.updates() / "FloServer-1.2.0-x64.msi"));
    CHECK(w.transport->fake.requests(msi_url("1.2.0")) == 0);
}

TEST_CASE("updates: a reply of the wrong size isn't kept") {
    World w;
    w.publish(w.app("1.2.0", w.msi));
    UpdateService u(w.config(), w.transport);
    u.start();
    SUBCASE("shorter") {
        w.serve_msi("1.2.0", w.msi.substr(0, w.msi.size() - 1));
    }
    SUBCASE("longer") {
        w.serve_msi("1.2.0", w.msi + "x");
    }
    const nlohmann::json s = check_and_wait(u, "failed");
    CHECK_FALSE(s.contains("file"));
    CHECK(fs::is_empty(w.updates()));
}

TEST_CASE("updates: a check that can't read the list keeps a ready update") {
    World w;
    w.publish(w.app("1.2.0", w.msi));
    w.serve_msi("1.2.0", w.msi);
    std::atomic<int> fetched{0};
    UpdateServiceConfig c = w.config();
    const auto fetch = c.fetch_list;
    c.fetch_list = [&fetched, fetch](std::string& error) {
        auto list = fetch(error);
        ++fetched;
        return list;
    };
    UpdateService u(c, w.transport);
    u.start();
    check_and_wait(u, "ready");
    REQUIRE(fetched == 1);

    // Offline now.
    w.transport->fake.serve(kSource.manifest_url, {0, "", "no network"});
    std::string error;
    REQUIRE(u.check(error));
    wait_until(u, [&](const nlohmann::json&) { return fetched.load() == 2; });
    std::this_thread::sleep_for(milliseconds(20));
    const nlohmann::json s = u.status();
    INFO(s.dump(2));
    CHECK(s["state"] == "ready");
    CHECK(s["file"] == path_to_utf8(w.updates() / "FloServer-1.2.0-x64.msi"));
    CHECK(fs::exists(w.updates() / "FloServer-1.2.0-x64.msi"));
}
