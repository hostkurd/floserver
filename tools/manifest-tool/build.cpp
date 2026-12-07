#include "build.h"

#include "updates.h"

#include "floserver/core/encoding.h"
#include "floserver/core/garnet.h"
#include "floserver/core/manifest.h"
#include "floserver/core/version.h"

#include <monocypher-ed25519.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <charconv>
#include <array>
#include <cstdio>
#include <initializer_list>
#include <map>
#include <regex>

namespace floserver::manifest_tool {

namespace {

using nlohmann::json;
using namespace floserver::core;

struct CatalogEntry {
    std::string_view name;
    // Files of this runtime that are deliberately not listed (other builds of
    // the same release); anything else that doesn't match file_pattern is an error.
    std::string_view other_builds;
    std::string_view license;
    std::string_view platform;
    std::string_view variant;
    // File name pattern; {v} is replaced by the version from the folder name.
    std::string_view file_pattern;
    // Official download address for the fallback, or empty when there is no
    // stable direct link. {v} = version, {file} = file name.
    std::string_view upstream;
};

// The runtimes FloServer knows: Windows x64 (1.0), then Linux x64 and macOS
// arm64 (D36.3, D39, D40): FloServer's own builds or the projects' own
// downloads, as updates.h's kPlatformRuntimes says. Add a row here before
// publishing a new kind of runtime.
constexpr std::array<CatalogEntry, 44> kCatalog = {{
    {"php", R"(php-{v}(-\d+)?-Win32-vs1[67]-x64\.zip)", "PHP-3.01", "windows-x64", "nts", R"(php-{v}(-\d+)?-nts-Win32-vs1[67]-x64\.zip)",
     "https://downloads.php.net/~windows/releases/archives/{file}"},
    {"mariadb", "", "GPL-2.0", "windows-x64", "", R"(mariadb-{v}-winx64\.zip)",
     "https://archive.mariadb.org/mariadb-{v}/winx64-packages/{file}"},
    {"node", "", "MIT", "windows-x64", "", R"(node-v{v}-win-x64\.zip)",
     "https://nodejs.org/dist/v{v}/{file}"},
    {"composer", "", "MIT", "any", "", R"(composer\.phar)", "https://getcomposer.org/download/{v}/{file}"},
    // MySQL Community Server (D28): the 8.4 LTS series only, Oracle's ZIP
    // ("noinstall"); its MSI and debug/test builds aren't listed.
    {"mysql", R"(mysql-{v}-winx64(-debug-test\.zip|\.msi))", "GPL-2.0", "windows-x64", "", R"(mysql-{v}-winx64\.zip)",
     "https://cdn.mysql.com/Downloads/MySQL-8.4/{file}"},
    // PostgreSQL (D29): EDB's Windows binaries zip without pgAdmin 4,
    // StackBuilder and the docs ("-server.zip", made by
    // tools/postgresql/make-postgresql-server-zip.ps1); EDB's own zip and installer aren't listed.
    {"postgresql", R"(postgresql-{v}-\d+-windows-x64(-binaries\.zip|\.exe))", "PostgreSQL", "windows-x64", "",
     R"(postgresql-{v}-\d+-windows-x64-server\.zip)", ""},
    {"nginx", "", "BSD-2-Clause", "windows-x64", "", R"(nginx-{v}\.zip)",
     "https://nginx.org/download/{file}"},
    {"apache", "", "Apache-2.0", "windows-x64", "", R"(httpd-{v}-\d+-Win64-VS1[78]\.zip)", ""},
    // The WordPress template's files (D9), copied into each new project.
    {"wordpress", "", "GPL-2.0", "any", "", R"(wordpress-{v}\.zip)", "https://wordpress.org/{file}"},
    // python-build-standalone (D17). Its own names have "+" where the CDN's
    // have "-", so there's no fallback address built from the CDN name.
    {"python", "", "PSF-2.0", "windows-x64", "",
     R"(cpython-{v}-\d{8}-x86_64-pc-windows-msvc-install_only_stripped\.tar\.gz)", ""},
    // phpMyAdmin (an optional tool): PHP code, the same files on every platform.
    {"phpmyadmin", R"(phpMyAdmin-{v}-(english|source)\.(zip|tar\.gz|tar\.xz|7z))", "GPL-2.0-or-later", "any", "",
     R"(phpMyAdmin-{v}-all-languages\.zip)", "https://files.phpmyadmin.net/phpMyAdmin/{v}/{file}"},
    // Adminer (an optional tool for PostgreSQL, D35): one PHP file, all
    // languages and drivers; its English-only, MySQL-only and Editor builds aren't listed.
    {"adminer", R"((adminer-{v}-[a-z-]+|editor-{v}(-[a-z-]+)?)\.php)", "Apache-2.0 OR GPL-2.0-only", "any", "",
     R"(adminer-{v}\.php)", "https://github.com/vrana/adminer/releases/download/v{v}/{file}"},
    // Mailpit (an optional tool, D27): one Go program; its other builds aren't listed.
    {"mailpit", R"(mailpit-(windows-arm64\.zip|(linux|darwin)-[a-z0-9]+\.tar\.gz))", "MIT", "windows-x64", "",
     R"(mailpit-windows-amd64\.zip)", "https://github.com/axllent/mailpit/releases/download/v{v}/{file}"},
    // Redis through Garnet (D30): the framework-dependent Windows x64 build;
    // the .NET runtime it needs is its own (hidden) kind.
    {"garnet", R"((linux|osx|win-arm64|win-x86)-[a-z0-9-]+\.(zip|tar\.xz|tar\.gz))", "MIT", "windows-x64", "",
     R"(win-x64-based-readytorun\.zip)", "https://github.com/microsoft/garnet/releases/download/v{v}/{file}"},
    {"dotnet", R"(dotnet-runtime-{v}-(win-(arm64|x86)|linux-[a-z0-9-]+|osx-[a-z0-9]+)\.(zip|tar\.gz))", "MIT",
     "windows-x64", "", R"(dotnet-runtime-{v}-win-x64\.zip)",
     "https://builds.dotnet.microsoft.com/dotnet/Runtime/{v}/{file}"},
    // PECL's phpredis for one PHP series (NTS x64); the variant ("php8-4")
    // comes from the file name, so each series is its own entry.
    {"php-redis", R"(php_redis-{v}-\d+\.\d+-(ts|nts)-(vs1[67]|vc15)-(x86|x64)\.zip)", "PHP-3.01", "windows-x64", "",
     R"(php_redis-{v}-8\.\d+-nts-vs1[67]-x64\.zip)", "https://downloads.php.net/~windows/pecl/releases/redis/{v}/{file}"},
    // Bun (D31): one program. Two files of one release are listed, the regular
    // build and the "baseline" one for a CPU without AVX2; the installer picks
    // by CPU feature. Its other platforms (FreeBSD and Android too) and profile
    // builds aren't listed.
    {"bun", R"(bun-[a-z0-9-]+\.zip)", "MIT", "windows-x64", "", R"(bun-windows-x64\.zip)",
     "https://github.com/oven-sh/bun/releases/download/bun-v{v}/{file}"},
    {"bun", "", "MIT", "windows-x64", "baseline", R"(bun-windows-x64-baseline\.zip)",
     "https://github.com/oven-sh/bun/releases/download/bun-v{v}/{file}"},
    // Deno (D31): one program; its other builds (and denort, the compile
    // runtime) aren't listed.
    {"deno", R"(deno(?:rt)?-[a-z0-9_]+-[a-z0-9-]+\.zip)", "MIT", "windows-x64", "", R"(deno-x86_64-pc-windows-msvc\.zip)",
     "https://github.com/denoland/deno/releases/download/v{v}/{file}"},
    // D36.3: FloServer's own builds for Linux (hostkurd/floserver-runtimes),
    // where the project publishes none. The CDN name carries the release's
    // build number: <name>-<v>-<build>-<platform>.tar.gz is the asset
    // <name>-<v>-<platform>.tar.gz of release <name>-<v>-<build>. CDN only.
    {"php", "", "PHP-3.01", "linux-x64", "nts", R"(php-{v}-[1-9]\d{0,4}-linux-x64\.tar\.gz)", ""},
    {"nginx", "", "BSD-2-Clause", "linux-x64", "", R"(nginx-{v}-[1-9]\d{0,4}-linux-x64\.tar\.gz)", ""},
    // Redis through Valkey on Linux (D39): the Valkey project's own build for
    // Ubuntu 22.04 (it runs on 24.04 too); its 24.04 and arm64 builds aren't
    // listed. Linux only: Windows keeps Garnet.
    {"valkey", R"(valkey-{v}-(noble-x86_64|(jammy|noble)-arm64)\.tar\.gz)", "BSD-3-Clause", "linux-x64", "",
     R"(valkey-{v}-jammy-x86_64\.tar\.gz)", "https://download.valkey.io/releases/{file}"},
    // D40: the rest of Linux. FloServer's own builds (as PHP's above)...
    {"apache", "", "Apache-2.0", "linux-x64", "", R"(apache-{v}-[1-9]\d{0,4}-linux-x64\.tar\.gz)", ""},
    {"postgresql", "", "PostgreSQL", "linux-x64", "", R"(postgresql-{v}-[1-9]\d{0,4}-linux-x64\.tar\.gz)", ""},
    // ...and the projects' own downloads, checked as on Windows. MySQL's
    // "minimal" build is its stripped one, without debug binaries.
    {"mariadb", "", "GPL-2.0", "linux-x64", "", R"(mariadb-{v}-linux-systemd-x86_64\.tar\.gz)",
     "https://archive.mariadb.org/mariadb-{v}/bintar-linux-systemd-x86_64/{file}"},
    {"mysql", "", "GPL-2.0", "linux-x64", "", R"(mysql-{v}-linux-glibc2\.28-x86_64-minimal\.tar\.xz)",
     "https://cdn.mysql.com/Downloads/MySQL-8.4/{file}"},
    {"node", "", "MIT", "linux-x64", "", R"(node-v{v}-linux-x64\.tar\.gz)", "https://nodejs.org/dist/v{v}/{file}"},
    {"bun", "", "MIT", "linux-x64", "", R"(bun-linux-x64\.zip)",
     "https://github.com/oven-sh/bun/releases/download/bun-v{v}/{file}"},
    {"bun", "", "MIT", "linux-x64", "baseline", R"(bun-linux-x64-baseline\.zip)",
     "https://github.com/oven-sh/bun/releases/download/bun-v{v}/{file}"},
    {"deno", "", "MIT", "linux-x64", "", R"(deno-x86_64-unknown-linux-gnu\.zip)",
     "https://github.com/denoland/deno/releases/download/v{v}/{file}"},
    {"python", "", "PSF-2.0", "linux-x64", "",
     R"(cpython-{v}-\d{8}-x86_64-unknown-linux-gnu-install_only_stripped\.tar\.gz)", ""},
    {"mailpit", "", "MIT", "linux-x64", "", R"(mailpit-linux-amd64\.tar\.gz)",
     "https://github.com/axllent/mailpit/releases/download/v{v}/{file}"},
    // D40: macOS on Apple Silicon (D36.2). FloServer's own builds where the
    // project publishes none (MariaDB and Valkey too)...
    {"php", "", "PHP-3.01", "macos-arm64", "nts", R"(php-{v}-[1-9]\d{0,4}-macos-arm64\.tar\.gz)", ""},
    {"nginx", "", "BSD-2-Clause", "macos-arm64", "", R"(nginx-{v}-[1-9]\d{0,4}-macos-arm64\.tar\.gz)", ""},
    {"apache", "", "Apache-2.0", "macos-arm64", "", R"(apache-{v}-[1-9]\d{0,4}-macos-arm64\.tar\.gz)", ""},
    {"postgresql", "", "PostgreSQL", "macos-arm64", "", R"(postgresql-{v}-[1-9]\d{0,4}-macos-arm64\.tar\.gz)", ""},
    {"mariadb", "", "GPL-2.0", "macos-arm64", "", R"(mariadb-{v}-[1-9]\d{0,4}-macos-arm64\.tar\.gz)", ""},
    {"valkey", "", "BSD-3-Clause", "macos-arm64", "", R"(valkey-{v}-[1-9]\d{0,4}-macos-arm64\.tar\.gz)", ""},
    // ...and the projects' own. MySQL's name carries the macOS it was built on.
    {"mysql", "", "GPL-2.0", "macos-arm64", "", R"(mysql-{v}-macos(1[45]|2\d)-arm64\.tar\.gz)",
     "https://cdn.mysql.com/Downloads/MySQL-8.4/{file}"},
    {"node", "", "MIT", "macos-arm64", "", R"(node-v{v}-darwin-arm64\.tar\.gz)", "https://nodejs.org/dist/v{v}/{file}"},
    {"bun", "", "MIT", "macos-arm64", "", R"(bun-darwin-aarch64\.zip)",
     "https://github.com/oven-sh/bun/releases/download/bun-v{v}/{file}"},
    {"deno", "", "MIT", "macos-arm64", "", R"(deno-aarch64-apple-darwin\.zip)",
     "https://github.com/denoland/deno/releases/download/v{v}/{file}"},
    {"python", "", "PSF-2.0", "macos-arm64", "",
     R"(cpython-{v}-\d{8}-aarch64-apple-darwin-install_only_stripped\.tar\.gz)", ""},
    {"mailpit", "", "MIT", "macos-arm64", "", R"(mailpit-darwin-arm64\.tar\.gz)",
     "https://github.com/axllent/mailpit/releases/download/v{v}/{file}"},
}};

std::string join(std::initializer_list<std::string_view> parts) {
    std::string out;
    for (const std::string_view p : parts) {
        out += p;
    }
    return out;
}

std::string replace_all(std::string text, std::string_view from, std::string_view to) {
    for (std::size_t pos = text.find(from); pos != std::string::npos;
         pos = text.find(from, pos + to.size())) {
        text.replace(pos, from.size(), to);
    }
    return text;
}

std::string regex_escape(std::string_view s) {
    std::string out;
    for (const char c : s) {
        if (std::string_view(R"(\^$.|?*+()[]{})").find(c) != std::string_view::npos) {
            out += '\\';
        }
        out += c;
    }
    return out;
}

// https://<lower-case host>[/<path>], no query, percent signs or dot segments:
// the base every listed URL is built on.
bool is_cdn_base(std::string_view url) {
    constexpr std::string_view kScheme = "https://";
    if (!url.starts_with(kScheme) || url.size() > 200) {
        return false;
    }
    const std::string_view rest = url.substr(kScheme.size());
    const std::string_view host = rest.substr(0, rest.find('/'));
    if (host.empty() || host.front() == '.' || host.back() == '.' || host.front() == '-' ||
        !std::all_of(host.begin(), host.end(), [](char c) {
            return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '.' || c == '-';
        })) {
        return false;
    }
    const std::string_view path = rest.substr(host.size());
    if (!std::all_of(path.begin(), path.end(), [](char c) {
            return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                   c == '/' || c == '-' || c == '_' || c == '.';
        })) {
        return false;
    }
    const std::string padded = std::string(path) + "/";
    return padded.find("/./") == std::string::npos && padded.find("/../") == std::string::npos &&
           padded.find("//") == std::string::npos;
}

std::string archive_of(std::string_view file) {
    if (file.ends_with(".zip")) {
        return "zip";
    }
    if (file.ends_with(".tar.gz")) {
        return "tar.gz";
    }
    if (file.ends_with(".tar.xz")) {
        return "tar.xz";
    }
    return "file";
}

// Runs the finished list through the app's own checks, signed with a
// throwaway key, so the tool never writes a list the app would refuse.
std::optional<std::string> self_check(const std::string& bytes, std::chrono::sys_seconds now,
                                      std::size_t expected, std::size_t expected_templates, bool expected_app,
                                      std::size_t expected_apps) {
    std::array<std::uint8_t, 32> seed{};
    seed.fill(0x5a);
    std::array<std::uint8_t, 64> secret{};
    Ed25519PublicKey pub{};
    crypto_ed25519_key_pair(secret.data(), pub.data(), seed.data());
    std::array<std::uint8_t, 64> sig{};
    crypto_ed25519_sign(sig.data(), secret.data(),
                        reinterpret_cast<const std::uint8_t*>(bytes.data()), bytes.size());
    ManifestCheck check;
    check.trusted_keys = {{"self-check", pub}};
    check.now = now;
    const auto r = open_manifest(
        bytes, json{{"key", "self-check"}, {"signature", to_base64(sig)}}.dump(), check);
    if (!r.manifest) {
        return "the list fails the app's own checks: " + r.message;
    }
    if (!r.warnings.empty()) {
        return "the app would skip an entry: " + r.warnings.front();
    }
    if (r.manifest->runtimes.size() != expected) {
        return "the app reads a different number of runtimes than were written";
    }
    if (r.manifest->templates.size() != expected_templates) {
        return "the app reads a different number of templates than were written";
    }
    if (r.manifest->app.has_value() != expected_app) {
        return "the app doesn't read the FloServer installer that was written";
    }
    if (r.manifest->apps.size() != expected_apps) {
        return "the app doesn't read the FloServer packages that were written";
    }
    return std::nullopt;
}

struct Classified {
    CdnPath parts;
    const CatalogEntry* entry = nullptr;  // set when the list can carry the file
    bool app = false;                     // FloServer's own installer (the list's "app")
    bool note = false;                    // left out on purpose (not an error)
    std::string message;
};

Classified classify(const std::string& path) {
    Classified c;
    // <runtime>/<version>/<file>
    const auto first = path.find('/');
    const auto second = first == std::string::npos ? first : path.find('/', first + 1);
    if (second == std::string::npos || path.find('/', second + 1) != std::string::npos) {
        c.message = path + ": expected <runtime>/<version>/<file>";
        return c;
    }
    c.parts.runtime = path.substr(0, first);
    c.parts.version = path.substr(first + 1, second - first - 1);
    c.parts.file = path.substr(second + 1);
    const std::string& name = c.parts.runtime;
    const std::string& version = c.parts.version;
    const std::string& file = c.parts.file;

    // FloServer's own installer, app/<x.y.z>/FloServer-<x.y.z>-x64.msi, and
    // Linux package, app/<x.y.z>/FloServer-<x.y.z>-linux-x64.tar.gz: the
    // names CI gives them. HostKurd's files, so there's no official one to
    // compare with: their SHA-256 is compared with the CI artifact's by hand.
    if (name == kAppFolder) {
        const auto v = Version::parse(version);
        if (!v || v->parts().size() != 3 || v->to_string() != version) {
            c.message = join({path, ": \"", version, "\" isn't a FloServer version such as 1.2.0"});
        } else if (file == app_file_name(version)) {
            c.app = true;
            c.parts.platform = "windows-x64";
        } else if (file == app_file_name(version, "linux-x64")) {
            c.app = true;
            c.parts.platform = "linux-x64";
        } else {
            c.message = join({path, ": FloServer's installer is named ", app_file_name(version),
                              " and its Linux package ", app_file_name(version, "linux-x64")});
        }
        return c;
    }
    // A runtime may have several rows (Bun's regular and baseline builds): the
    // one whose file name pattern matches, else the first, for its messages.
    const auto named = [&](const CatalogEntry& e) { return e.name == name; };
    auto entry = std::find_if(kCatalog.begin(), kCatalog.end(), named);
    if (entry == kCatalog.end()) {
        c.message = join({path, ": \"", name, "\" isn't a runtime FloServer knows; add it to the catalog"});
        return c;
    }
    if (!Version::parse(version)) {
        c.message = join({path, ": \"", version, "\" isn't a version folder such as 8.5.12"});
        return c;
    }
    // D28: MySQL 8.4 LTS only, never an Innovation release (9.x).
    if (name == "mysql" && !version.starts_with("8.4.")) {
        c.message = join({path, ": FloServer lists MySQL 8.4 LTS only (8.4.<n>), not ", version});
        return c;
    }
    const auto pattern_of = [&version](const CatalogEntry& e) {
        return std::regex(replace_all(std::string(e.file_pattern), "{v}", regex_escape(version)));
    };
    const auto first_row = entry;
    for (auto row = entry; row != kCatalog.end(); row = std::find_if(row + 1, kCatalog.end(), named)) {
        if (std::regex_match(file, pattern_of(*row))) {
            entry = row;
            break;
        }
    }
    if (!std::regex_match(file, pattern_of(*entry))) {
        entry = first_row;
        const bool source = file.ends_with(".tar.gz") || file.ends_with(".tar.xz");
        // Only "<name>-<v>.tar.gz/.xz" is a source archive; any other tarball
        // (a build the catalog doesn't know) is never one.
        const bool source_name = file == join({name, "-", version, ".tar.gz"}) || file == join({name, "-", version, ".tar.xz"});
        const bool other_build =
            !entry->other_builds.empty() &&
            std::regex_match(file, std::regex(replace_all(std::string(entry->other_builds), "{v}",
                                                          regex_escape(version))));
        if (source || other_build) {
            c.note = true;
            c.parts.source = source_name && !other_build;
            // A tarball the catalog names as another build (Valkey's noble
            // and arm64 ones) is said as such; one that is neither that nor
            // "<name>-<v>.tar.gz" is a mistyped name or version folder.
            const bool says_source = source_name || (other_build && file.find("-source.") != std::string::npos);
            c.message = join({path, says_source   ? ": source archive, not listed"
                                    : other_build ? ": another build of this release, not listed"
                                                  : join({": not listed: the file name doesn't match a ", name, " ",
                                                          version, " download; check the name and the version folder"})});
        } else {
            c.message = join({path, ": the file name doesn't match a ", name, " ", version,
                              " download; check the name and the version folder"});
        }
        return c;
    }
    if (entry->name == kPhpRedisRuntime) {
        const auto series = php_redis_series_of_file(version, file);
        if (!series) {
            c.message = join({path, ": PHP's Windows builds of that series use another Visual Studio (",
                              "vs17 for 8.4 and later, vs16 for 8.0 to 8.3)"});
            return c;
        }
        c.parts.variant = php_redis_variant(*series);
    } else {
        c.parts.variant = std::string(entry->variant);
    }
    c.parts.platform = std::string(entry->platform);
    c.entry = &*entry;
    return c;
}

}  // namespace

std::optional<OurBuild> our_build(const CdnPath& p) {
    if (!p.listable || !ours_on(p.runtime, p.platform)) {
        return std::nullopt;
    }
    // <name>-<v>-<build>-<platform>.tar.gz (the catalog row has matched it).
    const std::string head = p.runtime + "-" + p.version + "-";
    const std::string tail = "-" + p.platform + ".tar.gz";
    if (!p.file.starts_with(head) || !p.file.ends_with(tail) || p.file.size() <= head.size() + tail.size()) {
        return std::nullopt;
    }
    const std::string build = p.file.substr(head.size(), p.file.size() - head.size() - tail.size());
    OurBuild b;
    const auto [end, ec] = std::from_chars(build.data(), build.data() + build.size(), b.build);
    if (ec != std::errc() || end != build.data() + build.size() || b.build < 1 || b.build > kMaxBuild ||
        std::to_string(b.build) != build) {
        return std::nullopt;
    }
    b.tag = head + build;
    b.asset = p.runtime + "-" + p.version + tail;
    b.url = join({"https://github.com/", kRuntimesRepo, "/releases/download/", b.tag, "/", b.asset});
    return b;
}

std::string app_file_name(std::string_view version, std::string_view platform) {
    if (platform == "linux-x64") {
        return join({"FloServer-", version, "-linux-x64.tar.gz"});
    }
    return join({"FloServer-", version, "-x64.msi"});
}

CdnPath describe_cdn_path(std::string_view path) {
    Classified c = classify(std::string(path));
    c.parts.listable = c.entry != nullptr || c.app;
    c.parts.problem = std::move(c.message);
    return std::move(c.parts);
}

std::string format_utc_time(std::chrono::sys_seconds t) {
    using namespace std::chrono;
    const sys_days day = floor<days>(t);
    const year_month_day ymd{day};
    const hh_mm_ss<seconds> time{t - day};
    std::array<char, 32> buf{};
    const int n = std::snprintf(buf.data(), buf.size(), "%04d-%02u-%02uT%02d:%02d:%02dZ", static_cast<int>(ymd.year()),
                  static_cast<unsigned>(ymd.month()), static_cast<unsigned>(ymd.day()),
                  static_cast<int>(time.hours().count()), static_cast<int>(time.minutes().count()),
                  static_cast<int>(time.seconds().count()));
    return n > 0 ? std::string(buf.data()) : std::string();
}

BuildResult build_manifest(std::string_view report_json, const BuildOptions& options) {
    BuildResult result;
    const auto fail = [&](std::string message) {
        result.errors.push_back(std::move(message));
    };

    if (options.sequence < 1) {
        fail("--sequence must be 1 or more, and higher than the last published list");
    }
    if (options.days < 1 || options.days > kMaxExpiryDays) {
        fail("--days must be from 1 to " + std::to_string(kMaxExpiryDays));
    }
    const json report = json::parse(report_json, nullptr, /*allow_exceptions=*/false);
    if (!report.is_object() || !report.contains("files") || !report["files"].is_array()) {
        fail("the report isn't a FloServer CDN check report");
        return result;
    }
    if (report.contains("only") && !(report["only"].is_string() && report["only"].get<std::string>().empty())) {
        fail("the report checked only some files (-Only); a published list must come from a full check");
        return result;
    }
    std::string cdn;
    if (report.contains("cdn") && report["cdn"].is_string()) {
        cdn = report["cdn"].get<std::string>();
    }
    while (cdn.ends_with('/')) {
        cdn.pop_back();
    }
    if (!is_cdn_base(cdn)) {
        fail("the report's \"cdn\" isn't a plain https address such as https://cdn.floserver.org");
        return result;
    }

    std::set<std::string> seen_paths;
    std::set<std::string> seen_runtimes;
    std::set<std::string> used_accepts;
    nlohmann::ordered_json runtimes = nlohmann::ordered_json::array();
    nlohmann::ordered_json app;        // null until the report has FloServer's installer
    nlohmann::ordered_json linux_app;  // ...its Linux package (the one entry of "apps")
    if (!options.app_notes_url.empty() && !is_plain_https_url(options.app_notes_url)) {
        fail("--app-notes must be a plain https address");
    }
    if (!options.linux_app_notes_url.empty() && !is_plain_https_url(options.linux_app_notes_url)) {
        fail("--linux-app-notes must be a plain https address");
    }

    for (const json& f : report["files"]) {
        if (!f.is_object() || !f.contains("path") || !f["path"].is_string()) {
            fail("the report has an entry without a path");
            continue;
        }
        const std::string path = f["path"].get<std::string>();
        if (!seen_paths.insert(path).second) {
            fail(path + ": listed twice in the report");
            continue;
        }

        const Classified kind = classify(path);
        if (kind.app) {
            const std::string state =
                f.contains("result") && f["result"].is_string() ? f["result"].get<std::string>() : "";
            if (state == "unchecked" && options.accepted.contains(path)) {
                used_accepts.insert(path);
            } else if (state != "ok") {
                fail(join({path, ": FloServer's own files are checked by hand: compare its SHA-256 with the CI "
                                 "artifact's, then pass --accept ", path}));
                continue;
            }
            const std::string sha =
                f.contains("sha256") && f["sha256"].is_string() ? f["sha256"].get<std::string>() : "";
            if (!f.contains("size") || !f["size"].is_number_unsigned() || f["size"].get<std::uint64_t>() == 0) {
                fail(path + ": the report has no size");
                continue;
            }
            if (sha.size() != 64 || !from_hex(sha)) {
                fail(path + ": the report has no valid sha256");
                continue;
            }
            const bool is_linux = kind.parts.platform == "linux-x64";
            nlohmann::ordered_json& entry = is_linux ? linux_app : app;
            if (!entry.is_null()) {
                fail(path + (is_linux ? ": a second FloServer Linux package; the list names only the newest"
                                   : ": a second FloServer installer; the list names only the newest"));
                continue;
            }
            std::string lower_sha = sha;
            std::transform(lower_sha.begin(), lower_sha.end(), lower_sha.begin(),
                           [](char c) { return (c >= 'A' && c <= 'F') ? static_cast<char>(c + 32) : c; });
            entry = nlohmann::ordered_json::object();
            entry["version"] = kind.parts.version;
            entry["platform"] = is_linux ? kAppPlatformLinux : kAppPlatform;
            entry["urls"] = nlohmann::ordered_json::array({join({cdn, "/", path})});
            entry["size"] = f["size"].get<std::uint64_t>();
            entry["sha256"] = lower_sha;
            const std::string& notes = is_linux ? options.linux_app_notes_url : options.app_notes_url;
            if (!notes.empty()) {
                entry["notes_url"] = notes;
            }
            (is_linux ? result.linux_app_version : result.app_version) = kind.parts.version;
            continue;
        }
        if (!kind.entry) {
            if (kind.note) {
                result.notes.push_back(kind.message);
            } else {
                fail(kind.message);
            }
            continue;
        }
        const CatalogEntry* const entry = kind.entry;
        const std::string& name = kind.parts.runtime;
        const std::string& version = kind.parts.version;
        const std::string& file = kind.parts.file;

        const std::string state =
            f.contains("result") && f["result"].is_string() ? f["result"].get<std::string>() : "";
        if (state == "unchecked") {
            if (options.accepted.contains(path)) {
                used_accepts.insert(path);
            } else {
                fail(join({path, ": not checked against the official file; compare it by hand, "
                                 "then pass --accept ", path}));
                continue;
            }
        } else if (state != "ok") {
            fail(path + ": the check report says it does NOT match the official file");
            continue;
        }

        if (!f.contains("size") || !f["size"].is_number_unsigned() ||
            f["size"].get<std::uint64_t>() == 0) {
            fail(path + ": the report has no size");
            continue;
        }
        const std::string sha =
            f.contains("sha256") && f["sha256"].is_string() ? f["sha256"].get<std::string>() : "";
        if (sha.size() != 64 || !from_hex(sha)) {
            fail(path + ": the report has no valid sha256");
            continue;
        }
        const std::string& variant = kind.parts.variant;
        if (!seen_runtimes.insert(join({name, "/", version, "/", entry->platform, "/", variant})).second) {
            fail(path + ": a second file for the same runtime and version");
            continue;
        }

        nlohmann::ordered_json urls = nlohmann::ordered_json::array();
        urls.push_back(join({cdn, "/", path}));
        if (!entry->upstream.empty()) {
            urls.push_back(replace_all(replace_all(std::string(entry->upstream), "{v}", version),
                                       "{file}", file));
        }

        nlohmann::ordered_json r = nlohmann::ordered_json::object();
        r["name"] = name;
        r["version"] = version;
        r["platform"] = entry->platform;
        if (!variant.empty()) {
            r["variant"] = variant;
        }
        r["archive"] = archive_of(file);
        r["size"] = f["size"].get<std::uint64_t>();
        std::string lower_sha = sha;
        std::transform(lower_sha.begin(), lower_sha.end(), lower_sha.begin(),
                       [](char c) { return (c >= 'A' && c <= 'F') ? static_cast<char>(c + 32) : c; });
        r["sha256"] = lower_sha;
        r["license"] = entry->license;
        r["urls"] = urls;
        runtimes.push_back(std::move(r));
    }

    for (const std::string& a : options.accepted) {
        if (!used_accepts.contains(a)) {
            fail("--accept " + a + ": no unchecked file with that path in the report");
        }
    }
    if (runtimes.empty()) {
        fail("the report has no runtimes to list");
    }
    if (!options.app_notes_url.empty() && app.is_null()) {
        fail("--app-notes: the report has no FloServer installer (app/<version>/FloServer-<version>-x64.msi)");
    }
    if (!options.linux_app_notes_url.empty() && linux_app.is_null()) {
        fail("--linux-app-notes: the report has no FloServer Linux package "
             "(app/<version>/FloServer-<version>-linux-x64.tar.gz)");
    }

    // Templates: read by the app's own rules, and every runtime they need listed.
    const json templates = json::parse(options.templates_json, nullptr, false);
    if (!templates.is_array()) {
        fail("the templates aren't a JSON array");
    } else {
        std::vector<std::string> warnings;
        const auto parsed = parse_templates(templates, warnings);
        for (const std::string& w : warnings) {
            fail(w);
        }
        // Templates are made on Windows only so far: a Linux entry doesn't count.
        const auto listed = [&runtimes](const std::string& name) {
            return std::any_of(runtimes.begin(), runtimes.end(), [&](const nlohmann::ordered_json& r) {
                const std::string platform = r.value("platform", std::string());
                return r.value("name", std::string()) == name && (platform == "windows-x64" || platform == "any");
            });
        };
        for (const ProjectTemplate& t : parsed) {
            // The same list a project job installs from.
            for (const TemplateNeed& n : template_runtime_needs(t, t.parsed)) {
                if (!listed(n.name)) {
                    fail("template " + t.id + " needs " + n.name + ", which the list doesn't have");
                }
            }
        }
        result.template_count = parsed.size();
    }
    if (!result.errors.empty()) {
        return result;
    }

    nlohmann::ordered_json doc = nlohmann::ordered_json::object();
    doc["schema"] = kManifestSchema;
    doc["sequence"] = options.sequence;
    doc["expires"] = format_utc_time(options.now + std::chrono::days{options.days});
    doc["runtimes"] = runtimes;
    doc["templates"] = nlohmann::ordered_json::parse(options.templates_json);
    if (!app.is_null()) {
        doc["app"] = app;
    }
    if (!linux_app.is_null()) {
        doc["apps"] = nlohmann::ordered_json::array({linux_app});
    }
    std::string bytes = doc.dump(2) + "\n";

    if (auto problem = self_check(bytes, options.now, runtimes.size(), result.template_count, !app.is_null(),
                                   linux_app.is_null() ? 0 : 1)) {
        fail(*problem);
        return result;
    }
    result.runtime_count = runtimes.size();
    result.manifest_json = std::move(bytes);
    return result;
}

}  // namespace floserver::manifest_tool
