#include "updates.h"

#include "build.h"
#include "publish.h"

#include "floserver/core/encoding.h"
#include "floserver/core/paths.h"
#include "floserver/core/version.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <charconv>
#include <array>
#include <regex>
#include <set>

namespace floserver::manifest_tool {

namespace {

using nlohmann::json;
using core::Version;

constexpr std::size_t kMaxAnswer = std::size_t{8} * 1024 * 1024;  // python-build-standalone's release is ~2 MB

// The order the Publisher lists runtimes in (its catalog's), for the rows.
constexpr std::array<std::string_view, 19> kOrder = {
    "php",    "mariadb",    "mysql",   "postgresql", "nginx",   "apache",  "composer", "node",   "bun",
    "deno",   "python",     "wordpress", "phpmyadmin", "adminer", "mailpit", "garnet",   "valkey", "dotnet",
    "php-redis"};

std::size_t order_of(std::string_view key) {
    const std::string runtime = split_list_key(key).runtime;
    const auto it = std::find(kOrder.begin(), kOrder.end(), runtime);
    return static_cast<std::size_t>(it - kOrder.begin());
}

// "8.5.13" -> "8.5" (2 parts); "24.22.1" -> "24" (1 part).
std::string first_parts(std::string_view version, std::size_t parts) {
    std::size_t end = 0;
    for (std::size_t i = 0; i < parts; ++i) {
        end = version.find('.', i == 0 ? 0 : end + 1);
        if (end == std::string_view::npos) {
            return std::string(version);
        }
    }
    return std::string(version.substr(0, end));
}

bool newer(std::string_view a, std::string_view b) {
    const auto va = Version::parse(a);
    const auto vb = Version::parse(b);
    if (!va || !vb) {
        return a > b;
    }
    return *vb < *va;
}

// The newest version per series of `versions`.
std::vector<UpstreamVersion> newest_by_series(std::string_view runtime, const std::vector<std::string>& versions) {
    std::map<std::string, std::string> best;
    for (const std::string& v : versions) {
        if (!Version::parse(v)) {
            continue;
        }
        const std::string s = update_series(runtime, v);
        auto& slot = best[s];
        if (slot.empty() || newer(v, slot)) {
            slot = v;
        }
    }
    std::vector<UpstreamVersion> out;
    out.reserve(best.size());
    for (const auto& [s, v] : best) {
        out.push_back({s, v});
    }
    return out;
}

std::optional<json> parse_json(std::string_view text) {
    try {
        return json::parse(text);
    } catch (const json::exception&) {
        return std::nullopt;
    }
}

std::string text_of(const json& j, const char* key) {
    return j.is_object() && j.contains(key) && j.at(key).is_string() ? j.at(key).get<std::string>() : std::string();
}

std::vector<std::string> regex_versions(std::string_view text, const std::regex& re, std::size_t group = 1) {
    std::vector<std::string> out;
    const std::string s(text);
    for (std::sregex_iterator it(s.begin(), s.end(), re), end; it != end; ++it) {
        out.push_back((*it)[group].str());
    }
    return out;
}

// "PostgreSQL 17", "Bun".
std::string title_of(std::string_view key, std::string_view series) {
    const ListKey k = split_list_key(key);
    std::string t = runtime_title(k.runtime, series, "");
    while (!t.empty() && t.back() == ' ') {
        t.pop_back();
    }
    if (k.platform.starts_with("linux-")) {
        t += " (Linux)";
    } else if (k.platform.starts_with("macos-")) {
        t += " (macOS)";
    }
    return t;
}

}  // namespace

std::string list_key(std::string_view runtime, std::string_view platform) {
    if (platform.empty() || platform == "windows-x64" || platform == "any") {
        return std::string(runtime);
    }
    return std::string(runtime) + "@" + std::string(platform);
}

ListKey split_list_key(std::string_view key) {
    const auto at = key.find('@');
    if (at == std::string_view::npos) {
        return {std::string(key), {}};
    }
    return {std::string(key.substr(0, at)), std::string(key.substr(at + 1))};
}

const PlatformRuntime* platform_runtime(std::string_view runtime, std::string_view platform) {
    const auto it = std::find_if(kPlatformRuntimes.begin(), kPlatformRuntimes.end(), [&](const PlatformRuntime& r) {
        return r.runtime == runtime && r.platform == platform;
    });
    return it == kPlatformRuntimes.end() ? nullptr : &*it;
}

bool listed_on(std::string_view runtime, std::string_view platform) {
    return platform_runtime(runtime, platform) != nullptr;
}

bool ours_on(std::string_view runtime, std::string_view platform) {
    const PlatformRuntime* r = platform_runtime(runtime, platform);
    return r != nullptr && r->source == PlatformSource::Ours;
}

bool official_on(std::string_view runtime, std::string_view platform) {
    const PlatformRuntime* r = platform_runtime(runtime, platform);
    return r != nullptr && r->source == PlatformSource::Official;
}

bool one_series_at_a_time(std::string_view runtime) { return runtime == "valkey"; }

ListedBuilds listed_builds_from_paths(const std::vector<std::string>& paths) {
    ListedBuilds out;
    for (const std::string& path : paths) {
        const CdnPath p = describe_cdn_path(path);
        if (const auto ours = our_build(p)) {
            int& b = out[list_key(p.runtime, p.platform)][p.version];
            b = std::max(b, ours->build);
        }
    }
    return out;
}

std::map<std::string, std::vector<std::string>> listed_from_paths(const std::vector<std::string>& paths) {
    std::map<std::string, std::vector<std::string>> listed;
    for (const std::string& path : paths) {
        const CdnPath p = describe_cdn_path(path);
        if (p.listable && p.runtime != kAppFolder) {
            listed[list_key(p.runtime, p.platform)].push_back(p.version);
        } else {
            // Not one the catalog knows: keyed by its folder, as before.
            const auto a = path.find('/');
            const auto b = a == std::string::npos ? a : path.find('/', a + 1);
            if (b != std::string::npos) {
                listed[path.substr(0, a)].push_back(path.substr(a + 1, b - a - 1));
            }
        }
    }
    std::vector<std::string> windows;
    for (const auto& [key, versions] : listed) {
        if (split_list_key(key).platform.empty()) {
            windows.push_back(key);
        }
    }
    for (const PlatformRuntime& r : kPlatformRuntimes) {
        if (r.always || std::find(windows.begin(), windows.end(), r.runtime) != windows.end()) {
            (void)listed[list_key(r.runtime, r.platform)];
        }
    }
    return listed;
}

namespace {

// "php-8.5.12-2" -> {"8.5.12", 2} for `runtime` "php"; nothing otherwise.
std::optional<std::pair<std::string, int>> our_tag(std::string_view tag, std::string_view runtime) {
    const std::string head = std::string(runtime) + "-";
    if (!tag.starts_with(head)) {
        return std::nullopt;
    }
    const std::string_view rest = tag.substr(head.size());
    const auto dash = rest.rfind('-');
    if (dash == std::string_view::npos) {
        return std::nullopt;
    }
    const std::string version(rest.substr(0, dash));
    const std::string_view build = rest.substr(dash + 1);
    int b = 0;
    const auto [end, ec] = std::from_chars(build.data(), build.data() + build.size(), b);
    const auto v = Version::parse(version);
    if (ec != std::errc() || end != build.data() + build.size() || b < 1 || b > kMaxBuild ||
        std::to_string(b) != build || !v || v->to_string() != version) {
        return std::nullopt;  // also "02" and builds past kMaxBuild
    }
    return std::pair{version, b};
}

}  // namespace

std::optional<OurRelease> find_our_release(std::string_view text, std::string_view runtime, std::string_view version,
                                           std::string_view platform) {
    const auto doc = parse_json(text);
    if (!doc || !doc->is_array()) {
        return std::nullopt;
    }
    const std::string asset = std::string(runtime) + "-" + std::string(version) + "-" + std::string(platform) + ".tar.gz";
    std::optional<OurRelease> best;
    int best_build = 0;
    for (const json& r : *doc) {
        if (!r.is_object() || r.value("draft", false) || r.value("prerelease", false)) {
            continue;
        }
        const auto t = our_tag(text_of(r, "tag_name"), runtime);
        if (!t) {
            continue;
        }
        const auto [tag_version, build] = *t;
        if (tag_version != version || build <= best_build || !r.contains("assets") || !r["assets"].is_array()) {
            continue;
        }
        for (const json& a : r["assets"]) {
            const std::string url = a.is_object() ? text_of(a, "browser_download_url") : std::string();
            const std::string want = "https://github.com/" + std::string(kRuntimesRepo) + "/releases/download/" +
                                     text_of(r, "tag_name") + "/" + asset;
            if (a.is_object() && text_of(a, "name") == asset && url == want) {
                best_build = build;
                best = OurRelease{text_of(r, "tag_name"), url,
                                  std::string(runtime) + "-" + std::string(version) + "-" + std::to_string(build) +
                                      "-" + std::string(platform) + ".tar.gz"};
            }
        }
    }
    if (best) {
        best->build = best_build;
    }
    return best;
}

std::vector<UpstreamVersion> parse_our_releases(std::string_view text, std::string_view runtime,
                                                std::string_view platform) {
    const auto doc = parse_json(text);
    std::set<std::string> versions;
    if (doc && doc->is_array()) {
        for (const json& r : *doc) {
            if (r.is_object()) {
                if (const auto t = our_tag(text_of(r, "tag_name"), runtime)) {
                    versions.insert(t->first);
                }
            }
        }
    }
    std::vector<std::string> built;
    for (const std::string& v : versions) {
        if (find_our_release(text, runtime, v, platform)) {
            built.push_back(v);
        }
    }
    std::vector<UpstreamVersion> out = newest_by_series(runtime, built);
    for (UpstreamVersion& u : out) {
        const auto found = find_our_release(text, runtime, u.version, platform);
        u.build = found ? found->build : 0;
    }
    return out;
}

std::string update_series(std::string_view key, std::string_view version) {
    const std::string runtime_name = split_list_key(key).runtime;
    const std::string_view runtime = runtime_name;
    if (runtime == "node" || runtime == "postgresql") {
        return first_parts(version, 1);
    }
    if (runtime == "bun") {
        // A project names its Bun as "1.3" (D31), and 1.4 can change what it
        // runs: a new minor is a new series, for you to choose, not an update.
        return first_parts(version, 2);
    }
    if (runtime == "deno" || runtime == "mailpit" || runtime == "garnet" ||
        runtime == "phpmyadmin" || runtime == "adminer" || runtime == "php-redis") {
        return {};
    }
    return first_parts(version, 2);
}

std::vector<UpstreamVersion> parse_php_sums(std::string_view text) {
    // A rebuild has a number after the version ("php-8.5.12-1-nts-...").
    static const std::regex re(R"(php-(\d+\.\d+\.\d+)(?:-\d+)?-nts-Win32-vs1[67]-x64\.zip)");
    return newest_by_series("php", regex_versions(text, re));
}

std::vector<UpstreamVersion> parse_node_index(std::string_view text) {
    const auto doc = parse_json(text);
    std::vector<std::string> versions;
    if (doc && doc->is_array()) {
        for (const json& r : *doc) {
            // "lts": false, or the LTS line's name ("Krypton").
            const bool lts = r.is_object() && r.contains("lts") && r.at("lts").is_string();
            bool windows = false;
            if (r.is_object() && r.contains("files") && r.at("files").is_array()) {
                for (const json& f : r.at("files")) {
                    windows = windows || (f.is_string() && f.get<std::string>() == "win-x64-zip");
                }
            }
            const std::string v = text_of(r, "version");
            if (lts && windows && v.starts_with('v')) {
                versions.push_back(v.substr(1));
            }
        }
    }
    return newest_by_series("node", versions);
}

std::vector<std::string> parse_mariadb_majors(std::string_view text) {
    std::vector<std::string> out;
    const auto doc = parse_json(text);
    if (!doc || !doc->is_object() || !doc->contains("major_releases") || !doc->at("major_releases").is_array()) {
        return out;
    }
    for (const json& m : doc->at("major_releases")) {
        if (text_of(m, "release_status") == "Stable" &&
            text_of(m, "release_support_type").find("Long Term") != std::string::npos) {
            out.push_back(text_of(m, "release_id"));
        }
    }
    return out;
}

std::optional<std::string> parse_mariadb_latest(std::string_view text) {
    const auto doc = parse_json(text);
    if (!doc || !doc->is_object() || !doc->contains("releases") || !doc->at("releases").is_object()) {
        return std::nullopt;
    }
    std::optional<std::string> best;
    for (const auto& [id, release] : doc->at("releases").items()) {
        if (Version::parse(id) && (!best || newer(id, *best))) {
            best = id;
        }
    }
    return best;
}

std::vector<UpstreamVersion> parse_composer_versions(std::string_view text) {
    const auto doc = parse_json(text);
    std::vector<std::string> versions;
    if (doc && doc->is_object()) {
        // "stable": the newest; "2.2": the LTS line for old PHP. Both are offered.
        for (const auto& [key, list] : doc->items()) {
            if ((key != "stable" && key != "2.2") || !list.is_array()) {
                continue;
            }
            for (const json& r : list) {
                const std::string v = text_of(r, "version");
                if (v.starts_with("2.")) {
                    versions.push_back(v);
                }
            }
        }
    }
    return newest_by_series("composer", versions);
}

std::vector<UpstreamVersion> parse_nginx_page(std::string_view html) {
    static const std::regex re(R"(nginx-(\d+\.(\d+)\.\d+)\.zip)");
    std::vector<std::string> stable;
    const std::string s(html);
    for (std::sregex_iterator it(s.begin(), s.end(), re), end; it != end; ++it) {
        // Even minor: a stable branch (1.30); odd: mainline (1.31).
        if (std::stoi((*it)[2].str()) % 2 == 0) {
            stable.push_back((*it)[1].str());
        }
    }
    return newest_by_series("nginx", stable);
}

std::vector<UpstreamVersion> parse_postgres_versions(std::string_view text) {
    std::vector<UpstreamVersion> out;
    const auto doc = parse_json(text);
    if (!doc || !doc->is_array()) {
        return out;
    }
    for (const json& r : *doc) {
        if (!r.is_object() || !r.contains("supported") || !r.at("supported").is_boolean() || !r.at("supported").get<bool>()) {
            continue;
        }
        const std::string major = text_of(r, "major");
        // "latestMinor" is a number in some answers and text in others.
        std::string minor;
        if (r.contains("latestMinor")) {
            const json& m = r.at("latestMinor");
            minor = m.is_string() ? m.get<std::string>() : m.is_number_integer() ? std::to_string(m.get<int>()) : "";
        }
        std::string version = major;
        version.append(".").append(minor);
        if (!major.empty() && !minor.empty() && Version::parse(version)) {
            out.push_back({major, std::move(version)});
        }
    }
    return out;
}

std::vector<UpstreamVersion> parse_wordpress_stable_check(std::string_view text) {
    const auto doc = parse_json(text);
    std::vector<std::string> versions;
    if (doc && doc->is_object()) {
        for (const auto& [v, state] : doc->items()) {
            if (state.is_string() && (state.get<std::string>() == "latest" || state.get<std::string>() == "outdated")) {
                versions.push_back(v);
            }
        }
    }
    return newest_by_series("wordpress", versions);
}

std::optional<std::string> parse_phpmyadmin_version(std::string_view text) {
    const auto doc = parse_json(text);
    const std::string v = doc ? text_of(*doc, "version") : std::string();
    return Version::parse(v) ? std::optional<std::string>(v) : std::nullopt;
}

std::optional<std::string> parse_github_latest(std::string_view text, std::string_view tag_prefix) {
    const auto doc = parse_json(text);
    if (!doc || !doc->is_object()) {
        return std::nullopt;
    }
    const auto flag = [&doc](const char* key) {
        return doc->contains(key) && doc->at(key).is_boolean() && doc->at(key).get<bool>();
    };
    std::string tag = text_of(*doc, "tag_name");
    if (flag("prerelease") || flag("draft") || !tag.starts_with(tag_prefix)) {
        return std::nullopt;
    }
    tag.erase(0, tag_prefix.size());
    return Version::parse(tag) ? std::optional<std::string>(tag) : std::nullopt;
}

std::vector<UpstreamVersion> parse_valkey_releases(std::string_view text) {
    const auto doc = parse_json(text);
    std::vector<std::string> versions;
    if (doc && doc->is_array()) {
        for (const json& r : *doc) {
            if (!r.is_object()) {
                continue;
            }
            const auto flag = [&r](const char* key) {
                return r.contains(key) && r.at(key).is_boolean() && r.at(key).get<bool>();
            };
            // "9.2.1" only: never "9.2.0-rc1", "v9.2.1" or "9.2" (a tag
            // that isn't a release Valkey builds archives for).
            static const std::regex re(R"(\d{1,3}\.\d{1,3}\.\d{1,4})");
            const std::string tag = text_of(r, "tag_name");
            if (!flag("prerelease") && !flag("draft") && std::regex_match(tag, re)) {
                versions.push_back(tag);
            }
        }
    }
    return newest_by_series("valkey", versions);
}

std::vector<UpstreamVersion> parse_python_release(std::string_view text) {
    static const std::regex re(R"(^cpython-(\d+\.\d+\.\d+)\+\d{8}-x86_64-pc-windows-msvc-install_only_stripped\.tar\.gz$)");
    const auto doc = parse_json(text);
    std::vector<std::string> versions;
    if (doc && doc->is_object() && doc->contains("assets") && doc->at("assets").is_array()) {
        for (const json& a : doc->at("assets")) {
            const std::string name = text_of(a, "name");
            std::smatch m;
            if (std::regex_match(name, m, re)) {
                versions.push_back(m[1].str());
            }
        }
    }
    return newest_by_series("python", versions);
}

std::vector<UpstreamVersion> parse_apachelounge_page(std::string_view html) {
    // "Win64" has been "win64" on some releases (2.4.63).
    static const std::regex re(R"(httpd-(\d+\.\d+\.\d+)-\d+-[Ww]in64-VS\d+\.zip)");
    return newest_by_series("apache", regex_versions(html, re));
}

std::optional<std::string> parse_dotnet_releases(std::string_view text) {
    const auto doc = parse_json(text);
    const std::string v = doc ? text_of(*doc, "latest-runtime") : std::string();
    return Version::parse(v) ? std::optional<std::string>(v) : std::nullopt;
}

std::optional<std::string> parse_mysql_page(std::string_view html) {
    // The Windows zip's name: never a number elsewhere on the page.
    static const std::regex re(R"(mysql-(8\.4\.\d+)-winx64\.zip)");
    std::optional<std::string> best;
    for (const std::string& v : regex_versions(html, re)) {
        if (!best || newer(v, *best)) {
            best = v;
        }
    }
    return best;
}

std::optional<std::string> parse_pecl_stable(std::string_view text) {
    std::string v(text);
    while (!v.empty() && (v.back() == '\n' || v.back() == '\r' || v.back() == ' ')) {
        v.pop_back();
    }
    return Version::parse(v) ? std::optional<std::string>(v) : std::nullopt;
}

bool update_series_wanted(std::string_view key, std::string_view series,
                          const std::vector<std::string>& listed_series) {
    const std::string runtime_name = split_list_key(key).runtime;
    const std::string_view runtime = runtime_name;
    const auto at_least = [&series](std::string_view floor) {
        const auto s = Version::parse(series);
        const auto f = Version::parse(floor);
        return s && f && !(*s < *f);
    };
    if (runtime == "php") {
        return at_least("8.2");
    }
    if (runtime == "mariadb") {
        return at_least("11.4");  // its finder offers long-term series only
    }
    if (runtime == "mysql") {
        return series == "8.4";  // D28: the 8.4 LTS only
    }
    if (runtime == "postgresql") {
        return at_least("17");
    }
    if (runtime == "node") {
        return at_least("22");  // its finder offers LTS lines only
    }
    if (runtime == "python") {
        return at_least("3.12");
    }
    if (runtime == "valkey") {
        // D39 (Q3): 9.2 or later, then only a series newer than the listed
        // one (compare_updates offers just the newest of them).
        return at_least("9.2") && std::all_of(listed_series.begin(), listed_series.end(), [&series](const std::string& l) {
                   return newer(series, l);
               });
    }
    // Others: only a series newer than any listed (a new nginx stable branch,
    // a new Composer or WordPress minor).
    return std::all_of(listed_series.begin(), listed_series.end(),
                       [&series](const std::string& l) { return newer(series, l); });
}

std::vector<UpdateRow> compare_updates(const std::map<std::string, std::vector<std::string>>& listed,
                                       const std::map<std::string, FinderAnswer>& found, const ListedBuilds& builds) {
    std::vector<UpdateRow> out;
    for (const auto& [runtime, versions] : listed) {
        if (order_of(runtime) >= kOrder.size()) {
            continue;  // FloServer's own installer and anything else without a finder
        }
        // The newest listed version of each series.
        std::map<std::string, std::string> have;
        std::vector<std::string> listed_series;
        for (const std::string& v : versions) {
            const std::string s = update_series(runtime, v);
            auto& slot = have[s];
            if (slot.empty() || newer(v, slot)) {
                slot = v;
            }
        }
        listed_series.reserve(have.size());
        for (const auto& [s, v] : have) {
            listed_series.push_back(s);
        }
        // D40: Linux and macOS are offered the series the Windows list has
        // (Bun 1.3 beside 1.4), so the platforms can match; with none of
        // their own yet, newer series are judged against Windows' too.
        std::set<std::string> windows_series;
        if (const ListKey key = split_list_key(runtime); !key.platform.empty()) {
            if (const auto w = listed.find(key.runtime); w != listed.end()) {
                for (const std::string& v : w->second) {
                    windows_series.insert(update_series(key.runtime, v));
                }
            }
        }
        const std::vector<std::string> judged_against =
            versions.empty() && !windows_series.empty() ? std::vector<std::string>(windows_series.begin(), windows_series.end())
                                                        : listed_series;
        const auto wanted = [&](const std::string& series) {
            return windows_series.contains(series) || update_series_wanted(runtime, series, judged_against);
        };
        const auto f = found.find(runtime);
        if (f != found.end() && f->second.not_yet) {
            continue;  // D40: not built for this platform yet, and not listed
        }
        if (f == found.end() || !f->second.problem.empty()) {
            UpdateRow row;
            row.runtime = runtime;
            row.title = title_of(runtime, "");
            row.kind = UpdateKind::Failed;
            row.detail = f == found.end() ? "not checked" : f->second.problem;
            out.push_back(std::move(row));
            continue;
        }
        // A site that names none of the listed series: its answer has changed
        // (or isn't what was asked for), never "up to date".
        // (A new series FloServer would offer counts: Composer names only its
        // newest minor and 2.2.)
        const bool any_listed = std::any_of(f->second.versions.begin(), f->second.versions.end(),
                                            [&](const UpstreamVersion& u) {
                                                return have.contains(u.series) || wanted(u.series);
                                            });
        if (!any_listed) {
            UpdateRow row;
            row.runtime = runtime;
            row.title = title_of(runtime, "");
            row.kind = UpdateKind::Failed;
            row.detail = f->second.source + " named none of the listed series (the site may have changed)";
            out.push_back(std::move(row));
            continue;
        }
        std::set<std::string> seen;
        for (const UpstreamVersion& u : f->second.versions) {
            const auto h = have.find(u.series);
            UpdateRow row;
            row.runtime = runtime;
            row.series = u.series;
            row.title = title_of(runtime, u.series);
            row.latest = u.version;
            if (h != have.end()) {
                seen.insert(u.series);
                row.listed = h->second;
                row.kind = newer(u.version, h->second) ? UpdateKind::Update : UpdateKind::UpToDate;
                if (row.kind == UpdateKind::UpToDate && u.build > 0 && u.version == h->second) {
                    // Our newer build of the same version (a library fixed in it).
                    int listed_build = 0;
                    if (const auto b = builds.find(runtime); b != builds.end()) {
                        if (const auto v = b->second.find(u.version); v != b->second.end()) {
                            listed_build = v->second;
                        }
                    }
                    if (u.build > listed_build) {
                        row.kind = UpdateKind::Update;
                        row.detail = "build " + std::to_string(u.build) + " (the list has build " +
                                     std::to_string(listed_build) + ")";
                    }
                }
                row.ticked = row.kind == UpdateKind::Update;
                if (row.kind == UpdateKind::Update && runtime == "php-redis") {
                    // PECL names the source release; its Windows builds can come later.
                    row.ticked = false;
                    row.detail = "check that its Windows builds are out for each PHP series";
                }
            } else if (wanted(u.series)) {
                row.kind = UpdateKind::NewSeries;
            } else {
                continue;
            }
            out.push_back(std::move(row));
        }
        // A listed series the site no longer names (ended): shown as it is.
        for (const auto& [s, v] : have) {
            if (!seen.contains(s)) {
                UpdateRow row;
                row.runtime = runtime;
                row.series = s;
                row.title = title_of(runtime, s);
                row.listed = v;
                row.latest = v;
                row.kind = UpdateKind::UpToDate;
                row.detail = "no longer named on its site";
                out.push_back(std::move(row));
            }
        }
    }
    // D39 (Q3): a runtime listed one series at a time is offered only its
    // newest new series (Valkey 9.3 and 10.0 out: 10.0 alone).
    std::map<std::string, std::string> newest_new;
    for (const UpdateRow& r : out) {
        if (r.kind == UpdateKind::NewSeries && one_series_at_a_time(split_list_key(r.runtime).runtime)) {
            std::string& n = newest_new[r.runtime];
            if (n.empty() || newer(r.series, n)) {
                n = r.series;
            }
        }
    }
    std::erase_if(out, [&](const UpdateRow& r) {
        const auto n = newest_new.find(r.runtime);
        return r.kind == UpdateKind::NewSeries && n != newest_new.end() && r.series != n->second;
    });
    std::stable_sort(out.begin(), out.end(), [](const UpdateRow& a, const UpdateRow& b) {
        if (order_of(a.runtime) != order_of(b.runtime)) {
            return order_of(a.runtime) < order_of(b.runtime);
        }
        if (a.runtime != b.runtime) {
            return a.runtime < b.runtime;  // "php" before "php@linux-x64"
        }
        return newer(a.series, b.series);
    });
    return out;
}

namespace {

std::optional<std::string> ask(core::HttpTransport& http, const std::string& url, const std::atomic<bool>* cancel,
                               std::string& error) {
    std::string body;
    bool too_big = false;
    core::HttpLimits limits;
    limits.max_time = std::chrono::seconds{60};
    limits.cancel = cancel;
    const core::HttpReply reply = http.get(url, limits, [&](std::span<const std::uint8_t> chunk) {
        if (body.size() + chunk.size() > kMaxAnswer) {
            too_big = true;
            return false;
        }
        body.append(reinterpret_cast<const char*>(chunk.data()), chunk.size());  // NOLINT(cppcoreguidelines-pro-type-reinterpret-cast)
        return true;
    });
    if (too_big) {
        error = "its answer is larger than expected";
        return std::nullopt;
    }
    if (reply.status != 200 || reply.stopped) {
        if ((reply.status == 403 || reply.status == 429) && url.starts_with("https://api.github.com/")) {
            error = "GitHub's hourly limit for checks without an account is used up; try again in an hour";
        } else {
            error = reply.status == 0 ? (reply.error.empty() ? "no answer" : reply.error)
                                      : "HTTP " + std::to_string(reply.status);
        }
        return std::nullopt;
    }
    return body;
}

}  // namespace

// "zip", "tar.gz", "tar.xz" by the file's name.
std::string archive_kind(std::string_view file) {
    return file.ends_with(".zip") ? "zip" : file.ends_with(".tar.xz") ? "tar.xz" : "tar.gz";
}

// The HTTP status of `url`, or -1 when it answers 200 with something that
// isn't a `kind` archive (an error page).
int archive_exists(core::HttpTransport& http, const std::string& url, const std::atomic<bool>* cancel,
                   const std::string& kind) {
    core::HttpLimits limits;
    limits.max_time = std::chrono::seconds{30};
    limits.cancel = cancel;
    bool right = false;
    const core::HttpReply reply = http.get(url, limits, [&](std::span<const std::uint8_t> chunk) {
        const auto starts = [&chunk](std::initializer_list<std::uint8_t> magic) {
            return chunk.size() >= magic.size() && std::equal(magic.begin(), magic.end(), chunk.begin());
        };
        right = kind == "zip"      ? starts({'P', 'K', 3, 4})
                : kind == "tar.xz" ? starts({0xFD, '7', 'z', 'X', 'Z', 0})
                                   : starts({0x1F, 0x8B});
        return false;
    });
    return reply.status == 200 && !right ? -1 : reply.status;
}

std::optional<std::string> our_releases_text(core::HttpTransport& http, const std::atomic<bool>* cancel,
                                             std::string& error) {
    // GitHub gives 100 releases a page, newest first: up to 5 pages, so a
    // runtime built rarely (MariaDB for macOS) isn't missed behind PHP's.
    json all = json::array();
    for (int page = 1; page <= 5; ++page) {
        std::string url(kOurReleases);
        if (page > 1) {
            url += "&page=";
            url += std::to_string(page);
        }
        auto text = ask(http, url, cancel, error);
        if (!text) {
            if (page > 1) {
                error.insert(0, url + ": ");
            }
            return std::nullopt;
        }
        const auto doc = parse_json(*text);
        if (!doc || !doc->is_array()) {
            return text;  // said as unreadable by the reader, as before
        }
        for (const json& r : *doc) {
            all.push_back(r);
        }
        if (doc->size() < 100) {
            break;
        }
    }
    return all.dump();
}

std::vector<std::string> tag_versions(std::string_view text, std::string_view tag_prefix) {
    const auto doc = parse_json(text);
    std::vector<std::string> out;
    if (doc && doc->is_array()) {
        // The prefixes ("bun-v", "") have no regex characters.
        const std::regex re("refs/tags/" + std::string(tag_prefix) + R"((\d{1,4}\.\d{1,4}\.\d{1,4}))");
        for (const json& r : *doc) {
            std::smatch m;
            const std::string ref = r.is_object() ? text_of(r, "ref") : std::string();
            if (std::regex_match(ref, m, re) && Version::parse(m[1].str())) {
                out.push_back(m[1].str());
            }
        }
    }
    return out;
}

std::vector<UpstreamVersion> parse_release_tags(std::string_view text, std::string_view tag_prefix,
                                                std::string_view runtime, const std::string& latest) {
    const auto top = Version::parse(latest);
    std::vector<std::string> versions;
    for (std::string& v : tag_versions(text, tag_prefix)) {
        // Never past the highest released tag: a tag can come before its build.
        const auto parsed = Version::parse(v);
        if (parsed && (!top || !(*top < *parsed))) {
            versions.push_back(std::move(v));
        }
    }
    if (top) {
        versions.push_back(latest);
    }
    return newest_by_series(runtime, versions);
}

// D28, D40: Oracle's names for a MySQL 8.4 version on a platform ("" is
// Windows). macOS's carries the macOS it's built on, newest first.
std::vector<std::string> mysql_files(const std::string& v, std::string_view platform) {
    if (platform == "linux-x64") {
        return {"mysql-" + v + "-linux-glibc2.28-x86_64-minimal.tar.xz"};
    }
    if (platform == "macos-arm64") {
        // Oldest macOS first, so a build runs on as many Macs as it can
        // (Apple went from macOS 15 to 26).
        std::vector<std::string> out;
        for (const int mac : {14, 15, 26, 27}) {
            out.push_back("mysql-" + v + "-macos" + std::to_string(mac) + "-arm64.tar.gz");
        }
        return out;
    }
    return {"mysql-" + v + "-winx64.zip"};
}

std::size_t runtimes_to_ask(const std::map<std::string, std::vector<std::string>>& listed) {
    return static_cast<std::size_t>(std::count_if(listed.begin(), listed.end(), [](const auto& entry) {
        return order_of(entry.first) < kOrder.size();
    }));
}

std::map<std::string, FinderAnswer> find_updates(core::HttpTransport& http,
                                                 const std::map<std::string, std::vector<std::string>>& listed,
                                                 const std::atomic<bool>* cancel,
                                                 const std::function<void(std::string_view)>& progress,
                                                 const std::string& save_dir) {
    std::map<std::string, FinderAnswer> out;
    // One address per runtime, then how to read it. A runtime whose answer
    // is two steps (MariaDB) reads the second in its own step.
    // D40: one answer per address for the whole check: Linux's and macOS's
    // keys ask the same sites as Windows' (GitHub allows 60 asks an hour).
    std::map<std::string, std::pair<std::optional<std::string>, std::string>> answers;
    const auto fetch = [&](const std::string& url, std::string& error) -> std::optional<std::string> {
        const auto known = answers.find(url);
        if (known != answers.end()) {
            error = known->second.second;
            return known->second.first;
        }
        auto text = url == kOurReleases ? our_releases_text(http, cancel, error) : ask(http, url, cancel, error);
        if (cancel == nullptr || !cancel->load()) {
            answers[url] = {text, error};
        }
        return text;
    };
    const auto get = [&](FinderAnswer& a, const std::string& url) -> std::optional<std::string> {
        a.source = url;
        std::string error;
        auto text = fetch(url, error);
        if (!text) {
            a.problem = url + ": " + error;
        } else if (!save_dir.empty()) {
            std::string name = url.substr(url.find("//") + 2);
            std::replace_if(name.begin(), name.end(), [](char c) { return c == '/' || c == '?' || c == ':'; }, '_');
            std::string ignored;
            (void)core::write_file_atomically(core::path_from_utf8(save_dir) / core::path_from_utf8(name), *text, ignored);
        }
        return text;
    };
    const auto one = [](std::string_view runtime, std::optional<std::string> v) {
        return v ? std::vector<UpstreamVersion>{{update_series(runtime, *v), *v}} : std::vector<UpstreamVersion>{};
    };
    // Bun and Valkey (D40): each series' newest from the project's tags,
    // never past the highest tag that has a stable release. Not the list of
    // 100 releases (their long notes: GitHub didn't answer it in one piece,
    // WinHTTP 12152), nor "latest" (GitHub's badge goes by date, and Valkey
    // releases older lines after newer ones).
    const auto from_tags = [&](FinderAnswer& a, const std::string& repo, const std::string& prefix,
                               std::string_view rt) -> std::optional<std::vector<UpstreamVersion>> {
        json all = json::array();
        std::string previous;
        for (int page = 1; page <= 5; ++page) {
            std::string url = "https://api.github.com/repos/";
            url += repo;
            url += "/git/matching-refs/tags/";
            url += prefix;
            url += "?per_page=100";
            if (page > 1) {
                url += "&page=";
                url += std::to_string(page);
            }
            const auto text = get(a, url);
            if (!text) {
                return std::nullopt;
            }
            if (*text == previous) {
                break;  // not paged: the same answer again
            }
            const auto doc = parse_json(*text);
            if (!doc || !doc->is_array()) {
                a.problem = url + ": its answer isn't a list of tags (the site may have changed)";
                return std::nullopt;
            }
            for (const json& r : *doc) {
                all.push_back(r);
            }
            if (doc->size() < 100) {
                break;
            }
            previous = *text;
        }
        const std::string tags = all.dump();
        std::vector<std::string> newest_first = tag_versions(tags, prefix);
        std::sort(newest_first.begin(), newest_first.end(), [](const std::string& x, const std::string& y) {
            return newer(x, y);
        });
        // The highest tag with a stable release (a tag can come before its
        // build); up to 3 tried.
        for (std::size_t i = 0; i < newest_first.size() && i < 3; ++i) {
            std::string url = "https://api.github.com/repos/";
            url += repo;
            url += "/releases/tags/";
            url += prefix;
            url += newest_first[i];
            std::string error;
            const auto release = fetch(url, error);
            if (!release) {
                if (error == "HTTP 404") {
                    continue;
                }
                a.source = url;
                a.problem = url;
                a.problem += ": ";
                a.problem += error;
                return std::nullopt;
            }
            if (parse_github_latest(*release, prefix) == newest_first[i]) {
                return parse_release_tags(tags, prefix, rt, newest_first[i]);
            }
        }
        a.problem = "https://github.com/" + repo + ": none of its newest tags has a stable release yet";
        return std::nullopt;
    };
    for (const auto& [runtime, versions] : listed) {
        if (cancel != nullptr && cancel->load()) {
            break;
        }
        if (order_of(runtime) >= kOrder.size()) {
            continue;
        }
        if (progress) {
            progress(runtime);
        }
        FinderAnswer a;
        std::vector<UpstreamVersion> got;
        bool read = true;
        const auto via = [&](const std::string& url, const auto& parse) {
            if (const auto text = get(a, url)) {
                got = parse(*text);
            } else {
                read = false;
            }
        };
        // Linux and macOS: FloServer's own builds, or the project's downloads,
        // whose versions are the same as Windows' (one finder for both).
        const ListKey k = split_list_key(runtime);
        const std::string& name = k.platform.empty() ? runtime : k.runtime;
        if (!k.platform.empty() && ours_on(k.runtime, k.platform)) {
            // D36.3: FloServer's own builds, from its runtimes repository.
            via(std::string(kOurReleases),
                [&](std::string_view t) { return parse_our_releases(t, k.runtime, k.platform); });
            if (read && got.empty()) {
                if (versions.empty()) {
                    a.not_yet = true;  // D40: not built yet and not listed: no row
                } else {
                    a.problem = std::string(kRuntimesRepo) + " has no " + k.platform + " build of " + k.runtime +
                                " yet: run its workflow there first";
                }
                read = false;
            }
        } else if (!k.platform.empty() && !official_on(k.runtime, k.platform)) {
            a.problem = "FloServer doesn't list " + k.runtime + " for " + k.platform;
            read = false;
        } else if (name == "valkey") {
            // D39: release candidates never ("9.3.0-rc1" isn't x.y.z). Its
            // archives are on download.valkey.io, fetched by plan_fetch.
            if (auto v = from_tags(a, "valkey-io/valkey", "", "valkey")) {
                got = std::move(*v);
            } else {
                read = false;
            }
        } else if (name == "php") {
            via("https://downloads.php.net/~windows/releases/sha256sum.txt", parse_php_sums);
        } else if (name == "node") {
            via("https://nodejs.org/dist/index.json", parse_node_index);
        } else if (name == "composer") {
            via("https://getcomposer.org/versions", parse_composer_versions);
        } else if (name == "nginx") {
            via("https://nginx.org/en/download.html", parse_nginx_page);
        } else if (name == "postgresql") {
            via("https://www.postgresql.org/versions.json", parse_postgres_versions);
        } else if (name == "wordpress") {
            via("https://api.wordpress.org/core/stable-check/1.0/", parse_wordpress_stable_check);
        } else if (name == "apache") {
            via("https://www.apachelounge.com/download/", parse_apachelounge_page);
        } else if (name == "python") {
            via("https://api.github.com/repos/astral-sh/python-build-standalone/releases/latest", parse_python_release);
        } else if (name == "phpmyadmin") {
            via("https://www.phpmyadmin.net/home_page/version.json",
                [&](std::string_view t) { return one(name, parse_phpmyadmin_version(t)); });
        } else if (name == "mysql") {
            // dev.mysql.com doesn't answer programs reliably: Oracle's download
            // server is asked for the next 8.4 patches' files instead. Linux and
            // macOS start from the Windows list's newest when they have none.
            const std::vector<std::string>& from =
                versions.empty() && !k.platform.empty() && listed.contains("mysql") ? listed.at("mysql") : versions;
            std::optional<Version> newest;
            for (const std::string& v : from) {
                const auto parsed = Version::parse(v);
                if (parsed && parsed->parts().size() == 3 && update_series("mysql", v) == "8.4" &&
                    (!newest || *newest < *parsed)) {
                    newest = parsed;
                }
            }
            a.source = "https://cdn.mysql.com/Downloads/MySQL-8.4/";
            if (!newest) {
                a.problem = "no MySQL 8.4 version in the list to look from";
                read = false;
            } else {
                // Every one of the next patches: an older one is moved to Oracle's
                // archive when a newer comes out, so a gap doesn't end the search.
                // A platform's first look checks the start version too.
                const auto patch = newest->parts().back();
                const bool check_start = versions.empty() && !k.platform.empty();
                std::string latest = check_start ? std::string() : newest->to_string();
                for (auto next = check_start ? patch : patch + 1; next <= patch + 8 && read; ++next) {
                    const std::string v = "8.4." + std::to_string(next);
                    for (const std::string& file : mysql_files(v, k.platform)) {
                        const std::string url = a.source + file;
                        const int status = archive_exists(http, url, cancel, archive_kind(file));
                        if (status == 200) {
                            latest = v;
                            break;
                        }
                        if (status != 404) {
                            a.problem = url + (status == 0     ? ": no answer"
                                               : status == -1 ? ": HTTP 200 but not a " + archive_kind(file)
                                                               : ": HTTP " + std::to_string(status));
                            read = false;
                            break;
                        }
                    }
                }
                if (read && !latest.empty()) {
                    got.push_back({"8.4", latest});
                }
            }
        } else if (name == "php-redis") {
            via("https://pecl.php.net/rest/r/redis/stable.txt", [&](std::string_view t) { return one(name, parse_pecl_stable(t)); });
        } else if (name == "dotnet") {
            // Garnet's runtime: the channel of the listed one ("10.0").
            const std::string channel = versions.empty() ? std::string("10.0") : update_series("dotnet", versions.front());
            via("https://builds.dotnet.microsoft.com/dotnet/release-metadata/" + channel + "/releases.json",
                [&](std::string_view t) {
                    const auto v = parse_dotnet_releases(t);
                    return v ? std::vector<UpstreamVersion>{{channel, *v}} : std::vector<UpstreamVersion>{};
                });
        } else if (name == "bun") {
            // Each series' newest: Bun 1.3 beside 1.4 (every platform needs
            // the series Windows lists).
            if (auto v = from_tags(a, "oven-sh/bun", "bun-v", "bun")) {
                got = std::move(*v);
            } else {
                read = false;
            }
        } else if (name == "mariadb") {
            if (const auto majors = get(a, "https://downloads.mariadb.org/rest-api/mariadb/")) {
                for (const std::string& series : parse_mariadb_majors(*majors)) {
                    if (!update_series_wanted("mariadb", series, {})) {
                        continue;
                    }
                    const auto latest = get(a, "https://downloads.mariadb.org/rest-api/mariadb/" + series + "/latest/");
                    if (!latest) {
                        read = false;
                        break;
                    }
                    if (const auto v = parse_mariadb_latest(*latest)) {
                        got.push_back({series, *v});
                    }
                }
            } else {
                read = false;
            }
        } else {
            // GitHub releases: Bun (each series' newest: a project names its
            // Bun's minor, and every platform needs the series Windows lists),
            // then Deno, Mailpit, Garnet (the latest only).
            const std::map<std::string, std::pair<std::string, std::string>> github = {
                {"deno", {"denoland/deno", "v"}},
                {"mailpit", {"axllent/mailpit", "v"}},
                {"adminer", {"vrana/adminer", "v"}},
                {"garnet", {"microsoft/garnet", "v"}},
            };
            const auto g = github.find(name);
            if (g == github.end()) {
                continue;
            }
            via("https://api.github.com/repos/" + g->second.first + "/releases/latest",
                [&](std::string_view t) { return one(name, parse_github_latest(t, g->second.second)); });
        }
        if (a.not_yet) {
            out[runtime] = std::move(a);
            continue;
        }
        if (read && got.empty() && a.problem.empty()) {
            a.problem = a.source + ": no version could be read from its answer (the site may have changed)";
        } else if (read) {
            a.problem.clear();
        }
        a.versions = std::move(got);
        out[runtime] = std::move(a);
    }
    return out;
}

bool version_newer(std::string_view a, std::string_view b) { return newer(a, b); }

std::string platform_name(std::string_view platform) {
    if (platform.empty() || platform == "any") {
        return "";
    }
    if (platform == "windows-x64") {
        return "Windows";
    }
    if (platform == "linux-x64") {
        return "Linux";
    }
    if (platform == "macos-arm64") {
        return "macOS";
    }
    if (platform == "macos-x64") {
        return "macOS Intel";
    }
    if (const auto dash = platform.find('-'); dash != std::string_view::npos) {
        std::string os(platform.substr(0, dash));
        os = os == "linux" ? "Linux" : os == "windows" ? "Windows" : os == "macos" ? "macOS" : os;
        return os + " " + std::string(platform.substr(dash + 1));
    }
    return std::string(platform);
}


void add_platform_notes(std::vector<UpdateRow>& rows) {
    // base runtime -> platform -> series -> the site's newest; and the
    // platforms whose site couldn't be read (nothing is known of them).
    std::map<std::string, std::map<std::string, std::map<std::string, std::string>>> latest;
    std::map<std::string, std::set<std::string>> failed;
    for (const UpdateRow& r : rows) {
        const ListKey k = split_list_key(r.runtime);
        if (r.kind == UpdateKind::Failed) {
            failed[k.runtime].insert(k.platform);
        } else if (!r.latest.empty()) {
            latest[k.runtime][k.platform][r.series] = r.latest;
        }
    }
    for (UpdateRow& r : rows) {
        if (r.kind == UpdateKind::Failed || r.latest.empty()) {
            continue;
        }
        const ListKey k = split_list_key(r.runtime);
        const auto platforms = latest.find(k.runtime);
        if (platforms == latest.end()) {
            continue;
        }
        std::string runtime_name = runtime_title(k.runtime, "", "");
        while (!runtime_name.empty() && runtime_name.back() == ' ') {
            runtime_name.pop_back();
        }
        std::string note;
        for (const auto& [platform, series] : platforms->second) {
            if (platform == k.platform || failed[k.runtime].contains(platform)) {
                continue;
            }
            const auto other = series.find(r.series);
            // A series the other platform never had is only news for a new series.
            if (other == series.end() ? r.kind != UpdateKind::NewSeries : !newer(r.latest, other->second)) {
                continue;
            }
            const std::string name = platform.empty() ? std::string("Windows") : platform_name(platform);
            if (!note.empty()) {
                note += "; ";
            }
            // Files from a project's site may lag there; ours need a workflow run.
            note += name;
            note += ' ';
            note += r.latest;
            if (!ours_on(k.runtime, platform)) {
                note += " isn't on its site yet";
            } else {
                note += " not built yet: run the ";
                note += runtime_name;
                note += " workflow in floserver-runtimes";
            }
        }
        r.note = std::move(note);
    }
}

}  // namespace floserver::manifest_tool
