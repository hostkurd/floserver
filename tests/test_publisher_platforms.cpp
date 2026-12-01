// D40: every runtime FloServer lists on Linux and macOS, in the Publisher:
// the catalog, where Updates asks, what Get selected downloads and what each
// download is checked against.

#include "../tools/manifest-tool/build.h"
#include "../tools/manifest-tool/fetch.h"
#include "../tools/manifest-tool/publish.h"
#include "../tools/manifest-tool/updates.h"
#include "test_util.h"

#include <doctest/doctest.h>

using namespace floserver::manifest_tool;
using test_util::FakeTransport;

namespace {

struct Expect {
    const char* path;
    const char* runtime;
    const char* platform;
    const char* variant;
    const char* title;
    bool ours;
};

// One CDN name for each runtime and platform of D40 (and the earlier Linux ones).
constexpr Expect kNames[] = {
    {"php/8.5.13/php-8.5.13-1-linux-x64.tar.gz", "php", "linux-x64", "nts", "PHP 8.5.13 (Linux)", true},
    {"nginx/1.30.8/nginx-1.30.8-1-linux-x64.tar.gz", "nginx", "linux-x64", "", "nginx 1.30.8 (Linux)", true},
    {"apache/2.4.66/apache-2.4.66-1-linux-x64.tar.gz", "apache", "linux-x64", "", "Apache 2.4.66 (Linux)", true},
    {"postgresql/18.1/postgresql-18.1-2-linux-x64.tar.gz", "postgresql", "linux-x64", "", "PostgreSQL 18.1 (Linux)", true},
    {"valkey/9.2.1/valkey-9.2.1-jammy-x86_64.tar.gz", "valkey", "linux-x64", "", "Valkey 9.2.1 (Linux)", false},
    {"mariadb/11.4.9/mariadb-11.4.9-linux-systemd-x86_64.tar.gz", "mariadb", "linux-x64", "", "MariaDB 11.4.9 (Linux)", false},
    {"mysql/8.4.13/mysql-8.4.13-linux-glibc2.28-x86_64-minimal.tar.xz", "mysql", "linux-x64", "", "MySQL 8.4.13 (Linux)", false},
    {"node/24.11.1/node-v24.11.1-linux-x64.tar.gz", "node", "linux-x64", "", "Node.js 24.11.1 (Linux)", false},
    {"bun/1.4.3/bun-linux-x64.zip", "bun", "linux-x64", "", "Bun 1.4.3 (Linux)", false},
    {"bun/1.4.3/bun-linux-x64-baseline.zip", "bun", "linux-x64", "baseline", "Bun 1.4.3 baseline (Linux)", false},
    {"deno/2.9.8/deno-x86_64-unknown-linux-gnu.zip", "deno", "linux-x64", "", "Deno 2.9.8 (Linux)", false},
    {"python/3.13.18/cpython-3.13.18-20261026-x86_64-unknown-linux-gnu-install_only_stripped.tar.gz", "python",
     "linux-x64", "", "Python 3.13.18 (Linux)", false},
    {"mailpit/1.32.0/mailpit-linux-amd64.tar.gz", "mailpit", "linux-x64", "", "Mailpit 1.32.0 (Linux)", false},
    {"php/8.5.13/php-8.5.13-1-macos-arm64.tar.gz", "php", "macos-arm64", "nts", "PHP 8.5.13 (macOS)", true},
    {"nginx/1.30.8/nginx-1.30.8-1-macos-arm64.tar.gz", "nginx", "macos-arm64", "", "nginx 1.30.8 (macOS)", true},
    {"apache/2.4.66/apache-2.4.66-1-macos-arm64.tar.gz", "apache", "macos-arm64", "", "Apache 2.4.66 (macOS)", true},
    {"postgresql/18.1/postgresql-18.1-1-macos-arm64.tar.gz", "postgresql", "macos-arm64", "", "PostgreSQL 18.1 (macOS)", true},
    {"mariadb/11.4.9/mariadb-11.4.9-1-macos-arm64.tar.gz", "mariadb", "macos-arm64", "", "MariaDB 11.4.9 (macOS)", true},
    {"valkey/9.2.1/valkey-9.2.1-1-macos-arm64.tar.gz", "valkey", "macos-arm64", "", "Valkey 9.2.1 (macOS)", true},
    {"mysql/8.4.13/mysql-8.4.13-macos15-arm64.tar.gz", "mysql", "macos-arm64", "", "MySQL 8.4.13 (macOS)", false},
    {"node/24.11.1/node-v24.11.1-darwin-arm64.tar.gz", "node", "macos-arm64", "", "Node.js 24.11.1 (macOS)", false},
    {"bun/1.4.3/bun-darwin-aarch64.zip", "bun", "macos-arm64", "", "Bun 1.4.3 (macOS)", false},
    {"deno/2.9.8/deno-aarch64-apple-darwin.zip", "deno", "macos-arm64", "", "Deno 2.9.8 (macOS)", false},
    {"python/3.13.18/cpython-3.13.18-20261026-aarch64-apple-darwin-install_only_stripped.tar.gz", "python",
     "macos-arm64", "", "Python 3.13.18 (macOS)", false},
    {"mailpit/1.32.0/mailpit-darwin-arm64.tar.gz", "mailpit", "macos-arm64", "", "Mailpit 1.32.0 (macOS)", false},
};

std::string release_json(const std::string& tag, const std::string& asset) {
    return R"({"tag_name":")" + tag + R"(","draft":false,"prerelease":false,"assets":[{"name":")" + asset +
           R"(","browser_download_url":"https://github.com/hostkurd/floserver-runtimes/releases/download/)" + tag + "/" +
           asset + R"("}]})";
}

const std::string kGz = std::string("\x1f\x8b\x08\x00", 4) + "gzip";
const std::string kXz = std::string("\xfd\x37\x7a\x58\x5a\x00", 6) + "xz";

UpdateRow row_of(const std::string& key, const std::string& latest) {
    UpdateRow r;
    r.runtime = key;
    r.latest = latest;
    return r;
}

}  // namespace

TEST_CASE("publisher platforms: every Linux and macOS name, its platform, title and source") {
    for (const Expect& e : kNames) {
        INFO(e.path);
        const CdnPath p = describe_cdn_path(e.path);
        REQUIRE_MESSAGE(p.listable, p.problem);
        CHECK(p.runtime == e.runtime);
        CHECK(p.platform == e.platform);
        CHECK(p.variant == e.variant);
        CHECK(file_title(p.runtime, p.version, p.variant, p.platform) == e.title);
        CHECK(listed_on(e.runtime, e.platform));
        CHECK(ours_on(e.runtime, e.platform) == e.ours);
        CHECK(official_on(e.runtime, e.platform) == !e.ours);
        CHECK(our_build(p).has_value() == e.ours);
        // Each has an official checksum or download to be compared with.
        const OfficialSource s = official_source(e.path);
        CHECK(s.kind != OfficialSource::Kind::Unknown);
        CHECK_FALSE(s.urls.empty());
    }
    // Not listed: Garnet off Windows, MariaDB's and Valkey's own macOS names,
    // other processors, MySQL's full and debug builds.
    for (const char* other : {"mariadb/11.4.9/mariadb-11.4.9-macos-arm64.tar.gz", "node/24.11.1/node-v24.11.1-linux-arm64.tar.gz",
                              "node/24.11.1/node-v24.11.1-darwin-x64.tar.gz", "mysql/8.4.13/mysql-8.4.13-linux-glibc2.28-x86_64.tar.xz",
                              "php/8.5.13/php-8.5.13-1-linux-arm64.tar.gz", "apache/2.4.66/apache-2.4.66-linux-x64.tar.gz",
                              "mailpit/1.32.0/mailpit-darwin-amd64.tar.gz"}) {
        INFO(other);
        CHECK_FALSE(describe_cdn_path(other).listable);
    }
    CHECK_FALSE(listed_on("garnet", "linux-x64"));
    CHECK_FALSE(listed_on("mariadb", "macos-x64"));
}

TEST_CASE("publisher platforms: each download is checked as the project publishes it") {
    using Kind = OfficialSource::Kind;
    const auto source = [](const char* path) { return official_source(path); };

    const auto node = source("node/24.11.1/node-v24.11.1-darwin-arm64.tar.gz");
    CHECK(node.kind == Kind::Sums);
    CHECK(node.urls == std::vector<std::string>{"https://nodejs.org/dist/v24.11.1/SHASUMS256.txt"});

    const auto bun = source("bun/1.4.3/bun-linux-x64-baseline.zip");
    CHECK(bun.kind == Kind::Sums);
    CHECK(bun.name == "bun-linux-x64-baseline.zip");
    CHECK(bun.urls == std::vector<std::string>{"https://github.com/oven-sh/bun/releases/download/bun-v1.4.3/SHASUMS256.txt"});

    // Deno's Linux and macOS checksum files are "<hash>  <file>", Windows' a PowerShell print.
    const auto deno = source("deno/2.9.8/deno-x86_64-unknown-linux-gnu.zip");
    CHECK(deno.kind == Kind::Sums);
    CHECK_FALSE(deno.powershell_print);
    CHECK(deno.urls == std::vector<std::string>{
                           "https://github.com/denoland/deno/releases/download/v2.9.8/deno-x86_64-unknown-linux-gnu.zip.sha256sum"});
    CHECK(source("deno/2.9.8/deno-x86_64-pc-windows-msvc.zip").powershell_print);
    const std::string deno_sum = "e890975bc2549807bbcc0b584ffafda72cc7c93349dd99c80483dd784f6c4609  deno-x86_64-unknown-linux-gnu.zip\n";
    CHECK(find_official_hash(deno_sum, deno.name, deno.powershell_print) ==
          "e890975bc2549807bbcc0b584ffafda72cc7c93349dd99c80483dd784f6c4609");

    const auto python = source("python/3.13.18/cpython-3.13.18-20261026-aarch64-apple-darwin-install_only_stripped.tar.gz");
    CHECK(python.kind == Kind::Sums);
    CHECK(python.name == "cpython-3.13.18+20261026-aarch64-apple-darwin-install_only_stripped.tar.gz");
    CHECK(python.urls == std::vector<std::string>{
                             "https://github.com/astral-sh/python-build-standalone/releases/download/20261026/SHA256SUMS"});

    const auto maria = source("mariadb/11.4.9/mariadb-11.4.9-linux-systemd-x86_64.tar.gz");
    CHECK(maria.kind == Kind::Sums);
    CHECK(maria.urls == std::vector<std::string>{
                            "https://archive.mariadb.org/mariadb-11.4.9/bintar-linux-systemd-x86_64/sha256sums.txt"});

    // Oracle publishes no SHA-256: the download itself, current or archived.
    const auto mysql = source("mysql/8.4.13/mysql-8.4.13-macos15-arm64.tar.gz");
    CHECK(mysql.kind == Kind::Original);
    CHECK(mysql.urls == std::vector<std::string>{"https://cdn.mysql.com/Downloads/MySQL-8.4/mysql-8.4.13-macos15-arm64.tar.gz",
                                                 "https://cdn.mysql.com/archives/mysql-8.4/mysql-8.4.13-macos15-arm64.tar.gz"});

    const auto mailpit = source("mailpit/1.32.0/mailpit-linux-amd64.tar.gz");
    CHECK(mailpit.kind == Kind::Original);
    CHECK(mailpit.urls == std::vector<std::string>{
                              "https://github.com/axllent/mailpit/releases/download/v1.32.0/mailpit-linux-amd64.tar.gz"});

    // Ours: the release's .sha256 beside its asset.
    const auto apache = source("apache/2.4.66/apache-2.4.66-3-macos-arm64.tar.gz");
    CHECK(apache.kind == Kind::Sums);
    CHECK(apache.name == "apache-2.4.66-macos-arm64.tar.gz");
    CHECK(apache.urls == std::vector<std::string>{"https://github.com/hostkurd/floserver-runtimes/releases/download/"
                                                  "apache-2.4.66-3/apache-2.4.66-macos-arm64.tar.gz.sha256"});
}

TEST_CASE("publisher platforms: Get selected downloads each project's file") {
    FakeTransport http;
    struct Plan {
        const char* key;
        const char* latest;
        std::vector<std::string> urls;
        std::vector<std::string> paths;
        const char* title;
    };
    const std::vector<Plan> plans = {
        {"node@linux-x64", "24.11.1", {"https://nodejs.org/dist/v24.11.1/node-v24.11.1-linux-x64.tar.gz"},
         {"node/24.11.1/node-v24.11.1-linux-x64.tar.gz"}, "Node.js 24.11.1 (Linux)"},
        {"node@macos-arm64", "24.11.1", {"https://nodejs.org/dist/v24.11.1/node-v24.11.1-darwin-arm64.tar.gz"},
         {"node/24.11.1/node-v24.11.1-darwin-arm64.tar.gz"}, "Node.js 24.11.1 (macOS)"},
        {"bun@linux-x64", "1.4.3",
         {"https://github.com/oven-sh/bun/releases/download/bun-v1.4.3/bun-linux-x64.zip",
          "https://github.com/oven-sh/bun/releases/download/bun-v1.4.3/bun-linux-x64-baseline.zip"},
         {"bun/1.4.3/bun-linux-x64.zip", "bun/1.4.3/bun-linux-x64-baseline.zip"}, "Bun 1.4.3 (Linux)"},
        {"bun@macos-arm64", "1.4.3", {"https://github.com/oven-sh/bun/releases/download/bun-v1.4.3/bun-darwin-aarch64.zip"},
         {"bun/1.4.3/bun-darwin-aarch64.zip"}, "Bun 1.4.3 (macOS)"},
        {"deno@macos-arm64", "2.9.8", {"https://github.com/denoland/deno/releases/download/v2.9.8/deno-aarch64-apple-darwin.zip"},
         {"deno/2.9.8/deno-aarch64-apple-darwin.zip"}, "Deno 2.9.8 (macOS)"},
        {"mailpit@linux-x64", "1.32.0", {"https://github.com/axllent/mailpit/releases/download/v1.32.0/mailpit-linux-amd64.tar.gz"},
         {"mailpit/1.32.0/mailpit-linux-amd64.tar.gz"}, "Mailpit 1.32.0 (Linux)"},
        {"mariadb@linux-x64", "11.4.9",
         {"https://archive.mariadb.org/mariadb-11.4.9/bintar-linux-systemd-x86_64/mariadb-11.4.9-linux-systemd-x86_64.tar.gz"},
         {"mariadb/11.4.9/mariadb-11.4.9-linux-systemd-x86_64.tar.gz"}, "MariaDB 11.4.9 (Linux)"},
        {"mysql@linux-x64", "8.4.13",
         {"https://cdn.mysql.com/Downloads/MySQL-8.4/mysql-8.4.13-linux-glibc2.28-x86_64-minimal.tar.xz"},
         {"mysql/8.4.13/mysql-8.4.13-linux-glibc2.28-x86_64-minimal.tar.xz"}, "MySQL 8.4.13 (Linux)"},
    };
    http.serve("https://cdn.mysql.com/Downloads/MySQL-8.4/mysql-8.4.13-linux-glibc2.28-x86_64-minimal.tar.xz", {200, kXz});
    for (const Plan& want : plans) {
        INFO(want.key);
        const FetchPlan plan = plan_fetch(http, row_of(want.key, want.latest), {});
        CHECK(plan.problem.empty());
        CHECK(plan.title == want.title);
        REQUIRE(plan.files.size() == want.urls.size());
        for (std::size_t i = 0; i < plan.files.size(); ++i) {
            CHECK(plan.files[i].url == want.urls[i]);
            CHECK(plan.files[i].cdn_path == want.paths[i]);
            CHECK(describe_cdn_path(plan.files[i].cdn_path).listable);
        }
    }

    SUBCASE("MySQL for macOS: the macOS Oracle built it on") {
        const std::string base = "https://cdn.mysql.com/Downloads/MySQL-8.4/mysql-8.4.13-macos";
        http.serve(base + "14-arm64.tar.gz", {404, ""});
        http.serve(base + "15-arm64.tar.gz", {200, kGz});
        http.serve(base + "26-arm64.tar.gz", {200, kGz});  // the oldest macOS wins
        const FetchPlan plan = plan_fetch(http, row_of("mysql@macos-arm64", "8.4.13"), {});
        CHECK(plan.problem.empty());
        REQUIRE(plan.files.size() == 1);
        CHECK(plan.files[0].url == base + "15-arm64.tar.gz");
        CHECK(plan.files[0].cdn_path == "mysql/8.4.13/mysql-8.4.13-macos15-arm64.tar.gz");
        CHECK(plan.title == "MySQL 8.4.13 (macOS)");
    }
    SUBCASE("MySQL for macOS that Oracle doesn't have") {
        for (const char* folder : {"https://cdn.mysql.com/Downloads/MySQL-8.4/", "https://cdn.mysql.com/archives/mysql-8.4/"}) {
            for (const int mac : {14, 15, 26, 27}) {
                http.serve(std::string(folder) + "mysql-8.4.99-macos" + std::to_string(mac) + "-arm64.tar.gz", {404, ""});
            }
        }
        const FetchPlan plan = plan_fetch(http, row_of("mysql@macos-arm64", "8.4.99"), {});
        CHECK(plan.files.empty());
        CHECK(plan.problem == "Oracle has no macOS build of MySQL 8.4.99");
    }
    SUBCASE("MySQL for Linux moved to Oracle's archive between Check and Get") {
        const std::string name = "mysql-8.4.12-linux-glibc2.28-x86_64-minimal.tar.xz";
        http.serve("https://cdn.mysql.com/Downloads/MySQL-8.4/" + name, {404, ""});
        http.serve("https://cdn.mysql.com/archives/mysql-8.4/" + name, {200, kXz});
        const FetchPlan plan = plan_fetch(http, row_of("mysql@linux-x64", "8.4.12"), {});
        REQUIRE(plan.files.size() == 1);
        CHECK(plan.files[0].url == "https://cdn.mysql.com/archives/mysql-8.4/" + name);
    }
    SUBCASE("MySQL: a network failure isn't said as Oracle not having it") {
        const FetchPlan plan = plan_fetch(http, row_of("mysql@linux-x64", "8.4.11"), {});  // nothing served: no answer
        CHECK(plan.problem.find("couldn't find MySQL 8.4.11 for Linux") != std::string::npos);
        CHECK(plan.problem.find("no answer") != std::string::npos);
    }
    SUBCASE("a macOS 26 build is listable") {
        CHECK(describe_cdn_path("mysql/8.4.14/mysql-8.4.14-macos26-arm64.tar.gz").listable);
        CHECK_FALSE(describe_cdn_path("mysql/8.4.14/mysql-8.4.14-macos13-arm64.tar.gz").listable);
    }
    SUBCASE("Python: the build of python-build-standalone's latest release for the platform") {
        const std::string a = "cpython-3.13.18+20261026-aarch64-apple-darwin-install_only_stripped.tar.gz";
        const std::string w = "cpython-3.13.18+20261026-x86_64-pc-windows-msvc-install_only_stripped.tar.gz";
        http.serve("https://api.github.com/repos/astral-sh/python-build-standalone/releases/latest",
                   {200, R"({"tag_name":"20261026","assets":[{"name":")" + w +
                             R"(","browser_download_url":"https://example.com/w"},{"name":")" + a +
                             R"(","browser_download_url":"https://example.com/a"}]})"});
        const FetchPlan plan = plan_fetch(http, row_of("python@macos-arm64", "3.13.18"), {});
        CHECK(plan.problem.empty());
        REQUIRE(plan.files.size() == 1);
        CHECK(plan.files[0].url == "https://example.com/a");
        CHECK(plan.files[0].cdn_path ==
              "python/3.13.18/cpython-3.13.18-20261026-aarch64-apple-darwin-install_only_stripped.tar.gz");
        const FetchPlan none = plan_fetch(http, row_of("python@linux-x64", "3.13.18"), {});
        CHECK(none.problem == "python-build-standalone's latest release has no linux-x64 build of 3.13.18");
    }
    SUBCASE("ours: the highest build in floserver-runtimes") {
        http.serve("https://api.github.com/repos/hostkurd/floserver-runtimes/releases?per_page=100",
                   {200, "[" + release_json("postgresql-18.1-2", "postgresql-18.1-macos-arm64.tar.gz") + "," +
                             release_json("postgresql-18.1-1", "postgresql-18.1-macos-arm64.tar.gz") + "]"});
        const FetchPlan plan = plan_fetch(http, row_of("postgresql@macos-arm64", "18.1"), {});
        CHECK(plan.problem.empty());
        REQUIRE(plan.files.size() == 1);
        CHECK(plan.files[0].cdn_path == "postgresql/18.1/postgresql-18.1-2-macos-arm64.tar.gz");
        CHECK(plan.title == "PostgreSQL 18.1 (macOS)");
        const FetchPlan missing = plan_fetch(http, row_of("apache@linux-x64", "2.4.66"), {});
        CHECK(missing.problem.find("has no linux-x64 build of apache 2.4.66") != std::string::npos);
    }
    SUBCASE("a runtime FloServer doesn't list there") {
        CHECK(plan_fetch(http, row_of("garnet@linux-x64", "1.0.90"), {}).problem ==
              "FloServer doesn't list garnet for linux-x64");
    }
}

TEST_CASE("publisher platforms: Updates asks the same site as Windows for the projects' downloads") {
    FakeTransport http;
    http.serve("https://api.github.com/repos/denoland/deno/releases/latest", {200, R"({"tag_name":"v2.9.8"})"});
    const auto found = find_updates(http, {{"deno", {"2.9.7"}}, {"deno@linux-x64", {}}, {"deno@macos-arm64", {}}}, nullptr, {}, "");
    for (const char* key : {"deno", "deno@linux-x64", "deno@macos-arm64"}) {
        INFO(key);
        REQUIRE(found.contains(key));
        CHECK(found.at(key).problem.empty());
        REQUIRE(found.at(key).versions.size() == 1);
        CHECK(found.at(key).versions[0].version == "2.9.8");
    }
    const auto rows = compare_updates({{"deno", {"2.9.7"}}, {"deno@linux-x64", {}}, {"deno@macos-arm64", {}}}, found, {});
    REQUIRE(rows.size() == 3);
    CHECK(rows[0].title == "Deno");
    CHECK(rows[0].kind == UpdateKind::Update);
    CHECK(rows[1].title == "Deno (Linux)");
    CHECK(rows[1].kind == UpdateKind::NewSeries);
    CHECK(rows[2].title == "Deno (macOS)");
    CHECK(rows[2].kind == UpdateKind::NewSeries);
}

TEST_CASE("publisher platforms: MySQL for Linux starts from the Windows list's version") {
    FakeTransport http;
    const auto url = [](int patch) {
        std::string u = "https://cdn.mysql.com/Downloads/MySQL-8.4/mysql-8.4.";
        u += std::to_string(patch);
        u += "-linux-glibc2.28-x86_64-minimal.tar.xz";
        return u;
    };
    http.serve(url(13), {200, kXz});
    http.serve(url(14), {200, kXz});
    for (int p = 15; p <= 21; ++p) {
        http.serve(url(p), {404, ""});
    }
    SUBCASE("found: 8.4.14 as a new series") {
        const auto found = find_updates(http, {{"mysql@linux-x64", {}}, {"mysql", {"8.4.13"}}}, nullptr, {}, "");
        REQUIRE(found.contains("mysql@linux-x64"));
        CHECK(found.at("mysql@linux-x64").problem.empty());
        REQUIRE(found.at("mysql@linux-x64").versions.size() == 1);
        CHECK(found.at("mysql@linux-x64").versions[0].version == "8.4.14");
    }
    SUBCASE("an error page instead of the archive") {
        http.serve(url(13), {200, "<html>"});
        const auto found = find_updates(http, {{"mysql@linux-x64", {}}, {"mysql", {"8.4.13"}}}, nullptr, {}, "");
        CHECK(found.at("mysql@linux-x64").problem.find("HTTP 200 but not a tar.xz") != std::string::npos);
    }
}

TEST_CASE("publisher platforms: a project's download not there yet is said as such, not as a workflow to run") {
    std::vector<UpdateRow> rows(2);
    rows[0].runtime = "node";
    rows[0].series = "24";
    rows[0].latest = "24.12.0";
    rows[0].kind = UpdateKind::Update;
    rows[1].runtime = "node@linux-x64";
    rows[1].series = "24";
    rows[1].latest = "24.11.1";
    rows[1].kind = UpdateKind::UpToDate;
    add_platform_notes(rows);
    CHECK(rows[0].note == "Linux 24.12.0 isn't on its site yet");
    CHECK(rows[1].note.empty());
}

TEST_CASE("publisher platforms: Linux and macOS are offered the series the Windows list has") {
    std::map<std::string, FinderAnswer> found;
    for (const char* key : {"bun", "bun@linux-x64", "bun@macos-arm64"}) {
        found[key].versions = {{"1.3", "1.3.15"}, {"1.4", "1.4.5"}, {"1.2", "1.2.23"}};
    }
    const std::map<std::string, std::vector<std::string>> listed = {
        {"bun", {"1.3.14", "1.4.5"}}, {"bun@linux-x64", {"1.4.5"}}, {"bun@macos-arm64", {}}};
    std::set<std::string> rows;
    for (const UpdateRow& r : compare_updates(listed, found, {})) {
        rows.insert(r.runtime + " " + r.series + " " + std::to_string(static_cast<int>(r.kind)));
    }
    const auto kind = [](UpdateKind k) { return std::to_string(static_cast<int>(k)); };
    CHECK(rows == std::set<std::string>{
                      "bun 1.3 " + kind(UpdateKind::Update), "bun 1.4 " + kind(UpdateKind::UpToDate),
                      // Linux has 1.4: 1.3 is offered because Windows has it; never 1.2.
                      "bun@linux-x64 1.3 " + kind(UpdateKind::NewSeries), "bun@linux-x64 1.4 " + kind(UpdateKind::UpToDate),
                      "bun@macos-arm64 1.3 " + kind(UpdateKind::NewSeries), "bun@macos-arm64 1.4 " + kind(UpdateKind::NewSeries)});
}

TEST_CASE("publisher platforms: one check asks each site once") {
    FakeTransport http;
    http.serve("https://api.github.com/repos/denoland/deno/releases/latest", {200, R"({"tag_name":"v2.9.8"})"});
    http.serve(std::string(kOurReleases),
               {200, "[" + release_json("php-8.5.13-1", "php-8.5.13-linux-x64.tar.gz") + "]"});
    const auto found = find_updates(http,
                                    {{"deno", {"2.9.7"}}, {"deno@linux-x64", {}}, {"deno@macos-arm64", {}}, {"php@linux-x64", {}},
                                     {"php@macos-arm64", {}}, {"apache@linux-x64", {}}, {"valkey@macos-arm64", {}}},
                                    nullptr, {}, "");
    CHECK(http.requests("https://api.github.com/repos/denoland/deno/releases/latest") == 1);
    CHECK(http.requests(std::string(kOurReleases)) == 1);
    CHECK(found.at("php@linux-x64").versions.size() == 1);
    CHECK(found.at("php@macos-arm64").not_yet);
    CHECK(found.at("apache@linux-x64").not_yet);
}

TEST_CASE("publisher platforms: floserver-runtimes' releases past the first page") {
    FakeTransport http;
    std::string page1 = "[";
    for (int i = 0; i < 100; ++i) {
        page1 += (i == 0 ? "" : ",") + release_json("php-8.5." + std::to_string(i) + "-1", "php-8.5." + std::to_string(i) + "-linux-x64.tar.gz");
    }
    page1 += "]";
    http.serve(std::string(kOurReleases), {200, page1});
    http.serve(std::string(kOurReleases) + "&page=2",
               {200, "[" + release_json("mariadb-11.4.9-1", "mariadb-11.4.9-macos-arm64.tar.gz") + "]"});
    const auto found = find_updates(http, {{"mariadb@macos-arm64", {}}}, nullptr, {}, "");
    REQUIRE(found.at("mariadb@macos-arm64").versions.size() == 1);
    CHECK(found.at("mariadb@macos-arm64").versions[0].version == "11.4.9");
    CHECK(http.requests(std::string(kOurReleases) + "&page=3") == 0);
    const FetchPlan plan = plan_fetch(http, row_of("mariadb@macos-arm64", "11.4.9"), {});
    REQUIRE(plan.files.size() == 1);
    CHECK(plan.files[0].cdn_path == "mariadb/11.4.9/mariadb-11.4.9-1-macos-arm64.tar.gz");
}
