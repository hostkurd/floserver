// Valkey for Redis on Linux and macOS (D39): its install, its config file,
// phpredis from the PHP build, and the service running the real Valkey when
// FLOSERVER_TEST_VALKEY names a Valkey install folder (one with
// bin/valkey-server, as the official archive has; skipped without it).

#ifndef _WIN32

#include "floserver/core/garnet.h"
#include "floserver/core/paths.h"
#include "floserver/core/php_pool.h"
#include "floserver/core/php_settings.h"
#include "floserver/core/process.h"
#include "floserver/core/project_registry.h"
#include "floserver/core/redis_service.h"
#include "test_util.h"

#include <doctest/doctest.h>

#include <thread>

using namespace floserver::core;
namespace fs = std::filesystem;
using namespace std::chrono_literals;

namespace {

void marker(const fs::path& dir, const std::string& name, const std::string& version) {
    fs::create_directories(dir);
    test_util::write_file(dir / ".floserver-runtime.json",
                          nlohmann::json{{"schema", 1}, {"name", name}, {"version", version},
                                         {"platform", std::string(current_platform())}, {"variant", ""},
                                         {"license", "BSD-3-Clause"}, {"sha256", std::string(64, 'a')}}
                              .dump());
}

template <class F>
bool eventually(F&& f, std::chrono::milliseconds limit = 20s) {
    const auto end = std::chrono::steady_clock::now() + limit;
    while (std::chrono::steady_clock::now() < end) {
        if (f()) {
            return true;
        }
        std::this_thread::sleep_for(50ms);
    }
    return f();
}

std::string talk(Port port, const std::string& bytes, std::size_t want, std::chrono::milliseconds limit = 30s) {
    const auto c = connect_loopback(port);
    if (!c) {
        return "(no connection)";
    }
    std::string got;
    if (send_all(*c, bytes)) {
        const auto deadline = std::chrono::steady_clock::now() + limit;
        for (;;) {
            const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now());
            if (left <= 0ms) {
                break;
            }
            const auto more = receive_some(*c, left);
            if (!more || more->empty()) {
                break;
            }
            got += *more;
            std::string copy = got;
            std::size_t n = 0;
            while (take_resp_reply(copy)) {
                ++n;
            }
            if (want > 0 && n >= want) {
                break;
            }
        }
    }
    close_socket(*c);
    return got;
}

std::vector<std::string> replies(std::string text) {
    std::vector<std::string> out;
    while (const auto r = take_resp_reply(text)) {
        out.push_back(std::string(1, r->type) + (r->null ? "(nil)" : r->text));
    }
    return out;
}

std::string valkey_cmdlines(const fs::path& data) {
    std::string out;
    std::error_code ec;
    for (fs::directory_iterator it("/proc", ec), end; !ec && it != end; it.increment(ec)) {
        std::string cmd = test_util::read_file(it->path() / "cmdline");
        std::replace(cmd.begin(), cmd.end(), '\0', ' ');
        if (cmd.find(data.string()) != std::string::npos && cmd.find("valkey-server") != std::string::npos) {
            out += cmd + "\n";
        }
    }
    return out;
}

}  // namespace

TEST_CASE("Valkey: its install, folder, config file and the server's name") {
    CHECK(kDefaultRedisServer == RedisServer::Valkey);
    CHECK(redis_server_name(RedisServer::Valkey) == "Valkey");
    CHECK(redis_server_runtime(RedisServer::Valkey) == "valkey");
    CHECK(redis_secret_name(RedisServer::Valkey) == "valkey/password");
    CHECK(redis_secret_name(RedisServer::Garnet) == "garnet/password");

    const test_util::TempDir tmp;
    const GarnetPaths p = valkey_paths(tmp.path());
    CHECK(p.dir == tmp.path() / "valkey");
    CHECK(p.config == p.dir / "valkey.conf");
    CHECK(p.socket == p.dir / "valkey.sock");
    CHECK(p.log == tmp.path() / "web" / "logs" / "valkey.log");
    CHECK(redis_paths(tmp.path(), RedisServer::Garnet).dir == tmp.path() / "garnet");

    // The official archive's layout, or bin/ at the top (FloServer's macOS build).
    const fs::path install = tmp.path() / "runtimes" / "valkey" / "9.2.1";
    CHECK_FALSE(valkey_server(install));
    test_util::write_file(install / "valkey-9.2.1-jammy-x86_64" / "bin" / "valkey-server", "x");
    test_util::write_file(install / "valkey-9.2.1-jammy-x86_64" / "share" / "LICENSE", "x");
    CHECK(valkey_server(install) == install / "valkey-9.2.1-jammy-x86_64" / "bin" / "valkey-server");
    const fs::path top = tmp.path() / "top";
    test_util::write_file(top / "bin" / "valkey-server", "x");
    CHECK(valkey_server(top) == top / "bin" / "valkey-server");

    // Its config: the socket and no TCP, the folder, the password (quoted),
    // the memory limit without eviction, nothing that runs code it loads.
    const GarnetPaths spaced = valkey_paths(tmp.path() / "a \"b\"");
    const std::string conf = valkey_config_text(spaced, "pw\"\\x", 64);
    CHECK(conf.find("port 0\n") != std::string::npos);
    std::string escaped;
    for (const char c : spaced.socket.string()) {
        escaped += c == '"' ? std::string("\\\"") : std::string(1, c);
    }
    CHECK(conf.find("unixsocket \"" + escaped + "\"\n") != std::string::npos);
    CHECK(conf.find("unixsocketperm 600\n") != std::string::npos);
    CHECK(conf.find("requirepass \"pw\\\"\\\\x\"\n") != std::string::npos);
    CHECK(conf.find("maxmemory 64mb\n") != std::string::npos);
    CHECK(conf.find("maxmemory-policy noeviction\n") != std::string::npos);
    CHECK(conf.find("save 300 1\n") != std::string::npos);
    CHECK(conf.find("enable-debug-command no\n") != std::string::npos);
    CHECK(conf.find("enable-module-command no\n") != std::string::npos);
    CHECK(conf.find("daemonize no\n") != std::string::npos);
}

TEST_CASE("phpredis off Windows: the PHP build's redis.so while Valkey is installed, loaded once (D39.5)") {
    const test_util::TempDir tmp;
    const fs::path php = runtimes_dir(tmp.path()) / "php" / "8.5.13-nts";
    marker(php, "php", "8.5.13");
    test_util::write_file(php / "ext" / "redis.so", "x");
    test_util::write_file(php / "ext" / "xdebug.so", "x");
    auto installed = list_installed(runtimes_dir(tmp.path()));
    CHECK(php_redis_extension(installed, "8.5.13", false).empty());  // no Valkey yet
    marker(runtimes_dir(tmp.path()) / "valkey" / "9.2.1", "valkey", "9.2.1");
    installed = list_installed(runtimes_dir(tmp.path()));
    CHECK(php_redis_extension(installed, "8.5.13", false) == php / "ext" / "redis.so");
    CHECK(php_redis_extension(installed, "8.4.1", false).empty());  // no such PHP

    // Turned on in the project's extensions too: still one line.
    PhpIniSettings s;
    s.series = "8.5";
    s.extensions = {"redis", "xdebug"};
    s.redis_extension = php / "ext" / "redis.so";
    const PhpIniResult made = make_php_ini(php, s, tmp.path() / "e.log");
    std::size_t lines = 0;
    for (std::size_t at = 0; (at = made.text.find("redis.so", at)) != std::string::npos; ++at) {
        ++lines;
    }
    CHECK(lines == 1);
    CHECK(made.text.find("xdebug.so") != std::string::npos);
    CHECK(made.missing.empty());
}

TEST_CASE("the real Valkey behind the service, when it's on this machine") {
    const auto source = get_env("FLOSERVER_TEST_VALKEY");
    if (!source) {
        MESSAGE("FLOSERVER_TEST_VALKEY isn't set; skipped");
        return;
    }
    const test_util::TempDir tmp;
    const fs::path& data = tmp.path();
    const fs::path install = runtimes_dir(data) / "valkey" / "9.2.1";
    fs::create_directories(install);
    fs::copy(*source, install, fs::copy_options::recursive);
    marker(install, "valkey", "9.2.1");

    AppConfig app;
    RedisSettings rs;
    rs.port = 26479;
    write_redis_settings(app, rs);
    std::string error;
    REQUIRE(save_app_config(app_config_file(data), app, error));
    RedisServiceConfig config;
    config.data_dir = data;
    config.idle_after = 2s;
    config.reload_every = 1s;
    config.first_bytes_limit = 2000ms;
    config.unkillable_limit = 3s;
    RedisService service(config, SecretStore(data));
    service.start();
    INFO(service.status().dump(2));
    REQUIRE(service.status()["state"] == "asleep");
    CHECK(service.status()["server"] == "valkey");
    CHECK_FALSE(service.status().contains("dotnet_version"));
    const auto port = service.port();
    REQUIRE(port);
    const auto password = service.password(error);
    REQUIRE(password);
    CHECK(SecretStore(data).read("valkey/password") == *password);
    const GarnetPaths paths = valkey_paths(data);
    CHECK((fs::status(paths.dir).permissions() & (fs::perms::group_all | fs::perms::others_all)) == fs::perms::none);
    CHECK((fs::status(paths.config).permissions() & (fs::perms::group_all | fs::perms::others_all)) == fs::perms::none);

    // A web page's request is closed before Valkey starts.
    CHECK(talk(*port, "POST / HTTP/1.1\r\nHost: x\r\n\r\nFLUSHALL\r\n", 0, 5s).empty());
    CHECK(service.status()["state"] == "asleep");
    auto r = replies(talk(*port, resp_command({"SET", "a", "1"}), 1));
    REQUIRE(r.size() == 1);
    CHECK(r[0].starts_with("-NOAUTH"));
    r = replies(talk(*port,
                     resp_command({"AUTH", *password}) + resp_command({"SET", "shop_k", "v1"}) +
                         resp_command({"GET", "shop_k"}) + resp_command({"CONFIG", "GET", "port"}) +
                         resp_command({"CONFIG", "GET", "maxmemory-policy"}),
                     9));
    REQUIRE(r.size() == 9);  // an array's count, then its items
    CHECK(r[1] == "+OK");
    CHECK(r[2] == "$v1");
    CHECK(r[3] == "*2");
    CHECK(r[5] == "$0");  // port 0: no TCP
    CHECK(r[8] == "$noeviction");
    // Its only argument is the config file: never the password.
    const std::string cmdline = valkey_cmdlines(data);
    CHECK_FALSE(cmdline.empty());
    CHECK(cmdline.find(*password) == std::string::npos);
    CHECK(test_util::read_file(paths.log).find(*password) == std::string::npos);
    CHECK(eventually([&] { return service.status()["keys"] == 1; }));

    // Asleep after the idle time, saved first; the key is back after waking.
    CHECK(eventually([&] { return service.status()["state"] == "asleep"; }));
    CHECK(valkey_cmdlines(data).empty());
    CHECK(fs::is_regular_file(paths.dir / "dump.rdb"));
    r = replies(talk(*port, resp_command({"AUTH", *password}) + resp_command({"GET", "shop_k"}), 2));
    REQUIRE(r.size() == 2);
    CHECK(r[1] == "$v1");

    // A new memory limit restarts it with the new file (the key stays).
    ServiceRefusal refusal;
    CHECK(service.set({{"keep_running", true}, {"memory_mb", 64}}, refusal));
    CHECK(eventually([&] { return test_util::read_file(paths.config).find("maxmemory 64mb") != std::string::npos; }));
    r = replies(talk(*port, resp_command({"AUTH", *password}) + resp_command({"CONFIG", "GET", "maxmemory"}) +
                                resp_command({"GET", "shop_k"}),
                     5));
    REQUIRE(r.size() == 5);
    CHECK(r[3] == "$67108864");
    CHECK(r[4] == "$v1");

    // Flush all: gone, and still gone after a sleep.
    CHECK(service.flush(refusal));
    CHECK(service.status()["keys"] == 0);
    CHECK(service.set({{"keep_running", false}}, refusal));
    CHECK(eventually([&] { return service.status()["state"] == "asleep"; }));
    r = replies(talk(*port, resp_command({"AUTH", *password}) + resp_command({"GET", "shop_k"}), 2));
    REQUIRE(r.size() == 2);
    CHECK(r[1] == "$(nil)");

    // A Lua script can't hold it: the service ends it (SCRIPT KILL).
    {
        const auto started = std::chrono::steady_clock::now();
        r = replies(talk(*port, resp_command({"AUTH", *password}) + resp_command({"EVAL", "while true do end", "0"}), 2, 40s));
        REQUIRE(r.size() == 2);
        CHECK(r[1].starts_with("-"));
        CHECK(std::chrono::steady_clock::now() - started < 30s);
        r = replies(talk(*port, resp_command({"AUTH", *password}) + resp_command({"PING"}), 2));
        REQUIRE(r.size() == 2);
        CHECK(r[1] == "+PONG");
    }
    // One that changed a key can't be killed: Valkey is stopped after the
    // limit (no save), the status says so, and the next client wakes it.
    {
        const auto started = std::chrono::steady_clock::now();
        (void)talk(*port, resp_command({"AUTH", *password}) +
                              resp_command({"EVAL", "redis.call('set','stuck','1') while true do end", "0"}),
                   2, 60s);
        CHECK(std::chrono::steady_clock::now() - started < 45s);
        CHECK(eventually([&] { return service.status().value("error", std::string()).find("ran too long") != std::string::npos; }));
        CHECK(service.status().value("save_error", std::string()).find("ran too long") != std::string::npos);
        r = replies(talk(*port, resp_command({"AUTH", *password}) + resp_command({"PING"}), 2));
        REQUIRE(r.size() == 2);
        CHECK(r[1] == "+PONG");
    }

    // Held for a removal: stopped, and connections are told so.
    {
        const RedisService::RemovalHold hold = service.hold_for_removal();
        CHECK(valkey_cmdlines(data).empty());
        r = replies(talk(*port, resp_command({"PING"}), 1));
        REQUIRE(r.size() == 1);
        CHECK(r[0].starts_with("-ERR Redis (Valkey) isn't available"));
    }
    service.stop();
    CHECK(valkey_cmdlines(data).empty());
}

TEST_CASE("Valkey not installed, or without its program: the status says why") {
    const test_util::TempDir tmp;
    RedisServiceConfig config;
    config.data_dir = tmp.path();
    RedisService none(config, SecretStore(tmp.path()));
    none.reload();
    CHECK(none.status()["state"] == "not_installed");
    ServiceRefusal refusal;
    CHECK_FALSE(none.flush(refusal));
    CHECK(refusal.message.find("flo install valkey") != std::string::npos);

    marker(runtimes_dir(tmp.path()) / "valkey" / "9.2.1", "valkey", "9.2.1");
    AppConfig app;
    RedisSettings rs;
    rs.port = 26491;
    write_redis_settings(app, rs);
    std::string error;
    REQUIRE(save_app_config(app_config_file(tmp.path()), app, error));
    RedisService broken(config, SecretStore(tmp.path()));
    broken.reload();
    const auto s = broken.status();
    CHECK(s["state"] == "failed");
    CHECK(s["error"].get<std::string>().find("bin/valkey-server is missing") != std::string::npos);
}

#endif
