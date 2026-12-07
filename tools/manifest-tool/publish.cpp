#include "publish.h"

#include "floserver/core/garnet.h"

#include "build.h"
#include "templates_json.h"
#include "updates.h"
#include "floserver/core/encoding.h"
#include "floserver/core/sha256.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <cstdio>
#include <fstream>
#include <random>
#include <set>

namespace floserver::manifest_tool {

namespace {

using namespace floserver::core;
using nlohmann::json;

constexpr std::size_t kMaxListBytes = std::size_t{8} * 1024 * 1024;
constexpr std::size_t kMaxSigBytes = 4096;
constexpr std::size_t kMaxSumsBytes = std::size_t{4} * 1024 * 1024;
constexpr std::uint64_t kMaxFileBytes = std::uint64_t{2} * 1024 * 1024 * 1024;

std::string describe_failure(const HttpReply& r) {
    if (r.status == 0) {
        return r.error.empty() ? std::string("no answer") : r.error;
    }
    return "HTTP " + std::to_string(r.status);
}

// A small text file, whole. Nothing when it isn't a 200 or is too big.
std::optional<std::string> get_text(HttpTransport& http, const std::string& url, std::size_t max,
                                    const std::atomic<bool>* cancel, std::string& error,
                                    HttpReply* reply_out = nullptr) {
    std::string body;
    bool too_big = false;
    HttpLimits limits;
    limits.max_time = std::chrono::seconds{60};
    limits.cancel = cancel;
    const HttpReply reply = http.get(url, limits, [&](std::span<const std::uint8_t> chunk) {
        if (body.size() + chunk.size() > max) {
            too_big = true;
            return false;
        }
        body.append(reinterpret_cast<const char*>(chunk.data()), chunk.size());
        return true;
    });
    if (reply_out != nullptr) {
        *reply_out = reply;
    }
    if (too_big) {
        error = url + " is larger than expected";
        return std::nullopt;
    }
    if (reply.status != 200 || reply.stopped) {
        error = url + ": " + describe_failure(reply);
        return std::nullopt;
    }
    return body;
}

struct Download {
    HttpReply reply;
    std::uint64_t size = 0;
    std::string sha256;
    bool too_big = false;
    bool write_failed = false;  // the copy to `save` couldn't be written
};

// Also written to `save` when given (MadeFrom compares the zips' insides).
Download download_and_hash(CheckContext& ctx, const std::string& url, std::ofstream* save = nullptr) {
    Download d;
    Sha256 hash;
    HttpLimits limits;
    limits.max_time = std::chrono::minutes{30};
    limits.cancel = ctx.cancel;
    d.reply = ctx.http.get(url, limits, [&](std::span<const std::uint8_t> chunk) {
        if (d.size + chunk.size() > kMaxFileBytes) {
            d.too_big = true;
            return false;
        }
        hash.update(chunk);
        if (save != nullptr) {
            save->write(reinterpret_cast<const char*>(chunk.data()),  // NOLINT(cppcoreguidelines-pro-type-reinterpret-cast)
                        static_cast<std::streamsize>(chunk.size()));
            if (!*save) {
                d.write_failed = true;
                return false;
            }
        }
        d.size += chunk.size();
        if (ctx.progress) {
            ctx.progress(d.size);
        }
        return true;
    });
    if (d.reply.status == 200 && !d.reply.stopped) {
        const Sha256Digest digest = hash.finish();
        d.sha256 = to_hex(digest);
    }
    return d;
}

bool cancelled(const std::atomic<bool>* cancel) { return cancel != nullptr && cancel->load(); }

std::string host_of(std::string_view url) {
    constexpr std::string_view kScheme = "https://";
    if (url.starts_with(kScheme)) {
        url.remove_prefix(kScheme.size());
    }
    return std::string(url.substr(0, url.find('/')));
}

// A folder of its own for the two zips MadeFrom compares, gone afterwards.
class ScratchFolder {
public:
    explicit ScratchFolder(const std::filesystem::path& under) {
        std::error_code ec;
        const std::filesystem::path base = under.empty() ? std::filesystem::temp_directory_path(ec) : under;
        if (ec) {
            return;
        }
        // A copy an earlier run couldn't remove (a virus scanner still had it open).
        for (std::filesystem::directory_iterator it(base, ec), end; !ec && it != end; it.increment(ec)) {
            if (it->path().filename().string().starts_with("floserver-publisher-")) {
                std::error_code ignored;
                std::filesystem::remove_all(it->path(), ignored);
            }
        }
        ec.clear();
        std::random_device rd;
        const std::filesystem::path p =
            base / ("floserver-publisher-" + std::to_string(rd()) + std::to_string(rd()));
        if (std::filesystem::create_directories(p, ec) && !ec) {
            path_ = p;
        }
    }
    ScratchFolder(const ScratchFolder&) = delete;
    ScratchFolder& operator=(const ScratchFolder&) = delete;
    ScratchFolder(ScratchFolder&&) = delete;
    ScratchFolder& operator=(ScratchFolder&&) = delete;
    ~ScratchFolder() {
        if (!path_.empty()) {
            std::error_code ec;
            std::filesystem::remove_all(path_, ec);
        }
    }
    [[nodiscard]] const std::filesystem::path& path() const { return path_; }

private:
    std::filesystem::path path_;
};

std::string slashes(std::string name) {
    std::replace(name.begin(), name.end(), '\\', '/');
    return name;
}

bool is_word_char(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_';
}

bool is_hex(char c) {
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}

std::string lower(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(),
                   [](char c) { return (c >= 'A' && c <= 'Z') ? static_cast<char>(c + 32) : c; });
    return s;
}

// A 64-hex-digit word on the line.
// Every 64-hex word on the line, in lower case.
std::vector<std::string> hashes_on_line(std::string_view line) {
    std::vector<std::string> found;
    std::size_t i = 0;
    while (i < line.size()) {
        if (!is_word_char(line[i])) {
            ++i;
            continue;
        }
        std::size_t j = i;
        while (j < line.size() && is_word_char(line[j])) {
            ++j;
        }
        const std::string_view word = line.substr(i, j - i);
        if (word.size() == 64 && std::all_of(word.begin(), word.end(), is_hex)) {
            found.push_back(lower(std::string(word)));
        }
        i = j;
    }
    return found;
}

std::optional<std::string> hash_on_line(std::string_view line) {
    auto found = hashes_on_line(line);
    return found.empty() ? std::nullopt : std::optional<std::string>(std::move(found.front()));
}

// A line of PowerShell's Get-FileHash print: "Hash      : CBA8...".
bool is_hash_label(std::string_view line) {
    const std::size_t at = line.find_first_not_of(" \t");
    if (at == std::string_view::npos || !line.substr(at).starts_with("Hash")) {
        return false;
    }
    const std::size_t colon = line.find_first_not_of(" \t", at + 4);
    return colon != std::string_view::npos && line[colon] == ':';
}

bool names_file(std::string_view line, std::string_view name) {
    const auto edge = [](char c) { return !is_word_char(c) && c != '.' && c != '-'; };
    for (std::size_t at = line.find(name); at != std::string_view::npos; at = line.find(name, at + 1)) {
        const bool start_ok = at == 0 || edge(line[at - 1]);
        const std::size_t after = at + name.size();
        const bool end_ok = after == line.size() || edge(line[after]);
        if (start_ok && end_ok) {
            return true;
        }
    }
    return false;
}

}  // namespace

LiveResult fetch_live_list(HttpTransport& http, std::string_view cdn,
                           const std::vector<TrustedKey>& keys, std::chrono::sys_seconds now,
                           const std::atomic<bool>* cancel) {
    LiveResult result;
    const std::string base(cdn);
    std::string error;
    const auto list = get_text(http, base + "/manifest.json", kMaxListBytes, cancel, error);
    if (!list) {
        result.error = "Can't read the live list: " + error;
        return result;
    }
    const auto sig = get_text(http, base + "/manifest.json.sig", kMaxSigBytes, cancel, error);
    if (!sig) {
        result.error = "Can't read the live list's signature: " + error;
        return result;
    }

    // An expired list is still read, its signature checked, so it can be
    // replaced: open it as of a second before it expired.
    ManifestCheck check;
    check.trusted_keys = keys;
    check.now = now;
    bool expired = false;
    const json doc = json::parse(*list, nullptr, false);
    if (doc.is_object() && doc.contains("expires") && doc["expires"].is_string()) {
        if (const auto expires = parse_utc_time(doc["expires"].get<std::string>());
            expires && now >= *expires) {
            check.now = *expires - std::chrono::seconds{1};
            expired = true;
        }
    }
    const auto opened = open_manifest(*list, *sig, check);
    if (!opened.manifest) {
        result.error = "The live list doesn't open: " + opened.message;
        return result;
    }
    LiveList live;
    live.sequence = opened.manifest->sequence;
    live.expires = opened.manifest->expires;
    live.expired = expired;
    live.key_id = opened.key_id;
    live.runtimes = opened.manifest->runtimes;
    live.template_count = opened.manifest->templates.size();
    live.templates_json = doc.is_object() && doc.contains("templates") ? doc["templates"].dump() : "[]";
    live.app = opened.manifest->app;
    live.apps = opened.manifest->apps;
    if (doc.is_object() && doc.contains("apps") && doc["apps"].is_array()) {
        for (const auto& entry : doc["apps"]) {
            if (entry.is_object() && entry.contains("urls") && entry["urls"].is_array()) {
                for (const auto& u : entry["urls"]) {
                    if (u.is_string()) {
                        live.app_urls.push_back(u.get<std::string>());
                    }
                }
            }
        }
    }
    result.list = std::move(live);
    return result;
}

std::string file_title(std::string_view runtime, std::string_view version, std::string_view variant,
                       std::string_view platform) {
    std::string t = runtime_title(runtime, version, variant);
    if (platform.starts_with("linux-")) {
        t += " (Linux)";
    } else if (platform.starts_with("macos-")) {
        t += " (macOS)";
    }
    return t;
}

std::string runtime_title(std::string_view runtime, std::string_view version, std::string_view variant) {
    static constexpr std::array<std::pair<std::string_view, std::string_view>, 20> kNames = {{
        {"php", "PHP"},
        {"mariadb", "MariaDB"},
        {"node", "Node.js"},
        {"composer", "Composer"},
        {"nginx", "nginx"},
        {"apache", "Apache"},
        {"wordpress", "WordPress"},
        {"python", "Python"},
        {"phpmyadmin", "phpMyAdmin"},
        {"adminer", "Adminer"},
        {"mailpit", "Mailpit"},
        {"mysql", "MySQL"},
        {"postgresql", "PostgreSQL"},
        {"garnet", "Garnet"},
        {"valkey", "Valkey"},
        {"dotnet", ".NET runtime"},
        {"php-redis", "phpredis"},
        {"bun", "Bun"},
        {"deno", "Deno"},
        {kAppFolder, "FloServer"},
    }};
    std::string name(runtime);
    for (const auto& [id, title] : kNames) {
        if (id == runtime) {
            name = title;
        }
    }
    name += " " + std::string(version);
    if (runtime == core::kPhpRedisRuntime) {
        // phpredis says its PHP series: one file per series (D30).
        if (const auto series = core::php_redis_series_of_variant(variant)) {
            name += " for PHP " + *series;
        }
        return name;
    }
    // PHP's "nts" is the usual build and isn't said; Bun's "baseline" build
    // (a CPU without AVX2) is its own file in the list, so it has its own title.
    if (!variant.empty() && variant != "nts") {
        name += " " + std::string(variant);
    }
    return name;
}

std::vector<PublishFile> files_from_live(const LiveList& live, std::string_view cdn,
                                         std::vector<std::string>& notes) {
    std::vector<PublishFile> files;
    const std::string prefix = std::string(cdn) + "/";
    for (const RuntimeFile& r : live.runtimes) {
        const std::string_view url = r.urls.empty() ? std::string_view() : std::string_view(r.urls.front());
        if (!url.starts_with(prefix)) {
            notes.push_back(file_title(r.name, r.version, r.variant, r.platform) + " isn't on " + std::string(cdn) +
                            " and is left out");
            continue;
        }
        PublishFile f;
        f.path = std::string(url.substr(prefix.size()));
        f.title = file_title(r.name, r.version, r.variant, r.platform);
        f.published = true;
        f.size = r.size;
        f.sha256 = to_hex(r.sha256);
        files.push_back(std::move(f));
    }
    std::vector<core::AppRelease> apps = live.apps;
    if (live.app) {
        apps.insert(apps.begin(), *live.app);
    }
    for (const core::AppRelease& app : apps) {
        const std::string_view url = app.urls.empty() ? std::string_view() : std::string_view(app.urls.front());
        const std::string title =
            file_title(kAppFolder, app.version, "", app.platform == core::kAppPlatformLinux ? "linux-x64" : "");
        if (!url.starts_with(prefix)) {
            notes.push_back(title + " isn't on " + std::string(cdn) + " and is left out");
        } else {
            PublishFile f;
            f.path = std::string(url.substr(prefix.size()));
            f.title = title;
            f.published = true;
            f.size = app.size;
            f.sha256 = to_hex(app.sha256);
            f.notes_url = app.notes_url;
            files.push_back(std::move(f));
        }
    }
    return files;
}

AddResult new_file(std::string_view text, std::string_view cdn,
                   const std::vector<PublishFile>& existing) {
    AddResult result;
    while (!text.empty() && (text.front() == ' ' || text.front() == '\t')) {
        text.remove_prefix(1);
    }
    while (!text.empty() && (text.back() == ' ' || text.back() == '\t' || text.back() == '\r' ||
                             text.back() == '\n')) {
        text.remove_suffix(1);
    }
    const std::string prefix = std::string(cdn) + "/";
    if (text.starts_with(prefix)) {
        text.remove_prefix(prefix.size());
    }
    while (text.starts_with('/')) {
        text.remove_prefix(1);
    }
    // FloServer's installer: "app/1.2.0/FloServer-1.2.0-x64.msi https://floserver.org/news/1.2.0"
    // (and its Linux package, app/1.2.0/FloServer-1.2.0-linux-x64.tar.gz).
    std::string notes;
    if (const std::size_t gap = text.find_first_of(" \t"); gap != std::string_view::npos) {
        std::string_view after = text.substr(gap);
        text = text.substr(0, gap);
        while (!after.empty() && (after.front() == ' ' || after.front() == '\t')) {
            after.remove_prefix(1);
        }
        notes = std::string(after);
        if (!text.starts_with(std::string(kAppFolder) + "/")) {
            result.error = "Only FloServer's own files take an address after their path (the What's new page).";
            return result;
        }
        if (!is_plain_https_url(notes)) {
            result.error = "The What's new address after the path must be a plain https address.";
            return result;
        }
    }
    if (text.empty()) {
        result.error = "Type the file's path on the CDN, such as php/8.5.13/php-8.5.13-nts-Win32-vs17-x64.zip.";
        return result;
    }
    if (!std::all_of(text.begin(), text.end(), [](char c) {
            return is_word_char(c) || c == '.' || c == '-' || c == '/';
        })) {
        result.error = "A CDN path has only letters, digits, '.', '-', '_' and '/'. "
                       "A '+' in a file name must be '-' on the CDN.";
        return result;
    }
    const CdnPath p = describe_cdn_path(text);
    if (!p.listable) {
        result.error = p.problem;
        return result;
    }
    const bool app = p.runtime == kAppFolder;
    for (const PublishFile& f : existing) {
        if (f.path == text) {
            result.error = "That file is already in the list.";
            return result;
        }
        if (app && f.path.starts_with(std::string(kAppFolder) + "/") &&
            describe_cdn_path(f.path).platform == p.platform) {
            result.error = f.title + " is already in the list (" + f.path + "). The list names one " +
                           (p.platform == "linux-x64" ? "Linux package" : "installer") +
                           ": remove it first to replace it.";
            return result;
        }
        if (f.title == file_title(p.runtime, p.version, p.variant, p.platform)) {
            result.error = f.title + " is already in the list (" + f.path + "). Remove it first to replace it.";
            return result;
        }
    }
    PublishFile f;
    f.path = std::string(text);
    f.title = file_title(p.runtime, p.version, p.variant, p.platform);
    f.notes_url = std::move(notes);
    result.file = std::move(f);
    return result;
}

OfficialSource official_source(std::string_view path) {
    OfficialSource s;
    const CdnPath p = describe_cdn_path(path);
    if (!p.listable) {
        return s;
    }
    const std::string& v = p.version;
    s.name = p.file;
    using Kind = OfficialSource::Kind;
    if (p.runtime == kAppFolder) {
        // FloServer's own installer and Linux package: compared with the CI artifact.
        s.kind = Kind::ByHand;
        return s;
    }
    if (const auto ours = our_build(p)) {
        // D36.3: our build's release has a .sha256 next to each file (its
        // asset name, without the build number the CDN name carries).
        s.kind = Kind::Sums;
        s.name = ours->asset;
        s.urls = {ours->url + ".sha256"};
    } else if (!p.platform.empty() && p.platform != "windows-x64" && p.platform != "any" &&
               !official_on(p.runtime, p.platform)) {
        return s;  // Unknown: neither our own build nor a project's download FloServer lists there
    } else if (p.runtime == "valkey") {
        // D39: each Valkey archive has its own .sha256 next to it ("<hash>  <file>").
        s.kind = Kind::Sums;
        s.urls = {"https://download.valkey.io/releases/" + p.file + ".sha256"};
    } else if (p.runtime == "php") {
        s.kind = Kind::Sums;
        s.urls = {"https://downloads.php.net/~windows/releases/sha256sum.txt",
                  "https://downloads.php.net/~windows/releases/archives/sha256sum.txt"};
    } else if (p.runtime == "mariadb") {
        s.kind = Kind::Sums;
        s.urls = {"https://archive.mariadb.org/mariadb-" + v +
                  (p.platform == "linux-x64" ? "/bintar-linux-systemd-x86_64" : "/winx64-packages") + "/sha256sums.txt"};
    } else if (p.runtime == "node") {
        s.kind = Kind::Sums;
        s.urls = {"https://nodejs.org/dist/v" + v + "/SHASUMS256.txt"};
    } else if (p.runtime == "composer") {
        s.kind = Kind::Sums;
        s.urls = {"https://getcomposer.org/download/" + v + "/composer.phar.sha256sum"};
    } else if (p.runtime == "nginx") {
        s.kind = Kind::Original;
        s.urls = {"https://nginx.org/download/" + p.file};
    } else if (p.runtime == "mysql") {
        // Oracle publishes MD5 sums and GPG signatures, no SHA-256: the
        // download itself is compared (D28, 8.4 LTS only). Downloads/ keeps
        // only the current release; an older one is under archives/.
        s.kind = Kind::Original;
        s.urls = {"https://cdn.mysql.com/Downloads/MySQL-8.4/" + p.file,
                  "https://cdn.mysql.com/archives/mysql-8.4/" + p.file};
    } else if (p.runtime == "wordpress") {
        s.kind = Kind::Original;
        s.urls = {"https://wordpress.org/" + p.file};
    } else if (p.runtime == "python") {
        // cpython-<v>-<date>-... on the CDN is cpython-<v>+<date>-... upstream.
        const std::string head = "cpython-" + v + "-";
        const std::string date = p.file.substr(head.size(), 8);
        s.kind = Kind::Sums;
        s.name = "cpython-" + v + "+" + p.file.substr(head.size());
        s.urls = {"https://github.com/astral-sh/python-build-standalone/releases/download/" + date +
                  "/SHA256SUMS"};
    } else if (p.runtime == "phpmyadmin") {
        // Each download has its own .sha256 next to it: "<hash>  <file>".
        s.kind = Kind::Sums;
        s.urls = {"https://files.phpmyadmin.net/phpMyAdmin/" + v + "/" + p.file + ".sha256"};
    } else if (p.runtime == "adminer") {
        // Adminer's releases publish no checksum: the GitHub download itself is compared (D35).
        s.kind = Kind::Original;
        s.urls = {"https://github.com/vrana/adminer/releases/download/v" + v + "/" + p.file};
    } else if (p.runtime == "mailpit") {
        // Mailpit's releases have no checksum file (md5sum off, no sha256 in
        // its release workflow), so the GitHub download itself is compared.
        s.kind = Kind::Original;
        s.urls = {"https://github.com/axllent/mailpit/releases/download/v" + v + "/" + p.file};
    } else if (p.runtime == "garnet") {
        // Garnet's releases publish no checksum file: the GitHub download is compared (D30).
        s.kind = Kind::Original;
        s.urls = {"https://github.com/microsoft/garnet/releases/download/v" + v + "/" + p.file};
    } else if (p.runtime == "dotnet") {
        // Microsoft's own download, compared byte for byte (releases.json's
        // hash is SHA-512, which this check doesn't compute).
        s.kind = Kind::Original;
        s.urls = {"https://builds.dotnet.microsoft.com/dotnet/Runtime/" + v + "/" + p.file};
    } else if (p.runtime == "php-redis") {
        // PECL's Windows builds publish no checksum list either.
        s.kind = Kind::Original;
        s.urls = {core::php_redis_upstream(v, p.file)};
    } else if (p.runtime == "bun") {
        // One SHASUMS256.txt per release lists every build, the baseline too.
        s.kind = Kind::Sums;
        s.urls = {"https://github.com/oven-sh/bun/releases/download/bun-v" + v + "/SHASUMS256.txt"};
    } else if (p.runtime == "deno") {
        // Each download has its own checksum file next to it.
        s.kind = Kind::Sums;
        // Windows': a Get-FileHash print; Linux and macOS: "<hash>  <file>".
        s.powershell_print = p.platform == "windows-x64";
        s.urls = {"https://github.com/denoland/deno/releases/download/v" + v + "/" + p.file + ".sha256sum"};
    } else if (p.runtime == "postgresql") {
        // D29: EDB's binaries zip without pgAdmin 4, StackBuilder and the docs
        // (tools/postgresql/make-postgresql-server-zip.ps1 makes it). EDB publishes no
        // checksums, so each file in ours is compared with the same path in
        // EDB's own zip.
        constexpr std::string_view kOurs = "-server.zip";
        s.kind = Kind::MadeFrom;
        s.name = p.file.substr(0, p.file.size() - kOurs.size()) + "-binaries.zip";
        s.urls = {"https://get.enterprisedb.com/postgresql/" + s.name};
        s.required = {"pgsql/bin/postgres.exe", "pgsql/bin/initdb.exe", "pgsql/bin/pg_ctl.exe",
                      "pgsql/bin/psql.exe",     "pgsql/bin/pg_dump.exe", "pgsql/bin/libpq.dll",
                      "pgsql/share/postgres.bki"};
        // The script's $keep: everything EDB ships in these is in ours.
        s.kept = {"pgsql/bin/", "pgsql/lib/", "pgsql/share/", "pgsql/include/"};
    } else if (p.runtime == "apache") {
        // Apache Lounge publishes no checksum list.
        s.kind = Kind::ByHand;
    }
    return s;
}

std::optional<std::string> find_official_hash(std::string_view sums, std::string_view name, bool powershell_print) {
    std::vector<std::string_view> lines;
    for (std::size_t start = 0; start <= sums.size();) {
        std::size_t end = sums.find('\n', start);
        if (end == std::string_view::npos) {
            end = sums.size();
        }
        std::string_view line = sums.substr(start, end - start);
        if (line.ends_with('\r')) {
            line.remove_suffix(1);
        }
        lines.push_back(line);
        start = end + 1;
    }
    // A Deno list with a "Hash :" line is that print and nothing else: its
    // lines aren't "<hash>  <file>" pairs.
    const bool print = powershell_print && std::any_of(lines.begin(), lines.end(), is_hash_label);
    if (!name.empty() && !print) {
        for (const std::string_view line : lines) {
            if (names_file(line, name)) {
                if (auto h = hash_on_line(line)) {
                    return h;
                }
            }
        }
    }
    // PowerShell's Get-FileHash print, as Deno's .sha256sum files are
    // ("Hash : CBA8...", "Path : ...\deno-x86_64-pc-windows-msvc.zip"): a
    // "Hash" line, the file named, and one hash in the whole text.
    if (print && !name.empty()) {
        std::vector<std::string> distinct;
        bool named = false;
        for (const std::string_view line : lines) {
            named = named || names_file(line, name);
            for (std::string& h : hashes_on_line(line)) {
                if (std::find(distinct.begin(), distinct.end(), h) == distinct.end()) {
                    distinct.push_back(std::move(h));
                }
            }
        }
        if (named && distinct.size() == 1) {
            return distinct.front();
        }
    }
    // composer.phar.sha256sum and similar hold just the hash, on one line.
    std::vector<std::string_view> filled;
    for (const std::string_view line : lines) {
        if (line.find_first_not_of(" \t") != std::string_view::npos) {
            filled.push_back(line);
        }
    }
    if (filled.size() == 1) {
        std::string_view l = filled.front();
        while (l.starts_with(' ') || l.starts_with('\t')) {
            l.remove_prefix(1);
        }
        while (l.ends_with(' ') || l.ends_with('\t')) {
            l.remove_suffix(1);
        }
        if (l.size() == 64 && std::all_of(l.begin(), l.end(), is_hex)) {
            return lower(std::string(l));
        }
    }
    return std::nullopt;
}

std::string made_from_problem(const std::vector<std::pair<std::string, ZipFileHash>>& ours,
                              const std::vector<std::pair<std::string, ZipFileHash>>& original,
                              const std::vector<std::string>& required, const std::vector<std::string>& kept) {
    std::map<std::string, ZipFileHash> theirs;
    for (const auto& [name, hash] : original) {
        if (!hash.folder) {
            theirs.emplace(slashes(name), hash);
        }
    }
    std::set<std::string> files;
    std::vector<std::string> folders;
    for (const auto& [raw, hash] : ours) {
        std::string name = slashes(raw);
        if (hash.folder) {
            folders.push_back(std::move(name));
            continue;
        }
        if (!files.insert(name).second) {
            return "Our zip has " + name + " twice";
        }
        const auto it = theirs.find(name);
        if (it == theirs.end()) {
            return name + " isn't in the original zip";
        }
        if (!(it->second == hash)) {
            return name + " is DIFFERENT from the original's. Don't publish it";
        }
    }
    if (files.empty()) {
        return "Our zip has no files";
    }
    // A folder entry is made wherever it points: only one around our files.
    for (const std::string& folder : folders) {
        const auto inside = files.lower_bound(folder);
        if (!folder.ends_with('/') || inside == files.end() || !inside->starts_with(folder)) {
            return "Our zip has a folder entry with none of the original's files in it: " + folder;
        }
    }
    for (const auto& [name, hash] : theirs) {
        const bool in_kept = std::ranges::any_of(kept, [&name](const std::string& k) { return name.starts_with(k); });
        if (in_kept && !files.contains(name)) {
            return "Our zip is missing " + name + ", which the original has";
        }
    }
    for (const std::string& need : required) {
        if (!files.contains(need)) {
            return "Our zip is missing " + need;
        }
    }
    return {};
}

std::optional<std::string> official_checksum(CheckContext& ctx, const std::string& cdn_path, std::string& why_not) {
    const OfficialSource source = official_source(cdn_path);
    why_not.clear();
    if (source.kind != OfficialSource::Kind::Sums) {
        return std::nullopt;
    }
    std::string fetch_error;
    bool listed_nowhere = true;
    for (const std::string& sums_url : source.urls) {
        auto cached = ctx.sums_cache.find(sums_url);
        if (cached == ctx.sums_cache.end()) {
            std::string error;
            auto text = get_text(ctx.http, sums_url, kMaxSumsBytes, ctx.cancel, error);
            if (cancelled(ctx.cancel)) {
                why_not = "Stopped";
                return std::nullopt;
            }
            if (!text) {
                // Not cached: the next run asks again.
                fetch_error = error;
                listed_nowhere = false;
                continue;
            }
            cached = ctx.sums_cache.emplace(sums_url, std::move(text)).first;
        }
        if (const std::optional<std::string>& sums = cached->second; sums.has_value()) {
            if (auto official = find_official_hash(sums.value(), source.name, source.powershell_print)) {
                ctx.sums_from = sums_url;
                return official;
            }
        }
    }
    why_not = listed_nowhere ? "Its official checksum list (" + host_of(source.urls.front()) + ") doesn't name " +
                                   source.name + ". Check the file name and version"
                             : "Can't read the official checksum list: " + fetch_error;
    return std::nullopt;
}

void check_file(CheckContext& ctx, PublishFile& file) {
    file.state = CheckState::NotRun;
    file.detail.clear();
    const std::string url = ctx.cdn + "/" + file.path;

    if (file.published) {
        // Still served, at the size in the signed list (the app checks every
        // byte against the signed SHA-256 when it downloads it).
        HttpLimits limits;
        limits.max_time = std::chrono::seconds{60};
        limits.cancel = ctx.cancel;
        const HttpReply r = ctx.http.get(url, limits, [](std::span<const std::uint8_t>) { return false; });
        if (cancelled(ctx.cancel)) {
            file.detail = "Stopped";
            return;
        }
        if (r.status != 200) {
            file.state = CheckState::Failed;
            file.detail = "The CDN doesn't serve it any more (" + describe_failure(r) + ")";
        } else if (!r.content_length) {
            file.state = CheckState::Failed;
            file.detail = "The CDN didn't say the file's size";
        } else if (*r.content_length != file.size) {
            file.state = CheckState::Failed;
            file.detail = "The CDN serves a different size (" + std::to_string(*r.content_length) +
                          " bytes, the list says " + std::to_string(file.size) + ")";
        } else {
            file.state = CheckState::Ok;
            file.detail = "Still served";
        }
        return;
    }

    const OfficialSource source = official_source(file.path);
    // MadeFrom keeps a copy of ours to look inside it.
    std::optional<ScratchFolder> scratch;
    std::ofstream ours_out;
    std::filesystem::path ours_zip;
    if (source.kind == OfficialSource::Kind::MadeFrom) {
        scratch.emplace(ctx.scratch);
        if (!scratch->path().empty()) {
            ours_zip = scratch->path() / "ours.zip";
            ours_out.open(ours_zip, std::ios::binary);
        }
        if (!ours_out.is_open()) {
            file.state = CheckState::Failed;
            file.detail = "Can't make a temporary copy to compare the zips";
            return;
        }
    }
    Download got = download_and_hash(ctx, url, ours_out.is_open() ? &ours_out : nullptr);
    if (ours_out.is_open()) {
        ours_out.close();
        got.write_failed = got.write_failed || ours_out.fail();  // the last bytes, at close
    }
    if (cancelled(ctx.cancel)) {
        file.detail = "Stopped";
        return;
    }
    if (got.write_failed) {
        file.state = CheckState::Failed;
        file.detail = "Can't write a temporary copy to compare the zips (is the disk full?)";
        return;
    }
    if (got.too_big) {
        file.state = CheckState::Failed;
        file.detail = "Larger than 2 GB";
        return;
    }
    if (got.reply.status != 200 || got.reply.stopped || got.size == 0) {
        file.state = CheckState::Failed;
        file.detail = got.reply.status == 200
                          ? std::string("The CDN serves an empty file")
                          : "The CDN doesn't serve it (" + describe_failure(got.reply) +
                                "). Upload it to exactly this path.";
        return;
    }
    file.size = got.size;
    file.sha256 = got.sha256;

    std::optional<std::string> official;
    std::string from;
    std::string why_not;
    if (source.kind == OfficialSource::Kind::Sums) {
        official = official_checksum(ctx, file.path, why_not);
        if (cancelled(ctx.cancel)) {
            file.detail = "Stopped";
            return;
        }
        if (official) {
            from = host_of(ctx.sums_from);
        }
    } else if (source.kind == OfficialSource::Kind::Original) {
        // Each address in turn (MySQL's archive after its current downloads).
        for (const std::string& original : source.urls) {
            const Download orig = download_and_hash(ctx, original);
            if (cancelled(ctx.cancel)) {
                file.detail = "Stopped";
                return;
            }
            if (orig.reply.status == 200 && !orig.reply.stopped && !orig.too_big) {
                official = orig.sha256;
                from = "the original from " + host_of(original);
                break;
            }
            if (why_not.empty()) {
                why_not = "Can't download the original to compare with (" + describe_failure(orig.reply) + ")";
            }
        }
        if (official) {
            why_not.clear();
        }
    } else if (source.kind == OfficialSource::Kind::MadeFrom) {
        const std::string& original = source.urls.front();
        const std::filesystem::path orig_zip = scratch->path() / "original.zip";
        if (ctx.phase) {
            ctx.phase(CheckPhase::Original);
        }
        std::ofstream orig_out(orig_zip, std::ios::binary);
        const bool opened = orig_out.is_open();
        Download orig = opened ? download_and_hash(ctx, original, &orig_out) : Download{};
        orig_out.close();
        orig.write_failed = orig.write_failed || (opened && orig_out.fail());
        if (cancelled(ctx.cancel)) {
            file.detail = "Stopped";
            return;
        }
        if (!opened || orig.write_failed) {
            why_not = "Can't write a temporary copy of the original (is the disk full?)";
        } else if (orig.too_big) {
            why_not = "The original from " + host_of(original) + " is larger than 2 GB";
        } else if (orig.reply.status != 200 || orig.reply.stopped) {
            why_not = "Can't download the original to compare with (" + describe_failure(orig.reply) + ")";
        } else {
            if (ctx.phase) {
                ctx.phase(CheckPhase::Compare);
            }
            std::string error;
            const std::function<bool()> stop = [&ctx] { return cancelled(ctx.cancel); };
            const auto mine = zip_file_hashes(ours_zip, error, stop);
            // Only the original's files ours has (by name and size) are unpacked and hashed.
            std::map<std::string, std::uint64_t> wanted;
            for (const auto& [name, hash] : mine.value_or(std::vector<std::pair<std::string, ZipFileHash>>{})) {
                if (!hash.folder) {
                    wanted.emplace(slashes(name), hash.size);
                }
            }
            const auto want = [&wanted](std::string_view name, std::uint64_t size) {
                const auto it = wanted.find(slashes(std::string(name)));
                return it != wanted.end() && it->second == size;
            };
            const auto theirs = mine ? zip_file_hashes(orig_zip, error, stop, want) : std::nullopt;
            if (cancelled(ctx.cancel)) {
                file.detail = "Stopped";
                return;
            }
            if (!mine) {
                why_not = "Can't read the zip on the CDN: " + error;
            } else if (!theirs) {
                why_not = "Can't read the original zip from " + host_of(original) + ": " + error;
            } else if (std::string problem = made_from_problem(*mine, *theirs, source.required, source.kept);
                       !problem.empty()) {
                why_not = std::move(problem);
            } else {
                official = file.sha256;
                from = "the original from " + host_of(original) + ", file by file (" + std::to_string(wanted.size()) +
                       " files)";
            }
        }
    }

    if (source.kind == OfficialSource::Kind::Unknown) {
        file.state = CheckState::Failed;
        file.detail = "FloServer Publisher doesn't know where this runtime's official checksums are; "
                      "add it to official_source() in tools/manifest-tool/publish.cpp.";
    } else if (source.kind == OfficialSource::Kind::ByHand) {
        // Only a project that publishes no checksum at all (Apache Lounge),
        // and FloServer's own installer.
        file.state = CheckState::ByHand;
        const CdnPath p = describe_cdn_path(file.path);
        file.detail = p.runtime == kAppFolder
                          ? "FloServer's own " + std::string(p.platform == "linux-x64" ? "Linux package" : "installer") +
                                ". Compare its SHA-256 with the CI build's artifact (the " + p.file +
                                " it uploaded): " + file.sha256
                          : "Its project publishes no checksum list. Compare its SHA-256 with the one on its "
                            "download page: " + file.sha256;
    } else if (!official) {
        // A file with an official source is never signed without that source:
        // it fails, and the next Publish tries again.
        file.state = CheckState::Failed;
        file.detail = why_not + ".";
    } else if (*official == file.sha256) {
        file.state = CheckState::Ok;
        file.detail = "Matches " + from;
    } else {
        file.state = CheckState::Failed;
        file.detail = "DIFFERENT from the official file (" + from + "). Don't publish it.";
    }
}

CdnClock read_cdn_clock(HttpTransport& http, std::string_view cdn, std::chrono::sys_seconds now,
                        const std::atomic<bool>* cancel) {
    HttpLimits limits;
    limits.max_time = std::chrono::seconds{60};
    limits.cancel = cancel;
    // R2 ignores the query; Cloudflare's cache keys on it, so this is never a cached reply.
    const std::string url = std::string(cdn) + "/manifest.json.sig?clock=" +
                            std::to_string(now.time_since_epoch().count());
    const HttpReply r = http.get(url, limits, [](std::span<const std::uint8_t>) { return false; });
    CdnClock clock;
    if (r.status != 200) {
        clock.error = "Can't read the time from the CDN (" + describe_failure(r) + "). Try again.";
        return clock;
    }
    clock.server_date = r.server_date;
    return clock;
}

std::string clock_problem(std::optional<std::chrono::sys_seconds> server_date, std::chrono::sys_seconds now) {
    if (!server_date) {
        return "Can't check this computer's clock (no time from the server). Try again.";
    }
    const auto off = std::chrono::abs(*server_date - now);
    if (off > std::chrono::minutes{10}) {
        return "This computer's clock is " +
               std::to_string(std::chrono::duration_cast<std::chrono::minutes>(off).count()) +
               " minutes off. Set the clock right, then publish.";
    }
    return {};
}

SuccessorCheck check_successor(const LiveList& live, std::string_view templates_json,
                               std::chrono::sys_seconds now) {
    SuccessorCheck check;
    if (live.expired) {
        if (now - live.expires > std::chrono::days{kMaxExpiryDays}) {
            check.stop.push_back("The live list (sequence " + std::to_string(live.sequence) + ") expired on " +
                                 format_utc_time(live.expires).substr(0, 10) +
                                 ", more than 90 days ago. It may be an old copy; check the bucket and "
                                 "publish with floserver-manifest instead.");
        } else {
            check.confirm.push_back("The live list (sequence " + std::to_string(live.sequence) + ") expired on " +
                                    format_utc_time(live.expires).substr(0, 10) +
                                    ". Is that the latest list you published?");
        }
    }
    const json live_templates = json::parse(live.templates_json, nullptr, false);
    const json next_templates = json::parse(templates_json, nullptr, false);
    if (live_templates != next_templates) {
        check.confirm.push_back("The project templates built into this Publisher differ from the live list's (" +
                                std::to_string(live.template_count) +
                                " there). The new list will carry this Publisher's. Is this Publisher the newest build?");
    }
    return check;
}

BuiltList build_next_list(std::string_view cdn, const std::vector<PublishFile>& files,
                          std::int64_t sequence, std::chrono::sys_seconds now, int days) {
    BuiltList built;
    BuildOptions options;
    options.sequence = sequence;
    options.days = days;
    options.now = now;
    options.templates_json = std::string(kBuiltInTemplates);

    nlohmann::ordered_json list = nlohmann::ordered_json::array();
    for (const PublishFile& f : files) {
        if (const CdnPath p = describe_cdn_path(f.path); p.runtime == kAppFolder) {
            (p.platform == "linux-x64" ? options.linux_app_notes_url : options.app_notes_url) = f.notes_url;
        }
        std::string result;
        if (f.state == CheckState::Ok) {
            result = "ok";
        } else if (f.state == CheckState::ByHand && f.accepted) {
            result = "unchecked";
            options.accepted.insert(f.path);
        } else {
            built.errors.push_back(f.title + ": " +
                                   (f.state == CheckState::NotRun   ? std::string("not checked yet")
                                    : f.state == CheckState::ByHand ? std::string("compare it by hand and tick it")
                                                                    : f.detail));
            continue;
        }
        nlohmann::ordered_json entry = nlohmann::ordered_json::object();
        entry["path"] = f.path;
        entry["size"] = f.size;
        entry["sha256"] = f.sha256;
        entry["result"] = result;
        list.push_back(std::move(entry));
    }
    if (!built.errors.empty()) {
        return built;
    }
    nlohmann::ordered_json report = nlohmann::ordered_json::object();
    report["cdn"] = std::string(cdn);
    report["only"] = "";
    report["files"] = std::move(list);

    BuildResult r = build_manifest(report.dump(), options);
    built.errors = std::move(r.errors);
    built.notes = std::move(r.notes);
    built.manifest_json = std::move(r.manifest_json);
    built.sequence = sequence;
    built.runtime_count = r.runtime_count;
    built.template_count = r.template_count;
    built.expires = now + std::chrono::days{days};
    return built;
}

std::string format_size(std::uint64_t bytes) {
    std::array<char, 32> buf{};
    int n = 0;
    if (bytes >= 1'000'000) {
        n = std::snprintf(buf.data(), buf.size(), "%.1f MB", static_cast<double>(bytes) / 1e6);
    } else {
        n = std::snprintf(buf.data(), buf.size(), "%.0f KB", static_cast<double>(bytes) / 1e3);
    }
    return n > 0 ? std::string(buf.data()) : std::string();
}

}  // namespace floserver::manifest_tool
