// D34: the Publisher's finders read each runtime's site; copies of each
// site's answer (as of Nov 2026) stand in for the sites here.

#include "test_util.h"
#include "updates.h"

#include "floserver/core/paths.h"

#include <doctest/doctest.h>

using namespace floserver::manifest_tool;
using test_util::FakeTransport;

namespace {

using V = std::vector<UpstreamVersion>;

}  // namespace

TEST_CASE("updates: each site's answer read as the newest version of each series") {
    CHECK(update_series("php", "8.5.13") == "8.5");
    CHECK(update_series("node", "24.22.1") == "24");
    CHECK(update_series("postgresql", "17.12") == "17");
    CHECK(update_series("bun", "1.3.14") == "1.3");  // as a project names it
    CHECK(update_series("deno", "2.9.8").empty());
    CHECK(update_series("dotnet", "10.0.14") == "10.0");

    CHECK(parse_php_sums("aa *php-8.5.13-1-nts-Win32-vs17-x64.zip\n"
                         "bb *php-8.5.13-Win32-vs17-x64.zip\n"
                         "cc *php-8.4.16-nts-Win32-vs17-x64.zip\n"
                         "dd *php-8.2.30-nts-Win32-vs16-x64.zip\n"
                         "ee *php-8.5.13-nts-Win32-vs17-x86.zip\n"
                         "ff *php-debug-pack-8.5.13-nts-Win32-vs17-x64.zip\n") ==
          V{{"8.2", "8.2.30"}, {"8.4", "8.4.16"}, {"8.5", "8.5.13"}});

    CHECK(parse_node_index(R"([{"version":"v25.2.1","files":["win-x64-zip"],"lts":false},
                               {"version":"v24.23.0","files":["linux-x64","win-x64-zip"],"lts":"Krypton"},
                               {"version":"v24.22.1","files":["win-x64-zip"],"lts":"Krypton"},
                               {"version":"v22.23.5","files":["win-x64-zip"],"lts":"Jod"}])") ==
          V{{"22", "22.23.5"}, {"24", "24.23.0"}});

    CHECK(parse_mariadb_majors(R"({"major_releases":[
        {"release_id":"12.1","release_status":"Stable","release_support_type":"Short Term Support"},
        {"release_id":"11.8","release_status":"Stable","release_support_type":"Long Term Support"},
        {"release_id":"12.2","release_status":"RC","release_support_type":"Long Term Support"},
        {"release_id":"11.4","release_status":"Stable","release_support_type":"Long Term Support"}]})") ==
          std::vector<std::string>{"11.8", "11.4"});
    CHECK(parse_mariadb_latest(R"({"releases":{"11.4.13":{"release_id":"11.4.13"},"11.4.9":{}}})") == "11.4.13");

    CHECK(parse_composer_versions(R"({"stable":[{"path":"/download/2.11.1/composer.phar","version":"2.11.1"}],
                                      "preview":[{"version":"2.12.0-RC1"}],
                                      "2.2":[{"version":"2.2.26"}],"1":[{"version":"1.10.27"}]})") ==
          V{{"2.11", "2.11.1"}, {"2.2", "2.2.26"}});

    CHECK(parse_nginx_page(R"(<a href="/download/nginx-1.31.2.zip">nginx/Windows-1.31.2</a>
                              <a href="/download/nginx-1.30.7.zip">nginx/Windows-1.30.7</a>
                              <a href="/download/nginx-1.28.3.zip">nginx/Windows-1.28.3</a>)") ==
          V{{"1.28", "1.28.3"}, {"1.30", "1.30.7"}});

    CHECK(parse_postgres_versions(R"([{"major":"19","latestMinor":"0","supported":false},
                                      {"major":"18","latestMinor":"7","supported":true},
                                      {"major":"17","latestMinor":12,"supported":true},
                                      {"major":"13","latestMinor":"23","supported":false}])") ==
          V{{"18", "18.7"}, {"17", "17.12"}});

    CHECK(parse_wordpress_stable_check(R"({"6.9.4":"insecure","7.0.8":"outdated","7.0.9":"outdated","7.1.5":"latest"})") ==
          V{{"7.0", "7.0.9"}, {"7.1", "7.1.5"}});

    CHECK(parse_phpmyadmin_version(R"({"version":"5.2.3","date":"2025-10-08","releases":[]})") == "5.2.3");

    CHECK(parse_github_latest(R"({"tag_name":"bun-v1.3.15","prerelease":false,"draft":false})", "bun-v") == "1.3.15");
    CHECK_FALSE(parse_github_latest(R"({"tag_name":"v2.10.0-rc.1","prerelease":true})", "v"));
    CHECK_FALSE(parse_github_latest(R"({"tag_name":"canary"})", "v"));

    CHECK(parse_python_release(R"({"tag_name":"20261118","assets":[
        {"name":"cpython-3.13.19+20261118-x86_64-pc-windows-msvc-install_only_stripped.tar.gz"},
        {"name":"cpython-3.13.19+20261118-x86_64-pc-windows-msvc-install_only.tar.gz"},
        {"name":"cpython-3.12.17+20261118-x86_64-pc-windows-msvc-install_only_stripped.tar.gz"},
        {"name":"cpython-3.14.2+20261118-x86_64-unknown-linux-gnu-install_only_stripped.tar.gz"},
        {"name":"cpython-3.14.2+20261118-x86_64-pc-windows-msvc-install_only_stripped.tar.gz"}]})") ==
          V{{"3.12", "3.12.17"}, {"3.13", "3.13.19"}, {"3.14", "3.14.2"}});

    CHECK(parse_apachelounge_page(R"(<a href="/download/VS18/binaries/httpd-2.4.70-261115-Win64-VS18.zip">
                                      httpd-2.4.63-250207-win64-VS17.zip)") == V{{"2.4", "2.4.70"}});
    CHECK(parse_apachelounge_page("httpd-2.4.63-250207-win64-VS17.zip") == V{{"2.4", "2.4.63"}});
    CHECK(parse_dotnet_releases(R"({"channel-version":"10.0","latest-release":"10.0.15","latest-runtime":"10.0.15"})") ==
          "10.0.15");
    CHECK(parse_mysql_page(R"(<a>mysql-8.4.14-winx64.zip</a> 10.18.4.200 <a>mysql-8.4.13-winx64.zip</a> 9.7.4)") ==
          "8.4.14");
    CHECK_FALSE(parse_mysql_page("MySQL 8.4.99 is coming"));
    CHECK(parse_pecl_stable("6.3.1\n") == "6.3.1");

    // Something that isn't the expected answer: nothing, never a guess.
    CHECK(parse_node_index("<html>").empty());
    CHECK(parse_postgres_versions("{}").empty());
    CHECK_FALSE(parse_phpmyadmin_version("not json"));
}

TEST_CASE("updates: compared with the list, as Update, New series, Up to date or Failed") {
    const std::map<std::string, std::vector<std::string>> listed = {
        {"postgresql", {"18.7"}},
        {"php", {"8.5.12", "8.4.27"}},
        {"node", {"24.22.1"}},
        {"bun", {"1.3.14", "1.3.14"}},  // the regular and baseline builds
        {"nginx", {"1.30.6"}},
        {"app", {"0.1.0"}},             // FloServer's own installer: never checked
    };
    std::map<std::string, FinderAnswer> found;
    found["postgresql"].versions = {{"18", "18.7"}, {"17", "17.12"}, {"16", "16.16"}};
    found["php"].versions = {{"8.5", "8.5.13"}, {"8.4", "8.4.27"}, {"8.3", "8.3.30"}, {"8.1", "8.1.34"}};
    found["node"].problem = "https://nodejs.org/dist/index.json: HTTP 503";
    found["bun"].versions = {{"1.3", "1.3.15"}};
    found["nginx"].versions = {{"1.30", "1.30.6"}, {"1.28", "1.28.3"}, {"1.32", "1.32.0"}};

    const auto rows = compare_updates(listed, found);
    const auto row = [&rows](const std::string& title) {
        for (const UpdateRow& r : rows) {
            if (r.title == title) {
                return r;
            }
        }
        FAIL("no row " << title);
        return UpdateRow{};
    };
    // PHP first (the Publisher's order), newest series first.
    REQUIRE(rows.size() == 9);  // PHP 3, PostgreSQL 2, nginx 2, Bun, Node.js
    CHECK(rows[0].title == "PHP 8.5");
    CHECK(rows[0].kind == UpdateKind::Update);
    CHECK(rows[0].listed == "8.5.12");
    CHECK(rows[0].latest == "8.5.13");
    CHECK(rows[0].ticked);
    CHECK(row("PHP 8.4").kind == UpdateKind::UpToDate);
    CHECK_FALSE(row("PHP 8.4").ticked);
    CHECK(row("PHP 8.3").kind == UpdateKind::NewSeries);
    CHECK_FALSE(row("PHP 8.3").ticked);  // a new series is the user's choice
    // PHP 8.1 is older than FloServer offers; PostgreSQL 16 too.
    CHECK(row("PostgreSQL 17").kind == UpdateKind::NewSeries);
    CHECK(row("PostgreSQL 17").latest == "17.12");
    CHECK(row("PostgreSQL 18").kind == UpdateKind::UpToDate);
    // nginx: a newer stable branch is offered, an older one isn't.
    CHECK(row("nginx 1.32").kind == UpdateKind::NewSeries);
    CHECK(row("Bun 1.3").kind == UpdateKind::Update);
    CHECK(row("Bun 1.3").listed == "1.3.14");
    CHECK(row("Node.js").kind == UpdateKind::Failed);
    CHECK(row("Node.js").detail.find("HTTP 503") != std::string::npos);

    // A site whose answer names none of the listed series: Failed, never up to date.
    {
        std::map<std::string, FinderAnswer> changed;
        changed["php"].versions = {{"8.1", "8.1.34"}};
        changed["php"].source = "https://downloads.php.net/~windows/releases/sha256sum.txt";
        const auto r = compare_updates({{"php", {"8.5.12", "8.4.27"}}}, changed);
        REQUIRE(r.size() == 1);
        CHECK(r[0].kind == UpdateKind::Failed);
        CHECK(r[0].detail.find("named none of the listed series") != std::string::npos);
    }
    // Composer names only its newest minor (and 2.2): a new minor is a new series, not a broken site.
    {
        std::map<std::string, FinderAnswer> composer;
        composer["composer"].versions = {{"2.12", "2.12.0"}, {"2.2", "2.2.26"}};
        const auto r = compare_updates({{"composer", {"2.11.0", "2.10.3"}}}, composer);
        REQUIRE_FALSE(r.empty());
        CHECK(r[0].title == "Composer 2.12");
        CHECK(r[0].kind == UpdateKind::NewSeries);
    }
    // Bun: a new minor is a new series, unticked; 1.3 stays as it is.
    {
        std::map<std::string, FinderAnswer> bun;
        bun["bun"].versions = {{"1.4", "1.4.5"}};
        const auto r = compare_updates({{"bun", {"1.3.14", "1.3.14"}}}, bun);
        REQUIRE(r.size() == 2);
        CHECK(r[0].title == "Bun 1.4");
        CHECK(r[0].kind == UpdateKind::NewSeries);
        CHECK_FALSE(r[0].ticked);
        CHECK(r[1].title == "Bun 1.3");
        CHECK(r[1].kind == UpdateKind::UpToDate);
        CHECK(r[1].detail == "no longer named on its site");
    }
    // phpredis: an update isn't ticked (its Windows builds can come later).
    {
        std::map<std::string, FinderAnswer> redis;
        redis["php-redis"].versions = {{"", "6.3.1"}};
        const auto r = compare_updates({{"php-redis", {"6.3.0", "6.3.0"}}}, redis);
        REQUIRE(r.size() == 1);
        CHECK(r[0].kind == UpdateKind::Update);
        CHECK_FALSE(r[0].ticked);
    }

    CHECK(update_series_wanted("mysql", "8.4", {}));
    CHECK_FALSE(update_series_wanted("mysql", "9.5", {}));
    CHECK(update_series_wanted("composer", "2.12", {"2.10", "2.11"}));
    CHECK_FALSE(update_series_wanted("composer", "2.2", {"2.10", "2.11"}));
}

TEST_CASE("updates: every site asked once, a failed one doesn't stop the others") {
    FakeTransport http;
    http.serve("https://www.postgresql.org/versions.json",
               {200, R"([{"major":"18","latestMinor":"7","supported":true},{"major":"17","latestMinor":"12","supported":true}])"});
    http.serve("https://downloads.php.net/~windows/releases/sha256sum.txt", {503, ""});
    http.serve("https://downloads.mariadb.org/rest-api/mariadb/",
               {200, R"({"major_releases":[{"release_id":"11.8","release_status":"Stable","release_support_type":"Long Term Support"},
                                            {"release_id":"11.4","release_status":"Stable","release_support_type":"Long Term Support"}]})"});
    http.serve("https://downloads.mariadb.org/rest-api/mariadb/11.8/latest/", {200, R"({"releases":{"11.8.10":{}}})"});
    http.serve("https://downloads.mariadb.org/rest-api/mariadb/11.4/latest/", {200, R"({"releases":{"11.4.14":{}}})"});
    http.serve("https://api.github.com/repos/axllent/mailpit/releases/latest", {200, "<html>not json</html>"});
    http.serve("https://api.github.com/repos/oven-sh/bun/git/matching-refs/tags/bun-v?per_page=100", {403, "{}"});
    // MySQL: the next patches' zips on Oracle's download server, until one isn't there.
    // MySQL: the next patches' zips on Oracle's download server; 8.4.14 has
    // already moved to its archive, so a gap doesn't end the search.
    const std::string zip("PK\x03\x04 rest", 9);
    const std::string mysql = "https://cdn.mysql.com/Downloads/MySQL-8.4/mysql-8.4.";
    for (int n = 14; n <= 21; ++n) {
        http.serve(mysql + std::to_string(n) + "-winx64.zip", {404, ""});
    }
    http.serve(mysql + "15-winx64.zip", {200, zip});
    http.serve(mysql + "16-winx64.zip", {200, zip});
    http.serve("https://builds.dotnet.microsoft.com/dotnet/release-metadata/10.0/releases.json",
               {200, R"({"latest-runtime":"10.0.15"})"});

    const std::map<std::string, std::vector<std::string>> listed = {
        {"postgresql", {"18.7"}}, {"php", {"8.5.12"}}, {"mariadb", {"11.4.13", "11.8.9"}}, {"mailpit", {"1.33.0"}},
        {"bun", {"1.3.14"}}, {"dotnet", {"10.0.14"}}, {"mysql", {"8.4.13"}}};
    std::vector<std::string> asked;
    const test_util::TempDir saved;
    const auto found = find_updates(http, listed, nullptr, [&asked](std::string_view r) { asked.emplace_back(r); },
                                    floserver::core::path_to_utf8(saved.path()));
    CHECK(asked.size() == 7);
    CHECK(runtimes_to_ask(listed) == asked.size());  // what the progress bar counts to
    CHECK(runtimes_to_ask({{"php", {"8.5.12"}}, {"not-a-runtime", {"1"}}}) == 1);
    CHECK(found.at("mysql").versions == V{{"8.4", "8.4.16"}});

    // A page instead of the zip, or another answer than 404: Couldn't check, never "up to date".
    http.serve(mysql + "16-winx64.zip", {200, "<html>moved</html>"});
    CHECK(find_updates(http, {{"mysql", {"8.4.13"}}}).at("mysql").problem.find("not a zip") != std::string::npos);
    http.serve(mysql + "16-winx64.zip", {403, ""});
    CHECK(find_updates(http, {{"mysql", {"8.4.13"}}}).at("mysql").problem.find("HTTP 403") != std::string::npos);
    CHECK(find_updates(http, {{"mysql", {"8.4."}}}).at("mysql").problem.find("no MySQL 8.4 version") != std::string::npos);
    CHECK(found.at("bun").problem.find("hourly limit") != std::string::npos);
    CHECK(found.at("dotnet").versions == V{{"10.0", "10.0.15"}});  // the listed channel's address
    CHECK(found.at("postgresql").problem.empty());
    CHECK(found.at("postgresql").versions == V{{"18", "18.7"}, {"17", "17.12"}});
    CHECK(found.at("php").problem.find("HTTP 503") != std::string::npos);
    CHECK(found.at("mariadb").versions == V{{"11.8", "11.8.10"}, {"11.4", "11.4.14"}});
    CHECK(found.at("mailpit").problem.find("no version could be read") != std::string::npos);
    // What each site answered is kept, to send when a reader needs fixing.
    CHECK(std::filesystem::exists(saved.path() / "www.postgresql.org_versions.json"));

    const auto rows = compare_updates(listed, found);
    std::size_t updates = 0;
    for (const UpdateRow& r : rows) {
        updates += r.kind == UpdateKind::Update ? 1U : 0U;
    }
    CHECK(updates == 4);  // MariaDB 11.8 and 11.4, .NET, MySQL
}

TEST_CASE("updates: GitHub's latest release comes with its series (Bun's minor)") {
    FakeTransport http;
    // Bun: each series' newest tag, up to the highest tag with a stable
    // release (D40: every platform needs the series Windows lists).
    http.serve("https://api.github.com/repos/oven-sh/bun/git/matching-refs/tags/bun-v?per_page=100",
               {200, R"([{"ref":"refs/tags/bun-v1.3.14"},{"ref":"refs/tags/bun-v1.3.15"},
                         {"ref":"refs/tags/bun-v1.4.5"},{"ref":"refs/tags/bun-v1.4.6"},
                         {"ref":"refs/tags/bun-v1.2.23"},{"ref":"refs/tags/canary"}])"});
    http.serve("https://api.github.com/repos/oven-sh/bun/releases/tags/bun-v1.4.6", {404, ""});
    http.serve("https://api.github.com/repos/oven-sh/bun/releases/tags/bun-v1.4.5",
               {200, R"({"tag_name":"bun-v1.4.5","prerelease":false,"draft":false})"});
    http.serve("https://api.github.com/repos/axllent/mailpit/releases/latest",
               {200, R"({"tag_name":"v1.34.0","prerelease":false,"draft":false})"});
    http.serve("https://api.github.com/repos/vrana/adminer/releases/latest",
               {200, R"({"tag_name":"v5.4.1","prerelease":false,"draft":false})"});
    const auto found = find_updates(http, {{"bun", {"1.3.14"}}, {"mailpit", {"1.33.0"}}, {"adminer", {"5.4.0"}}});
    // 1.4.6 is tagged but not released yet: not offered.
    CHECK(found.at("bun").versions == V{{"1.2", "1.2.23"}, {"1.3", "1.3.15"}, {"1.4", "1.4.5"}});
    CHECK(found.at("mailpit").versions == V{{"", "1.34.0"}});
    CHECK(found.at("adminer").versions == V{{"", "5.4.1"}});  // one version kept, like phpMyAdmin (D35)
}

TEST_CASE("updates: Bun's and Valkey's tags or releases that can't be read say so") {
    FakeTransport http;
    const std::string tags = "https://api.github.com/repos/oven-sh/bun/git/matching-refs/tags/bun-v?per_page=100";
    SUBCASE("tags") {
        http.serve(tags, {502, ""});
        const auto found = find_updates(http, {{"bun", {"1.3.14", "1.4.4"}}, {"bun@linux-x64", {}}});
        CHECK(found.at("bun").problem == tags + ": HTTP 502");
        CHECK(found.at("bun@linux-x64").problem == tags + ": HTTP 502");
        CHECK(http.requests(tags) == 1);  // asked once for both
    }
    SUBCASE("no tag with a stable release") {
        http.serve(tags, {200, R"([{"ref":"refs/tags/bun-v1.4.6"}])"});
        http.serve("https://api.github.com/repos/oven-sh/bun/releases/tags/bun-v1.4.6",
                   {200, R"({"tag_name":"bun-v1.4.6","prerelease":true,"draft":false})"});
        const auto found = find_updates(http, {{"bun", {"1.4.4"}}});
        CHECK(found.at("bun").problem.find("none of its newest tags has a stable release yet") != std::string::npos);
    }
    SUBCASE("a release that can't be read isn't skipped") {
        http.serve(tags, {200, R"([{"ref":"refs/tags/bun-v1.4.6"},{"ref":"refs/tags/bun-v1.4.5"}])"});
        http.serve("https://api.github.com/repos/oven-sh/bun/releases/tags/bun-v1.4.6", {500, ""});
        const auto found = find_updates(http, {{"bun", {"1.4.4"}}});
        CHECK(found.at("bun").problem.find("bun-v1.4.6: HTTP 500") != std::string::npos);
    }
    SUBCASE("more than 100 tags: the next page too") {
        std::string page1 = "[";
        for (int i = 0; i < 100; ++i) {
            page1 += std::string(i == 0 ? "" : ",") + R"({"ref":"refs/tags/bun-v0.1.)" + std::to_string(i) + R"("})";
        }
        page1 += "]";
        http.serve(tags, {200, page1});
        http.serve(tags + "&page=2", {200, R"([{"ref":"refs/tags/bun-v1.4.5"}])"});
        http.serve("https://api.github.com/repos/oven-sh/bun/releases/tags/bun-v1.4.5",
                   {200, R"({"tag_name":"bun-v1.4.5","prerelease":false,"draft":false})"});
        const auto found = find_updates(http, {{"bun", {"1.4.4"}}});
        CHECK(found.at("bun").problem.empty());
        CHECK(found.at("bun").versions == V{{"0.1", "0.1.99"}, {"1.4", "1.4.5"}});
    }
    SUBCASE("not paged: the same answer again ends it") {
        std::string full = "[";
        for (int i = 0; i < 100; ++i) {
            full += std::string(i == 0 ? "" : ",") + R"({"ref":"refs/tags/bun-v1.4.)" + std::to_string(i) + R"("})";
        }
        full += "]";
        http.serve(tags, {200, full});
        http.serve(tags + "&page=2", {200, full});
        http.serve("https://api.github.com/repos/oven-sh/bun/releases/tags/bun-v1.4.99",
                   {200, R"({"tag_name":"bun-v1.4.99","prerelease":false,"draft":false})"});
        const auto found = find_updates(http, {{"bun", {"1.4.4"}}});
        CHECK(found.at("bun").versions == V{{"1.4", "1.4.99"}});
        CHECK(http.requests(tags + "&page=3") == 0);
    }
}

TEST_CASE("updates: a version another platform doesn't have yet is noted, still offered (D37.9)") {
    std::vector<UpdateRow> rows(4);
    rows[0].runtime = "php";
    rows[0].series = "8.5";
    rows[0].listed = "8.5.13";
    rows[0].latest = "8.5.14";
    rows[0].kind = UpdateKind::Update;
    rows[0].ticked = true;
    rows[1].runtime = "php@linux-x64";
    rows[1].series = "8.5";
    rows[1].listed = "8.5.13";
    rows[1].latest = "8.5.13";
    rows[2].runtime = "php";
    rows[2].series = "8.4";
    rows[2].listed = "8.4.28";
    rows[2].latest = "8.4.28";
    rows[3].runtime = "php@linux-x64";
    rows[3].series = "8.4";
    rows[3].listed = "8.4.28";
    rows[3].latest = "8.4.28";
    add_platform_notes(rows);
    CHECK(rows[0].note == "Linux 8.5.14 not built yet: run the PHP workflow in floserver-runtimes");
    CHECK(rows[0].ticked);
    CHECK(rows[1].note.empty());
    CHECK(rows[2].note.empty());
    CHECK(rows[3].note.empty());

    // A series one platform has and the other doesn't.
    rows[2].series = "8.6";
    rows[2].latest = "8.6.0";
    rows[2].listed.clear();
    rows[2].kind = UpdateKind::NewSeries;
    add_platform_notes(rows);
    CHECK(rows[2].note == "Linux 8.6.0 not built yet: run the PHP workflow in floserver-runtimes");
    CHECK(rows[3].note.empty());  // Linux 8.4 with no Windows 8.4 row: no news
    // Our build ahead of php.net: Windows isn't out yet.
    rows[1].latest = "8.5.15";
    add_platform_notes(rows);
    CHECK(rows[1].note == "Windows 8.5.15 isn't on its site yet");
    // A platform whose site couldn't be read says nothing about the other.
    rows[1].kind = UpdateKind::Failed;
    rows[3].kind = UpdateKind::Failed;
    add_platform_notes(rows);
    CHECK(rows[0].note.empty());
}
