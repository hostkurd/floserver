#pragma once

// D34: what's new upstream for the runtimes FloServer offers. Each runtime's
// official site is asked for the versions it offers now (a "finder"), and the
// answer is compared with the list in the Publisher: a newer patch of a
// series it lists is an Update, a series it doesn't list is a New series.
// The parsers are pure functions, tested with copies of each site's answer;
// find_updates() does the asking.

#include "floserver/core/http.h"

#include <atomic>
#include <array>
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace floserver::manifest_tool {

// One series as a site offers it now: its newest version.
struct UpstreamVersion {
    std::string series;   // "8.5", "24", "18", Bun's "1.3"; empty for a runtime with one series (Mailpit...)
    std::string version;  // "8.5.13"
    int build = 0;        // FloServer's own builds (D36.3): the release's build number
    bool operator==(const UpstreamVersion&) const = default;
};

// A runtime's site's answer: its series, or why it couldn't be read.
struct FinderAnswer {
    std::vector<UpstreamVersion> versions;
    std::string problem;  // empty when read
    std::string source;   // the address asked (shown when it fails)
    // D40: none of it is built for this platform yet and the list has none:
    // no row (PHP for macOS before its first workflow run).
    bool not_yet = false;
};

// The series a runtime's version belongs to, as D34 compares them:
// Node and PostgreSQL "24", "18"; Deno, Mailpit, Garnet, phpMyAdmin and
// phpredis "" (one series); the others "8.5", "11.4", "1.30", Bun "1.3".
[[nodiscard]] std::string update_series(std::string_view runtime, std::string_view version);

// --- parsers: a site's answer -> the newest version of each series --------

// PHP for Windows' sha256sum.txt: its current builds ("php-8.5.13-nts-Win32-vs17-x64.zip").
[[nodiscard]] std::vector<UpstreamVersion> parse_php_sums(std::string_view text);
// nodejs.org/dist/index.json: LTS releases only (an even major once it's LTS).
[[nodiscard]] std::vector<UpstreamVersion> parse_node_index(std::string_view json);
// MariaDB's REST API (rest-api/mariadb/): its Stable, Long Term Support series.
[[nodiscard]] std::vector<std::string> parse_mariadb_majors(std::string_view json);
// rest-api/mariadb/<series>/latest/: the newest release of that series.
[[nodiscard]] std::optional<std::string> parse_mariadb_latest(std::string_view json);
// getcomposer.org/versions: the stable 2.x releases (its "stable" entries).
[[nodiscard]] std::vector<UpstreamVersion> parse_composer_versions(std::string_view json);
// nginx.org/en/download.html: Windows zips of the stable branches (even minor).
[[nodiscard]] std::vector<UpstreamVersion> parse_nginx_page(std::string_view html);
// postgresql.org/versions.json: the supported majors' latest versions.
[[nodiscard]] std::vector<UpstreamVersion> parse_postgres_versions(std::string_view json);
// api.wordpress.org/core/stable-check/1.0/: "latest" and "outdated" versions (never "insecure").
[[nodiscard]] std::vector<UpstreamVersion> parse_wordpress_stable_check(std::string_view json);
// phpmyadmin.net/home_page/version.json: the newest version.
[[nodiscard]] std::optional<std::string> parse_phpmyadmin_version(std::string_view json);
// A GitHub "latest release" (api.github.com/repos/<o>/<r>/releases/latest):
// its tag without `tag_prefix` ("v", "bun-v"); nothing for a pre-release or draft.
[[nodiscard]] std::optional<std::string> parse_github_latest(std::string_view json, std::string_view tag_prefix);
// D39: the newest stable Valkey of each series from valkey-io/valkey's
// releases (a list): tags such as "9.2.1"; pre-releases, drafts and release
// candidates are never taken.
[[nodiscard]] std::vector<UpstreamVersion> parse_valkey_releases(std::string_view json);
// floserver-runtimes' releases, up to 500 (5 pages), as one JSON array.
inline constexpr std::string_view kOurReleases = "https://api.github.com/repos/hostkurd/floserver-runtimes/releases?per_page=100";
[[nodiscard]] std::optional<std::string> our_releases_text(core::HttpTransport& http, const std::atomic<bool>* cancel,
                                                           std::string& error);
// Tags (git/matching-refs: small, unlike a list of 100 releases with their
// notes, which GitHub may not answer in one piece) for each older series'
// newest: Bun's "bun-v1.3.14", Valkey's "9.1.4".
inline constexpr std::string_view kBunTags = "https://api.github.com/repos/oven-sh/bun/git/matching-refs/tags/bun-v";
inline constexpr std::string_view kValkeyTags = "https://api.github.com/repos/valkey-io/valkey/git/matching-refs/tags/";
// The newest version of each series from `refs/tags/<prefix><x.y.z>` refs,
// never past `latest` (the latest release, which is always in it): a tag
// can come before its release is built.
[[nodiscard]] std::vector<UpstreamVersion> parse_release_tags(std::string_view json, std::string_view tag_prefix,
                                                              std::string_view runtime, const std::string& latest);
// "zip", "tar.gz" or "tar.xz", by a file's name.
[[nodiscard]] std::string archive_kind(std::string_view file);
// The HTTP status of `url`, or -1 when it answers 200 with something that
// isn't a `kind` archive (an error page). Only its first bytes are read.
[[nodiscard]] int archive_exists(core::HttpTransport& http, const std::string& url, const std::atomic<bool>* cancel,
                                 const std::string& kind);
// D28, D40: Oracle's names for a MySQL 8.4 version on a platform ("" is
// Windows); macOS's carries the macOS it was built on, so there are several.
[[nodiscard]] std::vector<std::string> mysql_files(const std::string& v, std::string_view platform);
// python-build-standalone's latest release: the CPython versions of its
// Windows x64 install_only_stripped builds, by series. Linux and macOS use
// the same versions (the release builds every platform; Get selected says
// so if one is missing).
[[nodiscard]] std::vector<UpstreamVersion> parse_python_release(std::string_view json);
// apachelounge.com/download/: the Win64 httpd zips ("httpd-2.4.69-261002-Win64-VS18.zip").
[[nodiscard]] std::vector<UpstreamVersion> parse_apachelounge_page(std::string_view html);
// .NET's release-metadata/<channel>/releases.json: its "latest-runtime".
[[nodiscard]] std::optional<std::string> parse_dotnet_releases(std::string_view json);
// dev.mysql.com's 8.4 download page: the newest 8.4 version it names.
[[nodiscard]] std::optional<std::string> parse_mysql_page(std::string_view html);
// pecl.php.net/rest/r/redis/stable.txt: the version alone.
[[nodiscard]] std::optional<std::string> parse_pecl_stable(std::string_view text);

// hostkurd/floserver-runtimes' releases (api.github.com/.../releases), D36.3:
// the versions of `runtime` with a build for `platform` (a release
// "<runtime>-<v>-<build>" holding "<runtime>-<v>-<platform>.tar.gz"), by series.
[[nodiscard]] std::vector<UpstreamVersion> parse_our_releases(std::string_view json, std::string_view runtime,
                                                              std::string_view platform);
struct OurRelease {
    std::string tag;   // "php-8.5.12-2"
    std::string url;   // the asset's download address
    std::string file;  // its CDN name: "php-8.5.12-2-linux-x64.tar.gz"
    int build = 0;
};
// The highest build of `runtime` `version` for `platform` in those releases.
[[nodiscard]] std::optional<OurRelease> find_our_release(std::string_view json, std::string_view runtime,
                                                         std::string_view version, std::string_view platform);

// --- the list, per runtime and platform (D36.3) -------------------------------

// A Windows or platform-free file's key is its runtime ("php"); another
// platform's is "<runtime>@<platform>" ("php@linux-x64"): its own rows,
// finder and files, so Linux's PHP can trail Windows' and the reverse.
[[nodiscard]] std::string list_key(std::string_view runtime, std::string_view platform);
struct ListKey {
    std::string runtime;   // "php"
    std::string platform;  // "" for Windows and platform-free files
};
[[nodiscard]] ListKey split_list_key(std::string_view key);
// D36.3, D39, D40: the runtimes FloServer lists off Windows, and where each
// one's files come from there: FloServer's own builds (hostkurd/
// floserver-runtimes) or the project's own downloads.
enum class PlatformSource { Ours, Official };
struct PlatformRuntime {
    std::string_view runtime;
    std::string_view platform;
    PlatformSource source;
    bool always = false;  // asked even when the list has none of it on Windows (Valkey: Windows has Garnet)
};
inline constexpr std::array<PlatformRuntime, 24> kPlatformRuntimes = {{
    // Linux x64
    {"php", "linux-x64", PlatformSource::Ours},
    {"nginx", "linux-x64", PlatformSource::Ours},
    {"apache", "linux-x64", PlatformSource::Ours},
    {"postgresql", "linux-x64", PlatformSource::Ours},
    {"valkey", "linux-x64", PlatformSource::Official, true},
    {"mariadb", "linux-x64", PlatformSource::Official},
    {"mysql", "linux-x64", PlatformSource::Official},
    {"node", "linux-x64", PlatformSource::Official},
    {"bun", "linux-x64", PlatformSource::Official},
    {"deno", "linux-x64", PlatformSource::Official},
    {"python", "linux-x64", PlatformSource::Official},
    {"mailpit", "linux-x64", PlatformSource::Official},
    // macOS on Apple Silicon (D36.2): MariaDB and Valkey publish no macOS build.
    {"php", "macos-arm64", PlatformSource::Ours},
    {"nginx", "macos-arm64", PlatformSource::Ours},
    {"apache", "macos-arm64", PlatformSource::Ours},
    {"postgresql", "macos-arm64", PlatformSource::Ours},
    {"mariadb", "macos-arm64", PlatformSource::Ours},
    {"valkey", "macos-arm64", PlatformSource::Ours, true},
    {"mysql", "macos-arm64", PlatformSource::Official},
    {"node", "macos-arm64", PlatformSource::Official},
    {"bun", "macos-arm64", PlatformSource::Official},
    {"deno", "macos-arm64", PlatformSource::Official},
    {"python", "macos-arm64", PlatformSource::Official},
    {"mailpit", "macos-arm64", PlatformSource::Official},
}};
[[nodiscard]] const PlatformRuntime* platform_runtime(std::string_view runtime, std::string_view platform);
// Whether FloServer lists `runtime` for `platform` (not Windows).
[[nodiscard]] bool listed_on(std::string_view runtime, std::string_view platform);
// Whether `runtime`'s files for `platform` are FloServer's own builds, or
// the project's own downloads (Node, MySQL, Valkey on Linux, …).
[[nodiscard]] bool ours_on(std::string_view runtime, std::string_view platform);
[[nodiscard]] bool official_on(std::string_view runtime, std::string_view platform);
// D39 (Q3): a runtime the list carries in one series at a time (Valkey): only
// its newest new series is offered, and adding it takes the older one out.
[[nodiscard]] bool one_series_at_a_time(std::string_view runtime);
// key -> versions for the list's CDN paths (<runtime>/<version>/<file>). A
// runtime listed for Windows that FloServer also offers on another platform
// gets that key too, empty until its first version, so it shows as a new
// series there; so does each one marked `always` (Valkey), listed or not.
[[nodiscard]] std::map<std::string, std::vector<std::string>> listed_from_paths(const std::vector<std::string>& paths);
// key -> version -> build, for FloServer's own builds in the list.
using ListedBuilds = std::map<std::string, std::map<std::string, int>>;
[[nodiscard]] ListedBuilds listed_builds_from_paths(const std::vector<std::string>& paths);

// --- what to show -------------------------------------------------------------

enum class UpdateKind : std::uint8_t {
    UpToDate,   // the list has the newest
    Update,     // a newer patch of a series in the list (ticked)
    NewSeries,  // a series the list doesn't have (not ticked: your choice)
    Failed,     // the site couldn't be read
};

struct UpdateRow {
    std::string runtime;  // "postgresql"
    std::string series;   // "17"
    std::string title;    // "PostgreSQL 17"
    std::string listed;   // the newest version of it in the list ("" for a new series)
    std::string latest;   // the site's newest ("" when Failed)
    UpdateKind kind = UpdateKind::UpToDate;
    std::string detail;   // why it Failed
    std::string note;     // D37.9: another platform doesn't have `latest` yet
    bool ticked = false;
};

// The rows for `listed` (runtime -> versions in the Publisher's list) and
// the sites' answers (runtime -> answer). A new series is shown only when
// it's one FloServer would offer (update_series_wanted()). Sorted as the
// Publisher lists runtimes, then newest series first.
// A newer build of a listed version of FloServer's own builds (`builds`) is
// an Update too.
[[nodiscard]] std::vector<UpdateRow> compare_updates(const std::map<std::string, std::vector<std::string>>& listed,
                                                     const std::map<std::string, FinderAnswer>& found,
                                                     const ListedBuilds& builds = {});

// D37.9 (Q8): a row whose site has a version another platform's row
// doesn't have yet (php.net has 8.5.14, our Linux 8.5.14 isn't released)
// gets a note saying so ("Linux 8.5.14 not built yet: run the PHP workflow
// in floserver-runtimes"). The update is still offered.
void add_platform_notes(std::vector<UpdateRow>& rows);

// "Windows", "Linux", "Linux arm64", "macOS", "macOS Intel"; "" for "any".
[[nodiscard]] std::string platform_name(std::string_view platform);

// Whether a is a newer version than b ("8.5.14" over "8.5.9").
[[nodiscard]] bool version_newer(std::string_view a, std::string_view b);

// Whether FloServer would offer `series` of `runtime` when the list doesn't
// have it yet: PHP from 8.2, MariaDB's long-term series from 11.4, MySQL
// 8.4 only, PostgreSQL from 17, Node from 22 (LTS), Python from 3.12, and
// for the others a series newer than the newest listed.
[[nodiscard]] bool update_series_wanted(std::string_view runtime, std::string_view series,
                                        const std::vector<std::string>& listed_series);

// How many runtimes find_updates() asks about for `listed` (for a progress bar).
[[nodiscard]] std::size_t runtimes_to_ask(const std::map<std::string, std::vector<std::string>>& listed);

// Asks every runtime's site (the runtimes in `listed`). `progress` is told
// each runtime as it starts. `save_dir`, when set, keeps each site's answer
// there (to send when a parser needs fixing).
[[nodiscard]] std::map<std::string, FinderAnswer> find_updates(
    core::HttpTransport& http, const std::map<std::string, std::vector<std::string>>& listed,
    const std::atomic<bool>* cancel = nullptr, const std::function<void(std::string_view runtime)>& progress = {},
    const std::string& save_dir = {});

}  // namespace floserver::manifest_tool
