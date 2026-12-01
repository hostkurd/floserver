// D39: Redis through Valkey on Linux in the list: the Valkey project's own
// Ubuntu 22.04 x86_64 archive, found from its GitHub releases, checked
// against its .sha256, and offered one series at a time.

#include "../tools/manifest-tool/build.h"
#include "../tools/manifest-tool/cleanup.h"
#include "../tools/manifest-tool/fetch.h"
#include "../tools/manifest-tool/publish.h"
#include "../tools/manifest-tool/updates.h"
#include "floserver/core/sha256.h"
#include "test_util.h"

#include <doctest/doctest.h>
#include <nlohmann/json.hpp>

using namespace floserver::manifest_tool;
using test_util::FakeTransport;
namespace fs = std::filesystem;

namespace {

constexpr std::string_view kPath = "valkey/9.2.1/valkey-9.2.1-jammy-x86_64.tar.gz";

std::string release(const std::string& tag, bool prerelease = false, bool draft = false) {
    return R"({"tag_name":")" + tag + R"(","prerelease":)" + (prerelease ? "true" : "false") + R"(,"draft":)" +
           (draft ? "true" : "false") + "}";
}

// Like valkey-io/valkey's releases on 30 Nov 2026, with a release candidate,
// a draft and odd tags that must never be taken.
std::string releases_json() {
    return "[" + release("9.2.1") + "," + release("9.2.0") + "," + release("9.3.0-rc1", true) + "," +
           release("9.3.0", false, /*draft=*/true) + "," + release("9.1.4") + "," + release("9.0.8") + "," +
           release("8.1.12") + "," + release("7.2.16") + "," + release("v9.9.9") + "," + release("9.4") + "," +
           release("10.0.0-rc2") + "," + R"("not an object")" + "]";
}

}  // namespace

TEST_CASE("publisher valkey: its CDN name, platform and licence") {
    const CdnPath p = describe_cdn_path(kPath);
    CHECK(p.listable);
    CHECK(p.runtime == "valkey");
    CHECK(p.version == "9.2.1");
    CHECK(p.platform == "linux-x64");
    CHECK(p.variant.empty());
    CHECK_FALSE(our_build(p));  // the Valkey project's file, not FloServer's
    CHECK(file_title("valkey", "9.2.1", "", "linux-x64") == "Valkey 9.2.1 (Linux)");

    // Its other builds are known and not listed; anything else is an error.
    for (const char* other : {"valkey/9.2.1/valkey-9.2.1-noble-x86_64.tar.gz", "valkey/9.2.1/valkey-9.2.1-jammy-arm64.tar.gz",
                              "valkey/9.2.1/valkey-9.2.1-noble-arm64.tar.gz"}) {
        INFO(other);
        const CdnPath o = describe_cdn_path(other);
        CHECK_FALSE(o.listable);
        CHECK(o.problem.find("another build of this release, not listed") != std::string::npos);
    }
    // A mistyped version folder or name is said as such, never as a source archive.
    for (const char* typo : {"valkey/9.2.0/valkey-9.2.1-jammy-x86_64.tar.gz", "valkey/9.2.1/valkey-9.2.1-focal-x86_64.tar.gz"}) {
        INFO(typo);
        const CdnPath o = describe_cdn_path(typo);
        CHECK_FALSE(o.listable);
        CHECK_FALSE(o.source);
        CHECK(o.problem.find("doesn't match a valkey") != std::string::npos);
    }
    CHECK(describe_cdn_path("valkey/9.2.1/valkey-9.2.1.tar.gz").problem.find("source archive") != std::string::npos);
    CHECK(describe_cdn_path("phpmyadmin/5.2.3/phpMyAdmin-5.2.3-source.tar.gz").problem.find("source archive") !=
          std::string::npos);
    CHECK_FALSE(describe_cdn_path("valkey/9.2.1/valkey-9.2.1-jammy-x86_64.zip").listable);
}

TEST_CASE("publisher valkey: the signed list carries it for Linux with its official address") {
    using nlohmann::json;
    const json report = {{"cdn", "https://cdn.floserver.org"},
                         {"files",
                          {json{{"path", std::string(kPath)},
                                {"size", 4194304},
                                {"sha256", std::string(64, 'a')},
                                {"result", "ok"}}}}};
    BuildOptions o;
    o.sequence = 20;
    o.days = 30;
    o.now = *floserver::core::parse_utc_time("2026-11-30T12:00:00Z");
    const auto r = build_manifest(report.dump(), o);
    const std::string first_error = r.errors.empty() ? std::string() : r.errors.front();
    INFO(first_error);
    REQUIRE(r.errors.empty());
    const auto doc = json::parse(*r.manifest_json);
    REQUIRE(doc["runtimes"].size() == 1);
    const auto& v = doc["runtimes"][0];
    CHECK(v["name"] == "valkey");
    CHECK(v["platform"] == "linux-x64");
    CHECK(v["license"] == "BSD-3-Clause");
    CHECK(v["archive"] == "tar.gz");
    CHECK(v["urls"] == json::array({"https://cdn.floserver.org/valkey/9.2.1/valkey-9.2.1-jammy-x86_64.tar.gz",
                                    "https://download.valkey.io/releases/valkey-9.2.1-jammy-x86_64.tar.gz"}));
}

TEST_CASE("publisher valkey: the newest stable version of each series, never a release candidate") {
    const auto found = parse_valkey_releases(releases_json());
    std::map<std::string, std::string> by;
    for (const UpstreamVersion& u : found) {
        by[u.series] = u.version;
    }
    CHECK(by == std::map<std::string, std::string>{
                    {"9.2", "9.2.1"}, {"9.1", "9.1.4"}, {"9.0", "9.0.8"}, {"8.1", "8.1.12"}, {"7.2", "7.2.16"}});
    CHECK(parse_valkey_releases("not json").empty());
    CHECK(parse_valkey_releases(R"({"tag_name":"9.2.1"})").empty());
}

TEST_CASE("publisher valkey: asked for in every list, from its own releases") {
    // Never listed yet: its key is there, empty, so Updates offers it.
    const auto l = listed_from_paths({"php/8.5.13/php-8.5.13-1-nts-Win32-vs17-x64.zip"});
    REQUIRE(l.contains("valkey@linux-x64"));
    CHECK(l.at("valkey@linux-x64").empty());
    CHECK_FALSE(l.contains("valkey"));
    CHECK(listed_from_paths({std::string(kPath)}).at("valkey@linux-x64") == std::vector<std::string>{"9.2.1"});
    CHECK(official_on("valkey", "linux-x64"));
    CHECK(ours_on("valkey", "macos-arm64"));
    CHECK_FALSE(official_on("php", "linux-x64"));
    CHECK(runtimes_to_ask({{"valkey@linux-x64", {}}}) == 1);

    // Each series' newest tag, up to the highest tag with a stable release
    // (9.2.2 is tagged, not released yet): never a release candidate. Older
    // lines released after newer ones don't matter (GitHub's "latest").
    FakeTransport http;
    const std::string tags = "https://api.github.com/repos/valkey-io/valkey/git/matching-refs/tags/?per_page=100";
    http.serve(tags, {200, R"([{"ref":"refs/tags/9.2.1"},{"ref":"refs/tags/9.2.0"},
        {"ref":"refs/tags/9.3.0-rc1"},{"ref":"refs/tags/9.2.2"},{"ref":"refs/tags/9.1.4"},{"ref":"refs/tags/9.0.8"},
        {"ref":"refs/tags/8.1.12"},{"ref":"refs/tags/7.2.16"},{"ref":"refs/tags/v9.9.9"}])"});
    http.serve("https://api.github.com/repos/valkey-io/valkey/releases/tags/9.2.2", {404, ""});
    http.serve("https://api.github.com/repos/valkey-io/valkey/releases/tags/9.2.1",
               {200, R"({"tag_name":"9.2.1","prerelease":false,"draft":false})"});
    const auto answer = find_updates(http, {{"valkey@linux-x64", {}}}, nullptr, {}, "");
    REQUIRE(answer.contains("valkey@linux-x64"));
    CHECK(answer.at("valkey@linux-x64").problem.empty());
    std::map<std::string, std::string> by;
    for (const UpstreamVersion& u : answer.at("valkey@linux-x64").versions) {
        by[u.series] = u.version;
    }
    CHECK(by == std::map<std::string, std::string>{
                    {"9.2", "9.2.1"}, {"9.1", "9.1.4"}, {"9.0", "9.0.8"}, {"8.1", "8.1.12"}, {"7.2", "7.2.16"}});
}

TEST_CASE("publisher valkey: 9.2 first, then patches and only newer series") {
    std::map<std::string, FinderAnswer> found;
    found["valkey@linux-x64"].versions = parse_valkey_releases(releases_json());
    const auto rows_for = [&](std::vector<std::string> listed) {
        std::map<std::string, UpdateRow> by;
        for (UpdateRow& r : compare_updates({{"valkey@linux-x64", std::move(listed)}}, found)) {
            by[r.series] = std::move(r);
        }
        return by;
    };
    SUBCASE("none listed: 9.2 alone, as a new series, not ticked") {
        const auto by = rows_for({});
        REQUIRE(by.size() == 1);
        REQUIRE(by.contains("9.2"));
        CHECK(by.at("9.2").kind == UpdateKind::NewSeries);
        CHECK(by.at("9.2").latest == "9.2.1");
        CHECK(by.at("9.2").title == "Valkey 9.2 (Linux)");
        CHECK_FALSE(by.at("9.2").ticked);
    }
    SUBCASE("9.2.0 listed: 9.2.1 is an update, ticked") {
        const auto by = rows_for({"9.2.0"});
        REQUIRE(by.size() == 1);
        CHECK(by.at("9.2").kind == UpdateKind::Update);
        CHECK(by.at("9.2").ticked);
    }
    SUBCASE("9.2.1 listed and 9.3.0 out: 9.3 is offered, older series never") {
        found["valkey@linux-x64"].versions.push_back({"9.3", "9.3.0"});
        const auto by = rows_for({"9.2.1"});
        REQUIRE(by.size() == 2);
        CHECK(by.at("9.2").kind == UpdateKind::UpToDate);
        CHECK(by.at("9.3").kind == UpdateKind::NewSeries);
    }
    SUBCASE("one series at a time: of 9.3 and 10.0, only 10.0 is offered") {
        found["valkey@linux-x64"].versions.push_back({"9.3", "9.3.0"});
        found["valkey@linux-x64"].versions.push_back({"10.0", "10.0.1"});
        const auto listed_92 = rows_for({"9.2.1"});
        REQUIRE(listed_92.size() == 2);
        CHECK(listed_92.at("10.0").kind == UpdateKind::NewSeries);
        CHECK_FALSE(listed_92.contains("9.3"));
        const auto none = rows_for({});
        REQUIRE(none.size() == 1);
        CHECK(none.at("10.0").kind == UpdateKind::NewSeries);
    }
}

TEST_CASE("publisher valkey: fetched from download.valkey.io and checked against its .sha256") {
    UpdateRow row;
    row.runtime = "valkey@linux-x64";
    row.series = "9.2";
    row.latest = "9.2.1";
    FakeTransport http;  // nothing is asked to plan it
    const FetchPlan plan = plan_fetch(http, row, {});
    CHECK(plan.problem.empty());
    CHECK(plan.title == "Valkey 9.2.1 (Linux)");
    REQUIRE(plan.files.size() == 1);
    CHECK(plan.files[0].url == "https://download.valkey.io/releases/valkey-9.2.1-jammy-x86_64.tar.gz");
    CHECK(plan.files[0].cdn_path == kPath);

    const OfficialSource s = official_source(kPath);
    CHECK(s.kind == OfficialSource::Kind::Sums);
    CHECK(s.name == "valkey-9.2.1-jammy-x86_64.tar.gz");
    REQUIRE(s.urls.size() == 1);
    CHECK(s.urls[0] == "https://download.valkey.io/releases/valkey-9.2.1-jammy-x86_64.tar.gz.sha256");

    const test_util::TempDir dir;
    const std::string body = "valkey for linux";
    http.serve(plan.files[0].url, {200, body});
    SUBCASE("the same as its .sha256: kept") {
        http.serve(s.urls[0], {200, floserver::core::to_hex(floserver::core::sha256(body)) +
                                        "  valkey-9.2.1-jammy-x86_64.tar.gz\n"});
        const FetchResult r = fetch_files(http, plan, dir.path());
        CHECK(r.problem.empty());
        CHECK(fs::exists(dir.path() / "valkey" / "9.2.1" / "valkey-9.2.1-jammy-x86_64.tar.gz"));
    }
    SUBCASE("different: deleted") {
        http.serve(s.urls[0], {200, floserver::core::to_hex(floserver::core::sha256("x")) +
                                        "  valkey-9.2.1-jammy-x86_64.tar.gz\n"});
        const FetchResult r = fetch_files(http, plan, dir.path());
        CHECK(r.problem.find("DIFFERENT") != std::string::npos);
        CHECK_FALSE(fs::exists(dir.path() / "valkey" / "9.2.1" / "valkey-9.2.1-jammy-x86_64.tar.gz"));
    }
}

TEST_CASE("publisher valkey: added to the list beside Windows' Garnet, never an orphan") {
    const AddResult added = new_file(std::string(kPath), "https://cdn.floserver.org", {});
    REQUIRE_MESSAGE(added.file, added.error);
    CHECK(added.file->title == "Valkey 9.2.1 (Linux)");
    // One platform only: no warning about platforms that differ.
    CHECK(platform_gaps({std::string(kPath), "garnet/1.0.90/win-x64-based-readytorun.zip"}).empty());
    // A newer patch replaces it.
    PublishFile listed = *added.file;
    listed.published = true;
    const ListChange c = add_to_list({listed}, {"valkey/9.2.2/valkey-9.2.2-jammy-x86_64.tar.gz"});
    CHECK(c.problems.empty());
    REQUIRE(c.files.size() == 1);
    CHECK(c.files[0].path == "valkey/9.2.2/valkey-9.2.2-jammy-x86_64.tar.gz");
    CHECK(c.left_out == std::vector<std::string>{std::string(kPath)});
    // A new series replaces the older one too: one series at a time (D39).
    PublishFile listed_922 = c.files[0];
    listed_922.published = true;
    const ListChange next = add_to_list({listed_922}, {"valkey/9.3.0/valkey-9.3.0-jammy-x86_64.tar.gz"});
    CHECK(next.problems.empty());
    REQUIRE(next.files.size() == 1);
    CHECK(next.files[0].path == "valkey/9.3.0/valkey-9.3.0-jammy-x86_64.tar.gz");
    CHECK(next.left_out == std::vector<std::string>{"valkey/9.2.2/valkey-9.2.2-jammy-x86_64.tar.gz"});
    // Ticked together, the patch of the older series is refused, in either order.
    for (const std::vector<std::string>& order :
         {std::vector<std::string>{"valkey/9.3.0/valkey-9.3.0-jammy-x86_64.tar.gz", "valkey/9.2.3/valkey-9.2.3-jammy-x86_64.tar.gz"},
          std::vector<std::string>{"valkey/9.2.3/valkey-9.2.3-jammy-x86_64.tar.gz", "valkey/9.3.0/valkey-9.3.0-jammy-x86_64.tar.gz"}}) {
        const ListChange both = add_to_list({listed_922}, order);
        REQUIRE(both.files.size() == 1);
        CHECK(both.files[0].path == "valkey/9.3.0/valkey-9.3.0-jammy-x86_64.tar.gz");
        if (order[0].starts_with("valkey/9.3.0")) {
            REQUIRE(both.problems.size() == 1);
            CHECK(both.problems[0].find("one series at a time") != std::string::npos);
        }
    }
    // PHP's series still stay side by side.
    CHECK_FALSE(one_series_at_a_time("php"));
}
