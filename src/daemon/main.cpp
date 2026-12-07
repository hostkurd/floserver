// floserverd: the background service in the user's session (D2).
//
// The private channel, the runtimes (the signed list, installs as jobs,
// removal), the project list, the local certificate authority, running
// the projects (nginx and the PHP pools that sleep when idle), and the
// app's own updates (downloaded here, installed by the window).

#include "floserver/core/child_process.h"
#include "floserver/core/adminer.h"
#include "floserver/core/apache_settings.h"
#include "floserver/core/backup_service.h"
#include "floserver/core/builtin_templates.h"
#include "floserver/core/build_info.h"
#include "floserver/core/builtin.h"
#include "floserver/core/certificates.h"
#include "floserver/core/data_folder.h"
#include "floserver/core/encoding.h"
#include "floserver/core/http.h"
#include "floserver/core/integration.h"
#include "floserver/core/ipc.h"
#include "floserver/core/mail_service.h"
#include "floserver/core/mailpit.h"
#include "floserver/core/garnet.h"
#include "floserver/core/redis_service.h"
#include "floserver/core/paths.h"
#include "floserver/core/phpmyadmin.h"
#include "floserver/core/process.h"
#include "floserver/core/project_service.h"
#include "floserver/core/protocol.h"
#include "floserver/core/request_log.h"
#include "floserver/core/shared_sites.h"
#include "floserver/core/runtime_service.h"
#include "floserver/core/runtime_store.h"
#include "floserver/core/trust_store.h"
#include "floserver/core/update_service.h"
#include "floserver/core/database_service.h"
#include "floserver/core/mariadb_settings.h"
#include "floserver/core/mariadb.h"
#include "floserver/core/nginx_config.h"
#include "floserver/core/project_config.h"
#include "floserver/core/site_plan.h"
#include "floserver/core/secret_store.h"
#include "floserver/core/template_service.h"
#include "floserver/core/web_service.h"
#include "floserver/core/web_settings.h"

#include <algorithm>
#include <cctype>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <functional>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#endif

namespace {

namespace ipc = floserver::core::ipc;
namespace protocol = floserver::core::protocol;
using nlohmann::json;
using Clock = std::chrono::steady_clock;

// Same-user programs only can connect (the channel sees to that), but cap
// them anyway so a stuck one can't pile up threads without end.
constexpr int kMaxClients = 64;
// Settings → Folders: the data folder's size is given up after this long.
constexpr auto kFolderWalkTime = std::chrono::seconds(4);

// Settings → Folders' leftover clean-up: holds off installs, removals and
// New project for as long as it lives, where none was running when it began
// (runtimes / templates: false when one was, so its files are left alone).
class CleanupGate {
public:
    CleanupGate(floserver::core::RuntimeService* r, floserver::core::TemplateService* t)
        : r_(r), t_(t), runtimes(r != nullptr && r->begin_cleanup()), templates(t != nullptr && t->begin_cleanup()) {}
    ~CleanupGate() {
        if (runtimes) {
            r_->end_cleanup();
        }
        if (templates) {
            t_->end_cleanup();
        }
    }
    CleanupGate(const CleanupGate&) = delete;
    CleanupGate& operator=(const CleanupGate&) = delete;
    CleanupGate(CleanupGate&&) = delete;
    CleanupGate& operator=(CleanupGate&&) = delete;

private:
    floserver::core::RuntimeService* r_;
    floserver::core::TemplateService* t_;

public:
    const bool runtimes;
    const bool templates;
};

// Counts client threads so shutdown can wait for replies to be sent.
class ActiveClients {
public:
    // False when kMaxClients are already being served.
    bool try_add() {
        const std::lock_guard lock(mutex_);
        if (count_ >= kMaxClients) {
            return false;
        }
        ++count_;
        return true;
    }
    void remove() {
        {
            const std::lock_guard lock(mutex_);
            --count_;
        }
        changed_.notify_all();
    }
    // True when every client has finished.
    bool wait_until_idle(std::chrono::milliseconds limit) {
        std::unique_lock lock(mutex_);
        return changed_.wait_for(lock, limit, [this] { return count_ == 0; });
    }

private:
    std::mutex mutex_;
    std::condition_variable changed_;
    int count_ = 0;
};

// The runtime work, or nothing when there's no data folder to keep it in.
std::unique_ptr<floserver::core::RuntimeService> make_runtimes(
    const std::shared_ptr<floserver::core::HttpTransport>& transport,
    std::function<void(const std::string&, const std::string&)> installed) {
    namespace core = floserver::core;
    const auto data = core::data_dir();
    if (!data) {
        return nullptr;
    }
    core::RuntimeServiceConfig config;
    config.data_dir = *data;
    config.platform = std::string(core::current_platform());
    config.keys = core::builtin_manifest_keys();
    config.source = {std::string(core::kManifestUrl), std::string(core::kManifestSignatureUrl)};
    config.builtin_templates_json = std::string(core::kBuiltInTemplatesJson);
    config.installed = std::move(installed);
    // The Visual C++ runtime DLLs ship next to floserverd (see its CMakeLists.txt).
    if (const auto self = core::executable_path()) {
        const auto dir = self->parent_path();
        std::error_code ec;
        if (std::filesystem::is_regular_file(dir / "vcruntime140.dll", ec)) {
            config.vc_runtime_dir = dir;
        }
    }
    return std::make_unique<core::RuntimeService>(std::move(config), transport);
}

// The app's updates (Q5): the same signed list, read again by the runtimes.
std::unique_ptr<floserver::core::UpdateService> make_updates(
    floserver::core::RuntimeService& runtimes, const std::shared_ptr<floserver::core::HttpTransport>& transport) {
    namespace core = floserver::core;
    const auto data = core::data_dir();
    if (!data) {
        return nullptr;
    }
    core::UpdateServiceConfig config;
    config.data_dir = *data;
    config.current_version = core::kVersion;
    config.fetch_list = [&runtimes](std::string& error) { return runtimes.fresh_list(error); };
    // FLOSERVER_UPDATE_DELAY (seconds): the first check sooner or later, for tests and dev copies.
    if (const auto delay = core::get_env("FLOSERVER_UPDATE_DELAY")) {
        try {
            config.first_delay = std::chrono::seconds(std::max(0L, std::stol(*delay)));
        } catch (const std::exception&) {  // NOLINT(bugprone-empty-catch): ignored, the usual delay is used
        }
    }
    config.platform = std::string(core::this_app_platform());
    // Windows and the Linux package (D36.13) update; macOS's package comes
    // later, and until then app updates say they aren't available there.
    if (config.platform.empty()) {
        return std::make_unique<core::UpdateService>(std::move(config), nullptr);
    }
    return std::make_unique<core::UpdateService>(std::move(config), transport);
}

// FLOSERVER_WEB_PORTS ("18080,18443"), FLOSERVER_IDLE_SECONDS and
// FLOSERVER_PHP_WORKERS replace the usual ports, idle time and PHP workers
// per pool, for tests and dev copies.
floserver::core::WebServiceConfig web_config(const std::filesystem::path& data) {
    namespace core = floserver::core;
    core::WebServiceConfig config;
    config.data_dir = data;
    if (const auto ports = core::get_env("FLOSERVER_WEB_PORTS")) {
        const auto comma = ports->find(',');
        try {
            const auto http = std::stoul(ports->substr(0, comma));
            const auto https = comma == std::string::npos ? http + 363 : std::stoul(ports->substr(comma + 1));
            if (http > 0 && http < 65536 && https > 0 && https < 65536) {
                config.fixed_ports = core::WebPorts{static_cast<core::Port>(http), static_cast<core::Port>(https), true};
            }
        } catch (const std::exception&) {  // NOLINT(bugprone-empty-catch): ignored, the usual ports are used
        }
    }
    if (const auto workers = core::get_env("FLOSERVER_PHP_WORKERS")) {
        try {
            config.php_workers = std::clamp<std::size_t>(std::stoul(*workers), 1, 16);
        } catch (const std::exception&) {  // NOLINT(bugprone-empty-catch): ignored, the usual count is used
        }
    }
    if (const auto idle = core::get_env("FLOSERVER_IDLE_SECONDS")) {
        try {
            config.idle_after = std::chrono::seconds(std::max(1L, std::stol(*idle)));
        } catch (const std::exception&) {  // NOLINT(bugprone-empty-catch): ignored, the usual idle time is used
        }
    }
    return config;
}

std::optional<std::int64_t> job_id(const json& params) {
    if (params.contains("id") && params["id"].is_number_integer()) {
        return params["id"].get<std::int64_t>();
    }
    return std::nullopt;
}

std::string string_param(const json& params, const char* key) {
    if (params.contains(key) && params[key].is_string()) {
        return params[key].get<std::string>();
    }
    return {};
}

std::optional<bool> bool_param(const json& params, const char* key) {
    if (params.contains(key) && params[key].is_boolean()) {
        return params[key].get<bool>();
    }
    return std::nullopt;
}

struct Service {
    std::shared_ptr<ipc::Server> server;
    std::unique_ptr<floserver::core::RuntimeService> runtimes;
    std::unique_ptr<floserver::core::UpdateService> updates;
    std::unique_ptr<floserver::core::ProjectService> projects;
    std::unique_ptr<floserver::core::CertStore> certs;
    std::unique_ptr<floserver::core::WebService> web;
    std::unique_ptr<floserver::core::WebSettingsService> web_settings;
    std::unique_ptr<floserver::core::ApacheSettingsService> apache_settings;
    std::unique_ptr<floserver::core::SecretStore> secrets;
    std::unique_ptr<floserver::core::DatabaseService> databases;
    std::unique_ptr<floserver::core::TemplateService> templates;
    std::unique_ptr<floserver::core::BackupService> backups;
    std::unique_ptr<floserver::core::PhpMyAdminConfigWriter> phpmyadmin;
    std::unique_ptr<floserver::core::MailService> mail;
    std::unique_ptr<floserver::core::RedisService> redis;
    std::optional<std::filesystem::path> data;

    // integration.json for FloCMS Studio (D14): rewritten when what it says
    // changed (an install, a removal, a database port).
    // Never throws: it runs on its own thread, where an exception would end
    // the service.
    void refresh_integration() const noexcept {
        if (!data) {
            return;
        }
        try {
            const json status = databases ? databases->status() : json::object();
            std::string error;
            (void)floserver::core::write_integration(
                *data, floserver::core::integration_json(floserver::core::collect_integration(*data, status)),
                error);
        } catch (const std::exception&) {  // NOLINT(bugprone-empty-catch): tried again in 5 s
        }
    }

    // Projects a rename (D22) or a removal with its database is working on,
    // by name: one at a time on each, so a drop never meets a rename half-way.
    mutable std::mutex busy_mutex;
    mutable std::set<std::string> busy;
    class BusyHold {
    public:
        BusyHold(const Service& service, std::string project) : service_(&service), project_(std::move(project)) {
            const std::lock_guard lock(service_->busy_mutex);
            held_ = service_->busy.insert(project_).second;
        }
        BusyHold(const BusyHold&) = delete;
        BusyHold& operator=(const BusyHold&) = delete;
        BusyHold(BusyHold&&) = delete;
        BusyHold& operator=(BusyHold&&) = delete;
        ~BusyHold() {
            if (held_) {
                const std::lock_guard lock(service_->busy_mutex);
                service_->busy.erase(project_);
            }
        }
        [[nodiscard]] bool held() const { return held_; }

    private:
        const Service* service_;
        std::string project_;
        bool held_ = false;
    };
    [[nodiscard]] static std::string busy_error(const protocol::Request& r, const std::string& project) {
        return protocol::make_error(r.id, "busy", project + " is being renamed or removed just now; try again in a moment");
    }

    // Wakes the integration thread when the service quits.
    std::mutex integration_mutex;
    std::condition_variable integration_wake;

    // Adds what's running to a project's description: its address and
    // whether its PHP or its own server is running or asleep (and why it
    // failed).
    void add_run_state(json& project, const json& sites) const {
        const std::string name = project.value("name", std::string());
        if (!sites.contains(name)) {
            return;
        }
        const json& s = sites[name];
        for (const char* key : {"address", "run", "error"}) {
            if (s.contains(key)) {
                project[key] = s[key];
            }
        }
        // Held back by what the service found (nginx missing, a pool that
        // can't open): that wins over the plan's "ready".
        for (const char* key : {"state", "missing", "problem"}) {
            if (s.contains(key)) {
                project[key] = s[key];
            }
        }
    }
    Clock::time_point started = Clock::now();
    ActiveClients clients;
    std::atomic<bool> quitting{false};

    // After Mailpit `version` was installed: the older installs go, with
    // Mailpit stopped meanwhile; its emails stay (they're in the data folder).
    void replace_older_mailpit(const std::string& name, const std::string& version) const noexcept {
        namespace core = floserver::core;
        if (name != core::kMailpitRuntime || !mail || !runtimes || !data) {
            return;
        }
        try {
            bool removed = false;
            {
                const core::MailService::RemovalHold hold = mail->hold_for_removal();
                for (const core::InstalledRuntime& r : core::list_installed(core::runtimes_dir(*data))) {
                    if (r.name == name && r.version != version) {
                        core::ServiceRefusal ignored;  // left for the user to remove
                        removed = runtimes->remove(r.name, core::path_to_utf8(r.dir.filename()), ignored) || removed;
                    }
                }
            }
            mail->reload();
            if (web) {
                (void)web->reload();
            }
            (void)removed;
        } catch (const std::exception&) {  // NOLINT(bugprone-empty-catch): the older install stays; nothing breaks
        }
    }

    // After an install (D30): Garnet is updated in place like Mailpit (the
    // older installs go, saved and stopped meanwhile; its data stays in
    // <data>/garnet), and a new Garnet, .NET or phpredis reaches the
    // service and the pools (a PHP with Redis on loads phpredis).
    void after_install(const std::string& name, const std::string& version) const noexcept {
        namespace core = floserver::core;
        replace_older_mailpit(name, version);
        // phpMyAdmin or Adminer may have brought nginx with it: served now, not at the next reload.
        if ((name == core::kPhpMyAdminRuntime || name == core::kAdminerRuntime) && web) {
            try {
                (void)web->reload();
            } catch (const std::exception&) {  // NOLINT(bugprone-empty-catch): the supervisor's next reload serves it
            }
        }
        if (!redis || !runtimes || !data) {
            return;
        }
        try {
            if (name == core::kGarnetRuntime) {
                // Garnet, and the .NET runtime that came with it: only the newest stays.
                const core::RedisService::RemovalHold hold = redis->hold_for_removal();
                const auto installed = core::list_installed(core::runtimes_dir(*data));
                const core::InstalledRuntime* dotnet = core::newest_dotnet(installed);
                for (const core::InstalledRuntime& r : installed) {
                    const bool old_garnet = r.name == name && r.version != version;
                    const bool old_dotnet = r.name == core::kDotnetRuntime && dotnet != nullptr && r.dir != dotnet->dir;
                    if (old_garnet || old_dotnet) {
                        core::ServiceRefusal ignored;  // left for the user to remove
                        (void)runtimes->remove(r.name, core::path_to_utf8(r.dir.filename()), ignored);
                    }
                }
                redis->reload();  // the new install, before the hold lets Garnet start again
            }
            if (name == core::kValkeyRuntime) {
                // Valkey (D39): only the newest stays.
                const core::RedisService::RemovalHold hold = redis->hold_for_removal();
                for (const core::InstalledRuntime& r : core::list_installed(core::runtimes_dir(*data))) {
                    if (r.name == name && r.version != version) {
                        core::ServiceRefusal ignored;  // left for the user to remove
                        (void)runtimes->remove(r.name, core::path_to_utf8(r.dir.filename()), ignored);
                    }
                }
                redis->reload();  // the new install, before the hold lets Valkey start again
            }
            if (name == core::kGarnetRuntime || name == core::kDotnetRuntime || name == core::kPhpRedisRuntime ||
                name == core::kValkeyRuntime || name == "php") {
                redis->reload();
                if (web) {
                    (void)web->reload();  // the pools load the newest phpredis now
                }
                remove_older_php_redis();
            }
        } catch (const std::exception&) {  // NOLINT(bugprone-empty-catch): the older install stays; nothing breaks
        }
    }

    // phpredis: only the newest of each PHP series stays (D30). One a pool
    // still has loaded (Windows) stays until the next install.
    void remove_older_php_redis() const {
        namespace core = floserver::core;
        if (!data || !runtimes) {
            return;
        }
        const auto installed = core::list_installed(core::runtimes_dir(data.value()));
        for (const core::InstalledRuntime& r : installed) {
            if (r.name != core::kPhpRedisRuntime) {
                continue;
            }
            const auto series = core::php_redis_series_of_variant(r.variant);
            const core::InstalledRuntime* newest = series ? core::php_redis_for(installed, *series + ".0") : nullptr;
            if (newest != nullptr && newest->dir != r.dir) {
                core::ServiceRefusal ignored;
                (void)runtimes->remove(r.name, core::path_to_utf8(r.dir.filename()), ignored);
            }
        }
    }

    // After Garnet's last install went (D30): what came with it goes too
    // (the .NET runtime and phpredis: nothing else uses them), once the
    // pools no longer load phpredis.
    void remove_garnet_parts() const {
        namespace core = floserver::core;
        if (!runtimes || !data) {
            return;
        }
        const auto installed = core::list_installed(core::runtimes_dir(*data));
        if (core::newest_garnet(installed) != nullptr) {
            return;
        }
        if (web) {
            (void)web->reload();
        }
        for (const core::InstalledRuntime& r : installed) {
            if (r.name == core::kDotnetRuntime || r.name == core::kPhpRedisRuntime) {
                core::ServiceRefusal ignored;  // a file in use stays; it's hidden and harmless
                (void)runtimes->remove(r.name, core::path_to_utf8(r.dir.filename()), ignored);
            }
        }
    }

    // The reply to one runtime or job request.
    [[nodiscard]] std::string runtime_request(const protocol::Request& r) const {
        if (!runtimes) {
            return protocol::make_error(r.id, "no_data_folder",
                                        "FloServer can't find a folder to keep runtimes in (LOCALAPPDATA or HOME)");
        }
        floserver::core::ServiceRefusal refusal;
        if (r.method == "runtimes.list") {
            const bool refresh = r.params.contains("refresh") && r.params["refresh"].is_boolean() &&
                                 r.params["refresh"].get<bool>();
            const bool installed_only = bool_param(r.params, "installed_only").value_or(false);
            json out = runtimes->list(refresh, installed_only, bool_param(r.params, "cached").value_or(false));
            // Settings (D20): who uses each install, and the defaults. Not
            // for the window's 2 s poll (installed_only): it reads every
            // project's floserver.json.
            if (!installed_only && projects && data) {
                floserver::core::ServiceRefusal ignored;
                const auto users = projects->runtime_users(
                    floserver::core::list_installed(floserver::core::runtimes_dir(*data)), ignored);
                for (json& entry : out["installed"]) {
                    const std::string key = entry.value("name", std::string()) + "/" + entry.value("folder", std::string());
                    entry["used_by"] = users && users->contains(key) ? (*users)[key] : json::array();
                }
                if (const auto defaults = projects->defaults(ignored)) {
                    out["defaults"] = *defaults;
                }
                // Tools: how phpMyAdmin and Adminer are served (their addresses, or why not).
                if (web) {
                    const json status = web->status();
                    out["phpmyadmin"] = status.contains("phpmyadmin") ? status.at("phpmyadmin") : json();
                    out["adminer"] = status.contains("adminer") ? status.at("adminer") : json();
                    out["mail"] = status.contains("mail") ? status.at("mail") : json();
                }
            }
            return protocol::make_result(r.id, out);
        }
        if (r.method == "runtimes.default") {
            if (!projects) {
                return protocol::make_error(r.id, "no_data_folder", "FloServer can't find its data folder");
            }
            std::optional<std::string> series;
            if (r.params.contains("series") && r.params["series"].is_string()) {
                series = r.params["series"].get<std::string>();
            } else if (r.params.contains("series") && !r.params["series"].is_null()) {
                return protocol::make_error(r.id, "bad_params", R"("series" is a version such as "8.5", or null)");
            }
            const auto result = projects->set_default(string_param(r.params, "name"), series, refusal);
            return result ? protocol::make_result(r.id, {{"defaults", *result}})
                          : protocol::make_error(r.id, refusal.code, refusal.message);
        }
        if (r.method == "runtimes.install") {
            const auto id = runtimes->install(string_param(r.params, "name"), string_param(r.params, "version"),
                                              refusal, string_param(r.params, "variant"));
            return id ? protocol::make_result(r.id, {{"job", *id}})
                      : protocol::make_error(r.id, refusal.code, refusal.message);
        }
        if (r.method == "runtimes.remove") {
            // A runtime a project or shared sites use isn't removed (D20):
            // that project would stop working, or ask to download it again.
            if (projects && data) {
                const std::string name = string_param(r.params, "name");
                const std::string version = string_param(r.params, "version");
                const auto users = projects->runtime_users(
                    floserver::core::list_installed(floserver::core::runtimes_dir(*data)), refusal);
                if (!users) {
                    return protocol::make_error(r.id, refusal.code, refusal.message);
                }
                const std::string key = name + "/" + version;
                if (users->contains(key) && !(*users)[key].empty()) {
                    std::string who;
                    for (const json& u : (*users)[key]) {
                        const std::string n = u.get<std::string>();
                        who += (who.empty() ? "" : ", ") + (n == floserver::core::kSharedSiteName ? std::string("shared sites") : n);
                    }
                    return protocol::make_error(r.id, "in_use",
                                                name + " " + version + " is used by " + who +
                                                    "; give them another version first");
                }
            }
            // Every installed MariaDB and MySQL has a server (asleep, or
            // woken by phpMyAdmin): one running from this install lets go of
            // its files first. The hold ends with `hold`, whatever happens.
            const std::string name = string_param(r.params, "name");
            const std::string version = string_param(r.params, "version");
            // Mailpit (D27): "keep_emails" (default true) keeps mailpit.db for a later install.
            bool keep_emails = true;
            if (r.params.is_object() && r.params.contains("keep_emails")) {
                if (!r.params.at("keep_emails").is_boolean()) {
                    return protocol::make_error(r.id, "bad_params", "keep_emails is true or false");
                }
                keep_emails = r.params.at("keep_emails").get<bool>();
            }
            // The .NET runtime is Garnet's (D30): it goes with Garnet.
            if (name == floserver::core::kDotnetRuntime && data &&
                floserver::core::newest_garnet(floserver::core::list_installed(floserver::core::runtimes_dir(*data))) !=
                    nullptr) {
                return protocol::make_error(r.id, "in_use", "Garnet (Redis) needs the .NET runtime; remove Garnet instead");
            }
            const floserver::core::DatabaseService::RemovalHold hold =
                floserver::core::database_service_family(name) && databases
                    ? databases->hold_for_removal(version, name)
                    : floserver::core::DatabaseService::RemovalHold();
            // Garnet saves and stops first (D30): its program is in use while it runs.
            const bool is_garnet =
                (name == floserver::core::kGarnetRuntime || name == floserver::core::kValkeyRuntime) && redis;
            floserver::core::RedisService::RemovalHold redis_hold =
                is_garnet ? redis->hold_for_removal() : floserver::core::RedisService::RemovalHold();
            // Mailpit stops first (its program and database are in use while it runs).
            const bool is_mailpit = name == floserver::core::kMailpitRuntime && mail;
            // A plain guard, not std::optional: GCC -O3 warns (maybe-uninitialized) about the optional.
            floserver::core::MailService::RemovalHold mail_hold =
                is_mailpit ? mail->hold_for_removal() : floserver::core::MailService::RemovalHold();
            const bool removed = runtimes->remove(name, version, refusal);
            json result = json::object();
            if (removed && is_mailpit && !keep_emails) {
                // Only with the last Mailpit: another version still installed uses them.
                bool another = false;
                if (data) {
                    for (const auto& installed : floserver::core::list_installed(floserver::core::runtimes_dir(*data))) {
                        another = another || installed.name == floserver::core::kMailpitRuntime;
                    }
                }
                std::string error;
                result["emails_deleted"] = !another && mail->delete_emails(error);
                if (another) {
                    result["emails_kept"] = "another Mailpit version is still installed and uses them";
                } else if (!error.empty()) {
                    result["emails_error"] = floserver::core::clean_error_text(error);
                }
            }
            mail_hold.release();
            redis_hold.release();
            if (removed && is_garnet) {
                remove_garnet_parts();
                redis->reload();
            }
            if (removed && name == "php" && data) {
                // phpredis for a series no PHP is left on goes too.
                const auto left = floserver::core::list_installed(floserver::core::runtimes_dir(*data));
                for (const auto& pr : left) {
                    if (pr.name != floserver::core::kPhpRedisRuntime) {
                        continue;
                    }
                    const auto series = floserver::core::php_redis_series_of_variant(pr.variant);
                    const bool still = series && std::any_of(left.begin(), left.end(), [&](const auto& php) {
                        return php.name == "php" && floserver::core::php_series_of(php.version) == *series;
                    });
                    if (!still) {
                        floserver::core::ServiceRefusal ignored;
                        (void)runtimes->remove(pr.name, floserver::core::path_to_utf8(pr.dir.filename()), ignored);
                    }
                }
            }
            if (removed && is_mailpit) {
                mail->reload();
                if (web) {
                    (void)web->reload();  // the inbox and PHP's mail() lines go
                }
            }
            return removed ? protocol::make_result(r.id, result)
                           : protocol::make_error(r.id, refusal.code, refusal.message);
        }
        const auto id = job_id(r.params);
        if (!id) {
            return protocol::make_error(r.id, "bad_params", "a job id is needed");
        }
        if (r.method == "jobs.get") {
            const auto job = runtimes->job(*id);
            return job ? protocol::make_result(r.id, *job)
                       : protocol::make_error(r.id, "unknown_job", "there's no job " + std::to_string(*id));
        }
        return protocol::make_result(r.id, {{"cancelled", runtimes->cancel(*id)}});
    }

    // The reply to one updates.* request (Q5).
    [[nodiscard]] std::string update_request(const protocol::Request& r) const {
        if (!updates) {
            return protocol::make_error(r.id, "no_data_folder",
                                        "FloServer can't find a folder to keep the update in (LOCALAPPDATA or HOME)");
        }
        if (r.method == "updates.cancel") {
            return protocol::make_result(r.id, {{"cancelled", updates->cancel()}});
        }
        if (r.method == "updates.check") {
            std::string error;
            std::uint64_t wait_for = 0;
            if (!updates->check(error, &wait_for)) {
                return protocol::make_error(r.id, "updates_unavailable", error);
            }
            // flo update waits until "checks" gets here (D36.13).
            json reply = updates->status();
            reply["wait_for"] = wait_for;
            return protocol::make_result(r.id, reply);
        }
        return protocol::make_result(r.id, updates->status());
    }

    // projects.log {name, kind: "php", lines}: the last lines of the PHP
    // error log of the pool the project runs in (D32, flo mcp's read_log).
    // The file is named by the web service's own pool key, never by the
    // request; other projects on the same PHP version and settings share it
    // ("shared_with"). Refused when the project runs no PHP right now.
    [[nodiscard]] std::string php_log_reply(std::int64_t id, const std::string& name, std::size_t lines) const {
        namespace core = floserver::core;
        const json status = web ? web->status() : json::object();
        if (auto log = core::pool_php_log(status, core::web_dir(data.value_or(std::filesystem::path())), name, lines)) {
            return protocol::make_result(id, *log);
        }
        return protocol::make_error(id, "no_php",
                                    name + " doesn't run PHP right now (it's off, can't start, or doesn't use PHP)");
    }

    // The reply to one projects.* request.
    [[nodiscard]] std::string project_request(const protocol::Request& r) const {
        namespace core = floserver::core;
        if (!projects) {
            return protocol::make_error(r.id, "no_data_folder",
                                        "FloServer can't find a folder to keep its settings in (LOCALAPPDATA or HOME)");
        }
        core::ServiceRefusal refusal;
        std::optional<json> result;
        const std::string name = string_param(r.params, "name");
        if (r.method == "projects.list") {
            result = projects->list(refusal);
            if (result && web) {
                const json sites = web->status()["sites"];
                for (json& p : (*result)["projects"]) {
                    add_run_state(p, sites);
                }
            }
            return result ? protocol::make_result(r.id, *result) : protocol::make_error(r.id, refusal.code, refusal.message);
        }
        if (r.method == "shared.get" || r.method == "shared.set") {
            // Shared sites (D19): the settings, the folders and how they run.
            // "folders": false leaves the www folder unread (the window asks
            // every 2 seconds and never shows the folders).
            json params = r.params.is_object() ? r.params : json::object();
            const bool folders = !params.contains("folders") || !params["folders"].is_boolean() ||
                                 params["folders"].get<bool>();
            params.erase("folders");
            if (r.method == "shared.get") {
                result = projects->shared(refusal, folders);
            } else {
                result = projects->set_shared(params, refusal, folders);
                if (result && databases) {
                    (void)databases->reload();
                }
            }
            if (result && web) {
                const json status = r.method == "shared.set" ? web->reload() : web->status();
                const json& run = status.value("shared", json());
                (*result)["status"] = run.is_object() ? run : json(nullptr);
            }
            return result ? protocol::make_result(r.id, *result) : protocol::make_error(r.id, refusal.code, refusal.message);
        }
        if (r.method == "projects.log") {
            // Only a registered project's log (or shared sites'), never a path from the request.
            if (name != core::kSharedSiteName && !projects->folder(name, refusal)) {
                return protocol::make_error(r.id, refusal.code, refusal.message);
            }
            std::size_t lines = 50;
            if (r.params.contains("lines") && r.params["lines"].is_number_unsigned()) {
                lines = std::min<std::size_t>(r.params["lines"].get<std::size_t>(), core::kRequestLogMaxEntries);
            }
            const std::string kind = string_param(r.params, "kind");
            if (kind == "php") {
                return php_log_reply(r.id, name, lines);
            }
            if (!kind.empty() && kind != "web") {
                return protocol::make_error(r.id, "bad_params", R"("kind" is "web" or "php")");
            }
            json entries = json::array();
            for (const core::RequestLogEntry& e :
                 core::read_request_log(core::request_log_file(core::web_dir(data.value_or(std::filesystem::path())), name), lines)) {
                entries.push_back({{"t", e.time_ms},
                                   {"status", e.status},
                                   {"ms", e.duration_ms},
                                   {"method", e.method},
                                   {"uri", e.uri}});
            }
            return protocol::make_result(r.id, {{"entries", std::move(entries)}});
        }
        if (r.method == "projects.rename") {
            return rename_request(r, name);
        }
        if (r.method == "projects.add") {
            const std::filesystem::path dir = core::path_from_utf8(string_param(r.params, "path"));
            if (!dir.is_absolute()) {
                return protocol::make_error(r.id, "bad_params", "the project folder must be a full path");
            }
            result = projects->add(dir, name, refusal);
        } else if (r.method == "projects.remove") {
            // "drop_database": its own database and user go first (named by the
            // service, never by the request); a failed drop keeps the project,
            // so the user can try again.
            bool drop = false;
            bool dropped = false;
            if (r.params.is_object() && r.params.contains("drop_database")) {
                if (!r.params["drop_database"].is_boolean()) {
                    return protocol::make_error(r.id, "bad_params", "drop_database is true or false");
                }
                drop = r.params["drop_database"].get<bool>();
            }
            if (drop) {
                if (!projects->folder(name, refusal)) {
                    return protocol::make_error(r.id, refusal.code, refusal.message);
                }
                if (!databases) {
                    return protocol::make_error(r.id, "no_data_folder",
                                                "FloServer can't find a folder to keep its settings in (LOCALAPPDATA or HOME)");
                }
            }
            // Never while it's being renamed (D22): the drop names its database by the project.
            std::optional<BusyHold> busy_hold;
            if (drop) {
                busy_hold.emplace(*this, name);
                if (!busy_hold->held()) {
                    return busy_error(r, name);
                }
            }
            // No login makes its database again between the drop and the removal.
            const core::DatabaseService::ProjectHold hold =
                drop ? databases->hold_project(name) : core::DatabaseService::ProjectHold();
            if (drop && !databases->drop_project_database(name, refusal, dropped)) {
                return protocol::make_error(r.id, refusal.code, refusal.message);
            }
            // Its folder as the service had it: the window moves it to the
            // Recycle Bin (when asked) only if it's the one it showed.
            core::ServiceRefusal folder_refusal;
            const auto folder = projects->folder(name, folder_refusal);
            if (projects->remove(name, refusal)) {
                result = json::object();
                if (folder) {
                    (*result)["path"] = core::path_to_utf8(*folder);
                }
                if (drop) {
                    (*result)["database_dropped"] = dropped;
                }
                // Its request log goes too, so a new project with the name starts empty.
                if (data) {
                    std::error_code ec;
                    std::filesystem::remove(core::request_log_file(core::web_dir(*data), name), ec);
                }
            }
        } else if (r.method == "projects.php") {
            // The project's own PHP extensions and php.ini values (D20), in its floserver.json.
            const json none;
            result = projects->project_php(name, r.params.is_object() ? r.params.value("extensions", none) : none,
                                           r.params.is_object() ? r.params.value("ini", none) : none, refusal);
        } else if (r.method == "projects.use") {
            // "php" may be false (no PHP), the same as "none".
            std::optional<std::string> value;
            const bool php_false = string_param(r.params, "key") == "php" && r.params.contains("value") &&
                                   r.params.at("value").is_boolean() && !r.params.at("value").get<bool>();
            if (php_false) {
                value = std::string(floserver::core::kPhpNone);
            } else if (r.params.contains("value") && r.params.at("value").is_string()) {
                value = r.params.at("value").get<std::string>();
            } else if (r.params.contains("value") && !r.params.at("value").is_null()) {
                return protocol::make_error(r.id, "bad_params",
                                            "value is a string (false also turns PHP off), or null to remove the key");
            }
            result = projects->use(name, string_param(r.params, "key"), value, refusal);
        } else {  // projects.set
            result = projects->set(name, bool_param(r.params, "on"), bool_param(r.params, "keep_running"), refusal);
        }
        // Every change takes effect at once.
        if (result && web) {
            const json sites = web->reload()["sites"];
            if (result->contains("name")) {
                add_run_state(*result, sites);
            }
        }
        if (result && databases) {
            (void)databases->reload();
        }
        return result ? protocol::make_result(r.id, *result) : protocol::make_error(r.id, refusal.code, refusal.message);
    }

    // projects.rename {name, new_name, rename_folder?} (D22). The reply is
    // the project under its new name, with "old_name", "old_path" and
    // "old_database_name". What
    // was the old name's goes with it: its certificate (the new one is made
    // by the reload), its request log and its own server's log. With
    // rename_folder, nothing of FloServer's runs in the folder while it's
    // renamed (its own server is stopped first).
    [[nodiscard]] std::string rename_request(const protocol::Request& r, const std::string& name) const {
        namespace core = floserver::core;
        namespace fs = std::filesystem;
        const std::string new_name = string_param(r.params, "new_name");
        bool rename_folder = false;
        if (r.params.is_object() && r.params.contains("rename_folder")) {
            if (!r.params["rename_folder"].is_boolean()) {
                return protocol::make_error(r.id, "bad_params", "rename_folder is true or false");
            }
            rename_folder = r.params["rename_folder"].get<bool>();
        }
        core::ServiceRefusal refusal;
        // A name that can't be used is refused before anything stops.
        if (!projects->check_rename(name, new_name, refusal)) {
            return protocol::make_error(r.id, refusal.code, refusal.message);
        }
        // Not while its database is being dropped (projects.remove), and no
        // login makes it meanwhile: the project's name is changing.
        const BusyHold busy_hold(*this, name);
        if (!busy_hold.held()) {
            return busy_error(r, name);
        }
        const core::DatabaseService::ProjectHold database_hold =
            databases ? databases->hold_project(name) : core::DatabaseService::ProjectHold();
        std::optional<json> result;
        {
            const core::WebService::ProjectHold hold =
                rename_folder && web ? web->hold_project(name) : core::WebService::ProjectHold();
            result = projects->rename(name, new_name, rename_folder, refusal);
        }
        if (!result) {
            if (rename_folder && web) {
                (void)web->reload();  // served again at once, as it was
            }
            return protocol::make_error(r.id, refusal.code, refusal.message);
        }
        // A log takes the new name when there's none under it yet (or only
        // an empty one, which nginx makes when it reloads); else it's kept
        // beside it as <new>.log.old. Tried before the reload (nginx keeps
        // writing a renamed file) and after it (the old name's own server
        // has stopped by then).
        const auto move_log = [](const fs::path& from, const fs::path& to) {
            std::error_code ec;
            if (!fs::exists(from, ec)) {
                return;
            }
            if (fs::exists(to, ec) && fs::file_size(to, ec) > 0 && !ec) {
                fs::path aside = to;
                aside += ".old";
                fs::rename(from, aside, ec);
                return;
            }
            fs::rename(from, to, ec);
        };
        const auto move_logs = [&] {
            if (!data) {
                return;
            }
            const fs::path web_folder = core::web_dir(*data);
            move_log(core::request_log_file(web_folder, name), core::request_log_file(web_folder, new_name));
            move_log(web_folder / "apps" / core::path_from_utf8(name + ".log"),
                     web_folder / "apps" / core::path_from_utf8(new_name + ".log"));
        };
        move_logs();
        if (web) {
            const json sites = web->reload()["sites"];
            add_run_state(*result, sites);
        }
        move_logs();
        // nginx has the new name's certificate now; the old one goes.
        if (certs) {
            std::string ignored;
            (void)certs->remove_site(name, ignored);
        }
        if (databases) {
            (void)databases->reload();
        }
        return protocol::make_result(r.id, *result);
    }

    // The reply to one php.* request: Settings → PHP (D20), per series.
    //   php.get {series}; php.set {series, extensions?, ini?}; php.custom_ini {series} -> {"path"};
    //   php.final_ini {series} -> {"path"} (the php.ini it uses, to look at)
    [[nodiscard]] std::string php_request(const protocol::Request& r) const {
        if (!projects) {
            return protocol::make_error(r.id, "no_data_folder",
                                        "FloServer can't find a folder to keep its settings in (LOCALAPPDATA or HOME)");
        }
        floserver::core::ServiceRefusal refusal;
        const std::string series = string_param(r.params, "series");
        if (r.method == "php.final_ini") {
            const auto path = projects->php_final_ini(series, refusal);
            return path ? protocol::make_result(r.id, {{"path", floserver::core::path_to_utf8(*path)}})
                        : protocol::make_error(r.id, refusal.code, refusal.message);
        }
        if (r.method == "php.custom_ini") {
            // Made here, opened by the window; its text is read on the next reload.
            const auto path = projects->php_custom_ini(series, refusal);
            return path ? protocol::make_result(r.id, {{"path", floserver::core::path_to_utf8(*path)}})
                        : protocol::make_error(r.id, refusal.code, refusal.message);
        }
        std::optional<json> result;
        if (r.method == "php.get") {
            result = projects->php_get(series, refusal);
        } else {
            const json none;
            result = projects->php_set(series, r.params.is_object() ? r.params.value("extensions", none) : none,
                                       r.params.is_object() ? r.params.value("ini", none) : none, refusal);
            // Pools on the series get new keys: they restart with the new php.ini now.
            if (result && web) {
                (void)web->reload();
            }
        }
        return result ? protocol::make_result(r.id, *result) : protocol::make_error(r.id, refusal.code, refusal.message);
    }

    static json ca_json(const floserver::core::CaInfo& ca) {
        namespace core = floserver::core;
        const char* trust = "unsupported";
        switch (core::ca_trust_state(ca.der)) {
            case core::TrustState::Trusted:
                trust = "yes";
                break;
            case core::TrustState::NotTrusted:
                trust = "no";
                break;
            case core::TrustState::Unsupported:
                break;
        }
        return {{"common_name", ca.common_name},
                {"fingerprint", ca.fingerprint},
                {"not_after", ca.not_after.time_since_epoch().count()},
                // The CA is never replaced on its own (the user trusted it); the
                // window warns ahead and `flo untrust` + `flo trust` replace it.
                {"expires_soon", ca.not_after - std::chrono::system_clock::now() < core::kRenewBefore},
                {"path", core::path_to_utf8(ca.certificate)},
                {"der", core::to_base64(ca.der)},
                {"trusted", trust}};
    }

    // The reply to one certs.* request. Trusting the CA is the caller's job
    // (Windows shows a prompt for it), so the service only makes and removes.
    [[nodiscard]] std::string cert_request(const protocol::Request& r) const {
        if (!certs) {
            return protocol::make_error(r.id, "no_data_folder",
                                        "FloServer can't find a folder to keep certificates in (LOCALAPPDATA or HOME)");
        }
        std::string error;
        if (r.method == "certs.status") {
            const auto ca = certs->load_ca(error);
            if (!error.empty()) {
                return protocol::make_error(r.id, "ca_damaged", error);
            }
            return protocol::make_result(r.id, {{"ca", ca ? ca_json(*ca) : json(nullptr)}});
        }
        if (r.method == "certs.ensure_ca") {
            const auto ca = certs->ensure_ca(error);
            return ca ? protocol::make_result(r.id, {{"ca", ca_json(*ca)}})
                      : protocol::make_error(r.id, "ca_failed", error);
        }
        // certs.remove: sites go back to plain http.
        if (!certs->remove_all(error)) {
            return protocol::make_error(r.id, "remove_failed", error);
        }
        if (web) {
            (void)web->reload();
        }
        return protocol::make_result(r.id, json::object());
    }

    // Settings > Ports & HTTPS (web_settings.h): web.settings.get, once when
    // the section opens; web.settings.set {"ports"?, "http_port"?,
    // "https_port"?, "https"?, "shared_https"?}. Both reply with the
    // settings, the ports in use, the ports asked for that another program
    // holds (and which program), and the CA as certs.status says it, with
    // "viewer": its .crt for Windows' certificate viewer.
    [[nodiscard]] std::string web_settings_request(const protocol::Request& r) const {
        if (!web_settings) {
            return protocol::make_error(r.id, "no_data_folder",
                                        "FloServer can't find a folder to keep its settings in (LOCALAPPDATA or HOME)");
        }
        floserver::core::ServiceRefusal refusal;
        const auto result = r.method == "web.settings.get"
                                ? web_settings->get(refusal)
                                : web_settings->set(r.params.is_object() ? r.params : json::object(), refusal);
        return result ? protocol::make_result(r.id, *result) : protocol::make_error(r.id, refusal.code, refusal.message);
    }

    // Settings > Apache (apache_settings.h): apache.get, once when the
    // section opens (the install's modules folder is read then);
    // apache.set {"version"?, "modules"?} with the same reply and
    // "restarting"; apache.custom_conf / apache.final_conf -> {"path"}.
    [[nodiscard]] std::string apache_settings_request(const protocol::Request& r) const {
        if (!apache_settings) {
            return protocol::make_error(r.id, "no_data_folder",
                                        "FloServer can't find a folder to keep its settings in (LOCALAPPDATA or HOME)");
        }
        floserver::core::ServiceRefusal refusal;
        if (r.method == "apache.custom_conf" || r.method == "apache.final_conf") {
            const auto path = r.method == "apache.custom_conf" ? apache_settings->custom_conf(refusal)
                                                               : apache_settings->final_conf(refusal);
            return path ? protocol::make_result(r.id, {{"path", floserver::core::path_to_utf8(*path)}})
                        : protocol::make_error(r.id, refusal.code, refusal.message);
        }
        const auto result = r.method == "apache.get"
                                ? apache_settings->get(refusal)
                                : apache_settings->set(r.params.is_object() ? r.params : json::object(), refusal);
        return result ? protocol::make_result(r.id, *result) : protocol::make_error(r.id, refusal.code, refusal.message);
    }

    // The CA for Settings > Ports & HTTPS: certs.status's "ca" and its .crt,
    // {"error"} when it's damaged, or null when there's none yet.
    [[nodiscard]] json ca_for_settings() const {
        if (!certs) {
            return nullptr;
        }
        std::string error;
        const auto ca = certs->load_ca(error);
        if (!ca) {
            return error.empty() ? json(nullptr) : json{{"error", error}};
        }
        json out = ca_json(*ca);
        if (const auto viewer = certs->ca_viewer_file(error)) {
            out["viewer"] = floserver::core::path_to_utf8(*viewer);
        }
        return out;
    }

    // The MariaDB and MySQL servers phpMyAdmin offers: every installed
    // series' (asleep ones wake on phpMyAdmin's connection).
    [[nodiscard]] std::vector<floserver::core::PhpMyAdminServer> phpmyadmin_servers() const {
        std::vector<floserver::core::PhpMyAdminServer> out;
        if (!databases) {
            return out;
        }
        const json status = databases->status();
        if (!status.contains("servers") || !status.at("servers").is_array()) {
            return out;
        }
        for (const json& s : status.at("servers")) {
            if (s.is_object() && s.contains("series") && s.at("series").is_string() && s.contains("port") &&
                s.at("port").is_number_unsigned() && s.at("port").get<std::uint64_t>() < 65536) {
                out.push_back({s.at("series").get<std::string>(),
                               static_cast<floserver::core::Port>(s.at("port").get<std::uint64_t>()),
                               s.contains("family") && s.at("family").is_string()
                                   ? s.at("family").get<std::string>()
                                   : std::string(floserver::core::kMariaDbFamily)});
            }
        }
        return out;
    }

    // phpmyadmin.login {"series": "11.4", "family"?: "mysql"} (as root) or {"project": "shop"}
    // (the project's own user, its database only), "lang"?: the window's
    // language -> {"url"}: a one-click login link that works once, for 60 s.
    // The login waits in a private file; nothing secret is in the link.
    [[nodiscard]] std::string phpmyadmin_request(const protocol::Request& r) const {
        namespace core = floserver::core;
        if (!web || !databases || !phpmyadmin || !data) {
            return protocol::make_error(r.id, "no_data_folder",
                                        "FloServer can't find a folder to keep its settings in (LOCALAPPDATA or HOME)");
        }
        // A PostgreSQL project: phpMyAdmin can't open it, and nothing is started to find that out.
        if (const std::string project = string_param(r.params, "project"); !project.empty() && projects) {
            core::ServiceRefusal ignored;
            if (const auto list = projects->list(ignored)) {
                for (const json& p : list->value("projects", json::array())) {
                    if (p.value("name", std::string()) != project || !p.contains("path") || !p.at("path").is_string()) {
                        continue;
                    }
                    const auto dir = core::path_from_utf8(p.at("path").get<std::string>());
                    const auto parsed = core::read_project_config_file(core::Project{project, dir, true, false, {}});
                    if (parsed.config && parsed.config->database &&
                        !core::mysql_protocol_family(parsed.config->database->family)) {
                        return protocol::make_error(r.id, "not_mysql", core::phpmyadmin_not_mysql_message());
                    }
                }
            }
        }
        const json status = web->status();
        const json pma = status.contains("phpmyadmin") ? status.at("phpmyadmin") : json();
        if (!pma.is_object()) {
            return protocol::make_error(r.id, "not_installed",
                                        "phpMyAdmin isn't installed; download it in Settings → Runtimes");
        }
        const std::string address =
            pma.contains("address") && pma.at("address").is_string() ? pma.at("address").get<std::string>() : "";
        if (address.empty()) {
            if (pma.contains("missing") && pma.at("missing").is_array() && !pma.at("missing").empty() &&
                pma.at("missing").front().is_string()) {
                const std::string missing = pma.at("missing").front().get<std::string>();
                const std::string name = missing == "php" ? std::string("PHP") : missing;
                return protocol::make_error(r.id, "not_served",
                                            "phpMyAdmin needs " + name + ", which isn't installed: download " + name +
                                                " in Settings → Runtimes");
            }
            const std::string why = pma.contains("problem") && pma.at("problem").is_string()
                                        ? pma.at("problem").get<std::string>()
                                        : std::string("it isn't being served yet; try again in a few seconds");
            return protocol::make_error(r.id, "not_served", "phpMyAdmin can't be opened: " + why);
        }
        core::PhpMyAdminLoginRequest ask;
        ask.series = string_param(r.params, "series");
        ask.family = string_param(r.params, "family");
        ask.project = string_param(r.params, "project");
        ask.lang = string_param(r.params, "lang");
        // This may wait for MariaDB to start: the window asks on a connection
        // of its own, and each client has its own thread here.
        core::ServiceRefusal refusal;
        const auto url = core::phpmyadmin_login(*databases, *phpmyadmin, *data, address, ask, refusal);
        if (!url) {
            return protocol::make_error(r.id, refusal.code, refusal.message);
        }
        return protocol::make_result(r.id, {{"url", *url}});
    }

    // adminer.login {"project"} | {"series"} (D35): a one-click link into
    // Adminer for a PostgreSQL project (its own login) or server (as postgres).
    [[nodiscard]] std::string adminer_request(const protocol::Request& r) const {
        namespace core = floserver::core;
        if (!web || !databases || !data) {
            return protocol::make_error(r.id, "no_data_folder",
                                        "FloServer can't find a folder to keep its settings in (LOCALAPPDATA or HOME)");
        }
        // A MariaDB or MySQL project: phpMyAdmin is its tool, and nothing is started to find that out.
        if (const std::string project = string_param(r.params, "project"); !project.empty() && projects) {
            core::ServiceRefusal ignored;
            if (const auto list = projects->list(ignored)) {
                for (const json& p : list->value("projects", json::array())) {
                    if (p.value("name", std::string()) != project || !p.contains("path") || !p.at("path").is_string()) {
                        continue;
                    }
                    const auto dir = core::path_from_utf8(p.at("path").get<std::string>());
                    const auto parsed = core::read_project_config_file(core::Project{project, dir, true, false, {}});
                    if (parsed.config && parsed.config->database &&
                        parsed.config->database->family != core::kPostgreSqlFamily) {
                        return protocol::make_error(r.id, "not_postgresql", core::adminer_not_postgresql_message());
                    }
                }
            }
        }
        const json status = web->status();
        const json adm = status.contains("adminer") ? status.at("adminer") : json();
        if (!adm.is_object()) {
            return protocol::make_error(r.id, "not_installed", "Adminer isn't installed; download it in Settings → Runtimes");
        }
        const std::string address =
            adm.contains("address") && adm.at("address").is_string() ? adm.at("address").get<std::string>() : "";
        if (address.empty()) {
            if (adm.contains("missing") && adm.at("missing").is_array() && !adm.at("missing").empty() &&
                adm.at("missing").front().is_string()) {
                const std::string missing = adm.at("missing").front().get<std::string>();
                const std::string name = missing == "php" ? std::string("PHP") : missing;
                return protocol::make_error(r.id, "not_served",
                                            "Adminer needs " + name + ", which isn't installed: download " + name +
                                                " in Settings → Runtimes");
            }
            const std::string why = adm.contains("problem") && adm.at("problem").is_string()
                                        ? adm.at("problem").get<std::string>()
                                        : std::string("it isn't being served yet; try again in a few seconds");
            return protocol::make_error(r.id, "not_served", "Adminer can't be opened: " + why);
        }
        core::AdminerLoginRequest ask;
        ask.series = string_param(r.params, "series");
        ask.project = string_param(r.params, "project");
        ask.lang = string_param(r.params, "lang");
        // This may wait for PostgreSQL to start: each client has its own thread here.
        core::ServiceRefusal refusal;
        const auto url = core::adminer_login(*databases, *data, address, ask, refusal);
        if (!url) {
            return protocol::make_error(r.id, refusal.code, refusal.message);
        }
        return protocol::make_result(r.id, {{"url", *url}});
    }

    // web.status, web.reload: what runs, or bring it in line now (after
    // `flo trust`, say).
    [[nodiscard]] std::string web_request(const protocol::Request& r) const {
        if (!web) {
            return protocol::make_error(r.id, "no_data_folder",
                                        "FloServer can't find a folder to keep its settings in (LOCALAPPDATA or HOME)");
        }
        return protocol::make_result(r.id, r.method == "web.reload" ? web->reload() : web->status());
    }

    // databases.list: the servers; databases.login {"name"}: a project's
    // database login (made the first time) and its .env lines.
    [[nodiscard]] std::string database_request(const protocol::Request& r) const {
        namespace core = floserver::core;
        if (!databases) {
            return protocol::make_error(r.id, "no_data_folder",
                                        "FloServer can't find a folder to keep its settings in (LOCALAPPDATA or HOME)");
        }
        if (r.method == "databases.list") {
            return protocol::make_result(r.id, databases->status());
        }
        if (r.method == "shared.login") {
            // Shared sites' database login (D19): user www, databases www and www_*.
            core::ServiceRefusal refusal;
            const auto login = databases->shared_login(refusal);
            if (!login) {
                return protocol::make_error(r.id, refusal.code, refusal.message);
            }
            return protocol::make_result(r.id, {{"host", "127.0.0.1"},
                                                {"port", login->port},
                                                {"database", login->database},
                                                {"user", login->user},
                                                {"password", login->password},
                                                {"prefix", std::string(core::kSharedDatabasePrefix)}});
        }
        const std::string name = string_param(r.params, "name");
        core::ServiceRefusal refusal;
        const auto login = databases->project_login(name, refusal);
        if (!login) {
            return protocol::make_error(r.id, refusal.code, refusal.message);
        }
        json result = {{"host", "127.0.0.1"},
                       {"port", login->port},
                       {"database", login->database},
                       {"user", login->user},
                       {"password", login->password}};
        if (const auto list = projects->list(refusal)) {
            for (const json& p : list->value("projects", json::array())) {
                if (p.value("name", std::string()) == name && p.contains("path")) {
                    const auto dir = core::path_from_utf8(p["path"].get<std::string>());
                    const bool laravel = core::env_style(dir) == core::EnvStyle::Laravel;
                    json env = json::array();
                    for (const auto& [key, value] : core::env_values(laravel ? core::EnvStyle::Laravel : core::EnvStyle::FloCms, *login)) {
                        env.push_back({key, value});
                    }
                    // Python projects also get the database as one URL (D17).
                    const auto parsed = core::read_project_config_file(core::Project{name, dir, true, false, {}});
                    if (parsed.config && parsed.config->python) {
                        std::error_code ec;
                        env.push_back({"DATABASE_URL",
                                       core::database_url(*login, std::filesystem::is_regular_file(dir / "manage.py", ec))});
                    }
                    // And Mailpit's address when it's installed (D27).
                    for (const auto& [key, value] : mail_env_lines(dir, parsed.config && parsed.config->python)) {
                        env.push_back({key, value});
                    }
                    // And Redis when the project has it on (D30).
                    // (No floserver.json to read: the defaults, Redis off.)
                    for (const auto& [key, value] :
                         redis_env_lines(name, parsed.config.value_or(core::ProjectConfig{}))) {
                        env.push_back({key, value});
                    }
                    result["env_style"] = laravel ? "laravel" : "flocms";
                    result["env"] = env;
                    result["env_file"] = core::path_to_utf8(dir / ".env");
                }
            }
        }
        return protocol::make_result(r.id, result);
    }

    // The .env lines for Mailpit (D27) in a project's folder: none when
    // Mailpit isn't installed or the project is a FloCMS one.
    [[nodiscard]] std::vector<std::pair<std::string, std::string>> mail_env_lines(const std::filesystem::path& dir,
                                                                                 bool python) const {
        namespace core = floserver::core;
        const auto port = mail ? mail->smtp_port() : std::nullopt;
        if (!port) {
            return {};
        }
        return core::mail_env_values(core::mail_env_kind(dir, python), *port);
    }

    // The inbox's address: where nginx serves it (`served`), else where it
    // will be with the web ports and HTTPS as they are now.
    [[nodiscard]] std::string inbox_address(bool& served) const {
        json missing;
        return inbox_address(served, missing);
    }

    // `missing`: what the inbox waits for (["nginx"]), from the same web status.
    [[nodiscard]] std::string inbox_address(bool& served, json& missing) const {
        namespace core = floserver::core;
        const json status = web ? web->status() : json::object();
        const json inbox = status.contains("mail") ? status.at("mail") : json();
        missing = inbox.is_object() && inbox.contains("missing") && inbox.at("missing").is_array() ? inbox.at("missing")
                                                                                                  : json();
        std::string address = inbox.is_object() ? inbox.value("address", std::string()) : std::string();
        served = !address.empty();
        if (address.empty()) {
            const json nginx = status.value("nginx", json::object());
            core::WebPorts ports{80, 443, false};
            if (nginx.contains("http_port") && nginx.at("http_port").is_number_unsigned()) {
                ports.http = nginx.at("http_port").get<core::Port>();
            }
            if (nginx.contains("https_port") && nginx.at("https_port").is_number_unsigned()) {
                ports.https = nginx.at("https_port").get<core::Port>();
            }
            address = core::site_address(std::string(core::kMailHostName), ports, nginx.value("tls", false));
        }
        return address;
    }

    // Redis's .env lines (D30) for a project with "redis": true while Garnet
    // (Valkey off Windows, D39) is installed: phpredis when the project's
    // PHP has it, else predis.
    [[nodiscard]] std::vector<std::pair<std::string, std::string>> redis_env_lines(
        const std::string& name, const floserver::core::ProjectConfig& config) const {
        namespace core = floserver::core;
        if (!config.redis || !redis || !data) {
            return {};
        }
        const auto port = redis->port();
        std::string why;
        const auto password = port ? redis->password(why) : std::nullopt;
        if (!port || !password) {
            return {};
        }
        const auto installed = core::list_installed(core::runtimes_dir(*data));
        const core::InstalledRuntime* php = core::best_installed(installed, "php", config.php.value_or(""));
        const bool phpredis = php != nullptr && !core::php_redis_extension(installed, php->version).empty();
        return core::redis_env_values(*port, *password, name, phpredis);
    }

    // Redis (D30), protocol.h:
    //   redis.status {projects?} -> RedisService::status() with "phpredis" (the PHP
    //     series it's installed for) and, when asked, "projects" (those with Redis on);
    //   redis.set {keep_running?, memory_mb?} -> {"ok": true};
    //   redis.flush -> {"ok": true}; redis.password -> {"password"} (Settings' Copy).
    [[nodiscard]] std::string redis_request(const protocol::Request& r) const {
        namespace core = floserver::core;
        if (!redis || !projects || !data) {
            return protocol::make_error(r.id, "no_data_folder",
                                        "FloServer can't find a folder to keep its settings in (LOCALAPPDATA or HOME)");
        }
        core::ServiceRefusal refusal;
        if (r.method == "redis.status") {
            json out = redis->status();
            // Only when asked: it reads every project's floserver.json (Settings
            // asks once; the window's 2 s poll doesn't).
            if (bool_param(r.params, "projects").value_or(false)) {
                json names = json::array();
                if (const auto config = projects->config(refusal)) {
                    for (const core::Project& p : config->projects) {
                        const auto parsed = core::read_project_config_file(p);
                        if (parsed.config && parsed.config->redis) {
                            names.push_back(p.name);
                        }
                    }
                }
                out["projects"] = std::move(names);
            }
            json series = json::array();
            for (const core::InstalledRuntime& i : core::list_installed(core::runtimes_dir(*data))) {
                if (i.name == core::kPhpRedisRuntime) {
                    if (const auto s = core::php_redis_series_of_variant(i.variant)) {
                        series.push_back(*s);
                    }
                }
            }
            out["phpredis"] = std::move(series);
            return protocol::make_result(r.id, out);
        }
        if (r.method == "redis.set") {
            return redis->set(r.params.is_object() ? r.params : json::object(), refusal)
                       ? protocol::make_result(r.id, {{"ok", true}})
                       : protocol::make_error(r.id, refusal.code, refusal.message);
        }
        if (r.method == "redis.password") {
            if (!redis->port()) {
                const std::string runtime(core::redis_server_runtime(core::kDefaultRedisServer));
                return protocol::make_error(r.id, "not_installed",
                                            "Redis (" + std::string(core::redis_server_name(core::kDefaultRedisServer)) +
                                                ") isn't installed: download it in Settings → Runtimes (or: flo install " +
                                                runtime + ")");
            }
            std::string why;
            const auto password = redis->password(why);
            return password ? protocol::make_result(r.id, {{"password", *password}})
                            : protocol::make_error(r.id, "redis_failed", why);
        }
        // redis.flush: may wait for Garnet to start; each client has its own thread here.
        return redis->flush(refusal) ? protocol::make_result(r.id, {{"ok", true}})
                                     : protocol::make_error(r.id, refusal.code, refusal.message);
    }

    // Mailpit (D27), protocol.h:
    //   mail.status -> MailService::status() with "inbox_url", "inbox_served" and "inbox_missing"? from the web service;
    //   mail.set {php?, notices?, keep_running?, max?} -> {"ok": true};
    //   mail.test {to?} -> {"ok": true}; mail.clear -> {"ok": true};
    //   mail.env {name} -> {"env": [[key, value]...], "env_file"}: a project's mail lines alone
    //     (flo env, for a project without a database).
    [[nodiscard]] std::string mail_request(const protocol::Request& r) const {
        namespace core = floserver::core;
        if (!mail) {
            return protocol::make_error(r.id, "no_data_folder",
                                        "FloServer can't find a folder to keep its settings in (LOCALAPPDATA or HOME)");
        }
        core::ServiceRefusal refusal;
        if (r.method == "mail.status") {
            json out = mail->status();
            bool served = false;
            json missing;
            out["inbox_url"] = inbox_address(served, missing);
            out["inbox_served"] = served;
            // What the inbox waits for (["nginx"]): the window and flo mail say why.
            if (!served && missing.is_array() && !missing.empty()) {
                out["inbox_missing"] = std::move(missing);
            }
            return protocol::make_result(r.id, out);
        }
        if (r.method == "mail.recent") {
            // flo mcp's recent_mail (D32): read-only, newest first.
            int limit = 10;
            if (r.params.contains("limit")) {
                if (!r.params["limit"].is_number_integer()) {
                    return protocol::make_error(r.id, "bad_params", "limit is a whole number from 1 to 20");
                }
                limit = static_cast<int>(std::clamp<std::int64_t>(r.params["limit"].get<std::int64_t>(), 1,
                                                                  core::kMailRecentLimit));
            }
            auto out = mail->recent(limit, refusal);
            if (!out) {
                return protocol::make_error(r.id, refusal.code, refusal.message);
            }
            bool served = false;
            (*out)["inbox_url"] = inbox_address(served);
            return protocol::make_result(r.id, *out);
        }
        if (r.method == "mail.set") {
            if (!mail->set(r.params.is_object() ? r.params : json::object(), refusal)) {
                return protocol::make_error(r.id, refusal.code, refusal.message);
            }
            if (web) {
                (void)web->reload();  // PHP's php.ini when "php" changed
            }
            return protocol::make_result(r.id, {{"ok", true}});
        }
        if (r.method == "mail.test") {
            // May wait for Mailpit to start: each client has its own thread here.
            return mail->send_test(string_param(r.params, "to"), refusal)
                       ? protocol::make_result(r.id, {{"ok", true}})
                       : protocol::make_error(r.id, refusal.code, refusal.message);
        }
        if (r.method == "mail.clear") {
            return mail->clear(refusal) ? protocol::make_result(r.id, {{"ok", true}})
                                        : protocol::make_error(r.id, refusal.code, refusal.message);
        }
        // mail.env
        if (!projects) {
            return protocol::make_error(r.id, "no_data_folder", "FloServer can't find its data folder");
        }
        const bool redis_installed = redis && redis->port();
        if (!mail->smtp_port() && !redis_installed) {
            return protocol::make_error(r.id, "not_installed",
                                        "Mailpit isn't installed: download it in Settings → Runtimes (or: flo install mailpit)");
        }
        const std::string name = string_param(r.params, "name");
        const auto config = projects->config(refusal);
        if (!config) {
            return protocol::make_error(r.id, refusal.code, refusal.message);
        }
        const core::Project* p = core::find_project(*config, name);
        if (p == nullptr) {
            return protocol::make_error(r.id, "unknown_project", "there's no project called " + name);
        }
        const auto parsed = core::read_project_config_file(*p);
        json env = json::array();
        for (const auto& [key, value] : mail_env_lines(p->dir, parsed.config && parsed.config->python)) {
            env.push_back({key, value});
        }
        for (const auto& [key, value] : redis_env_lines(name, parsed.config.value_or(core::ProjectConfig{}))) {
            env.push_back({key, value});  // D30
        }
        return protocol::make_result(r.id, {{"env", env}, {"env_file", core::path_to_utf8(p->dir / ".env")}});
    }

    // Settings → Database, per series ("11.4", PostgreSQL's "18") and family
    // ("family": "mariadb" when left out, "mysql" since D28, "postgresql" since
    // D29; every method below takes it):
    //   database.get {series}: ProjectService::database_get() with "server"
    //     and "databases" from DatabaseService::series_status();
    //   database.set {series, ini?, port?, keep_running?}: the same reply, and
    //     "restarting": true when the server restarts for the new my.ini;
    //   database.server {series, action: start|stop|restart} -> series_status();
    //   database.custom_ini / database.final_ini {series} -> {"path"};
    //   database.root {series} -> {"password"}; database.root_set {series, password} -> {}.
    [[nodiscard]] std::string database_settings_request(const protocol::Request& r) const {
        namespace core = floserver::core;
        if (!projects || !databases) {
            return protocol::make_error(r.id, "no_data_folder",
                                        "FloServer can't find a folder to keep its settings in (LOCALAPPDATA or HOME)");
        }
        core::ServiceRefusal refusal;
        const std::string text = string_param(r.params, "series");
        std::string family;
        if (!core::request_database_family(string_param(r.params, "family"), family)) {
            return protocol::make_error(r.id, "bad_params", R"("family" is "mariadb", "mysql" or "postgresql")");
        }
        const auto series = core::mariadb_request_series(text, family);
        if (!series) {
            return protocol::make_error(r.id, "bad_params", "\"" + text + "\" isn't a " +
                                                                core::database_family_title(family) +
                                                                " series such as " +
                                                                std::string(core::database_series_example(family)));
        }
        const auto with_status = [&](json reply) {
            json status = databases->series_status(*series, family);
            reply["server"] = status["server"];
            reply["databases"] = status["databases"];
            return reply;
        };
        if (r.method == "database.custom_ini" || r.method == "database.final_ini") {
            const auto path = r.method == "database.custom_ini" ? projects->database_custom_ini(*series, refusal, family)
                                                                : databases->final_ini(*series, refusal, family);
            return path ? protocol::make_result(r.id, {{"path", core::path_to_utf8(*path)}})
                        : protocol::make_error(r.id, refusal.code, refusal.message);
        }
        if (r.method == "database.root") {
            const auto password = databases->root_password(*series, refusal, family);
            return password ? protocol::make_result(r.id, {{"password", *password}})
                            : protocol::make_error(r.id, refusal.code, refusal.message);
        }
        if (r.method == "database.root_set") {
            return databases->set_root_password(*series, string_param(r.params, "password"), refusal, family)
                       ? protocol::make_result(r.id, json::object())
                       : protocol::make_error(r.id, refusal.code, refusal.message);
        }
        if (r.method == "database.server") {
            return databases->server_action(*series, string_param(r.params, "action"), refusal, family)
                       ? protocol::make_result(r.id, databases->series_status(*series, family))
                       : protocol::make_error(r.id, refusal.code, refusal.message);
        }
        if (r.method == "database.get") {
            const auto result = projects->database_get(*series, refusal, family);
            return result ? protocol::make_result(r.id, with_status(*result))
                          : protocol::make_error(r.id, refusal.code, refusal.message);
        }
        // database.set
        const json none;
        const json params = r.params.is_object() ? r.params : json::object();
        const json port = params.contains("port") ? params.at("port") : json();
        const json keep = params.contains("keep_running") ? params.at("keep_running") : json();
        bool changed_ini = false;
        auto result = projects->database_set(*series, params.value("ini", none), params.contains("port") ? &port : nullptr,
                                             params.contains("keep_running") ? &keep : nullptr, changed_ini, refusal,
                                             family);
        if (!result) {
            return protocol::make_error(r.id, refusal.code, refusal.message);
        }
        (void)databases->reload();  // a new port or "keep running" now
        (*result)["restarting"] = changed_ini && databases->restart_if_running(*series, family);
        return protocol::make_result(r.id, with_status(*result));
    }

    // templates.list; projects.create {"template", "name", "parent", "versions"?};
    // create.get / create.cancel {"id"} (D9).
    [[nodiscard]] std::string template_request(const protocol::Request& r) const {
        namespace core = floserver::core;
        if (!templates || !runtimes) {
            return protocol::make_error(r.id, "no_data_folder",
                                        "FloServer can't find a folder to keep its settings in (LOCALAPPDATA or HOME)");
        }
        if (r.method == "templates.list") {
            std::string error;
            const auto list = runtimes->templates(error);
            if (!list) {
                return protocol::make_error(r.id, "no_list", error);
            }
            json out = json::array();
            for (const core::ProjectTemplate& t : *list) {
                out.push_back(core::template_summary(t));
            }
            return protocol::make_result(r.id, {{"templates", std::move(out)}});
        }
        if (r.method == "projects.create") {
            core::CreateRequest request;
            request.template_id = string_param(r.params, "template");
            request.name = string_param(r.params, "name");
            request.parent = core::path_from_utf8(string_param(r.params, "parent"));
            if (r.params.contains("versions") && r.params["versions"].is_object()) {
                for (const auto& [key, value] : r.params["versions"].items()) {
                    if (value.is_string()) {
                        request.versions[key] = value.get<std::string>();
                    } else if (value.is_null()) {
                        request.versions[key] = std::nullopt;
                    } else {
                        return protocol::make_error(r.id, "bad_params", "a version is a string, or null to leave it out");
                    }
                }
            }
            core::ServiceRefusal refusal;
            const auto id = templates->create(request, refusal);
            return id ? protocol::make_result(r.id, {{"job", *id}})
                      : protocol::make_error(r.id, refusal.code, refusal.message);
        }
        const auto id = job_id(r.params);
        if (!id) {
            return protocol::make_error(r.id, "bad_params", "a job id is needed");
        }
        if (r.method == "create.get") {
            const auto job = templates->job(*id);
            return job ? protocol::make_result(r.id, *job)
                       : protocol::make_error(r.id, "unknown_job", "there's no job " + std::to_string(*id));
        }
        return protocol::make_result(r.id, {{"cancelled", templates->cancel(*id)}});
    }

    // Settings → Folders (data_folder.h). folders.get: where projects are
    // made, the data folder and how much it holds (walked now, for this
    // request only, and given up after a few seconds); folders.set
    // {"projects_dir": "..." | null}; folders.clean {"what": "logs" | "leftovers"},
    // answered with {"what", "freed", "done", "skipped": count (older windows),
    // "skipped_items": [{"path" (in the data folder), "why" (code), "reason",
    // "inside"? ("project:<name>", "projects", "www": for "protected")}]}.
    // Every reply ends with what the clean-ups would free now:
    //   {"logs_bytes", "leftovers_bytes", "installing": bool (an install or a
    //    New project is running: its downloads and work folder are left alone)}
    [[nodiscard]] std::string folders_request(const protocol::Request& r) const {
        namespace core = floserver::core;
        if (!projects || !data) {
            return protocol::make_error(r.id, "no_data_folder",
                                        "FloServer can't find a folder to keep its settings in (LOCALAPPDATA or HOME)");
        }
        core::ServiceRefusal refusal;
        if (r.method == "folders.set") {
            if (!r.params.is_object() || !r.params.contains("projects_dir") ||
                !(r.params.at("projects_dir").is_string() || r.params.at("projects_dir").is_null())) {
                return protocol::make_error(r.id, "bad_params", R"("projects_dir" is a folder, or null for the default)");
            }
            const json& value = r.params.at("projects_dir");
            const std::optional<std::filesystem::path> dir =
                value.is_string() ? std::optional(core::path_from_utf8(value.get<std::string>())) : std::nullopt;
            const auto result = projects->set_projects_folder(dir, refusal);
            return result ? protocol::make_result(r.id, *result) : protocol::make_error(r.id, refusal.code, refusal.message);
        }
        // What the clean-ups never touch, should one lie in their places
        // (only by hand): every project's folder, the projects folder, the www folder.
        // Each is compared as given and in its real names (data_folder.h), and
        // named, so a skip can say which it lies inside.
        core::CleanOptions options;
        const auto guard = [&options](const std::filesystem::path& dir, std::string kind) {
            options.protected_dirs.push_back(dir);
            options.protected_kinds.push_back(std::move(kind));
        };
        if (const auto config = projects->config(refusal)) {
            for (const core::Project& p : config->projects) {
                guard(p.dir, "project:" + p.name);
            }
            if (const auto dir = config->projects_dir ? config->projects_dir : core::default_projects_dir()) {
                guard(*dir, "projects");
            }
            std::string ignored;
            if (const auto shared = core::read_shared_config(*config, ignored)) {
                if (const auto www = core::shared_dir(*shared)) {
                    guard(*www, "www");
                }
            } else {
                // "shared" can't be read: still keep its folder, as far as it
                // can be told, and the default one.
                const json& raw = config->other.is_object() ? config->other.value("shared", json::object()) : json();
                if (raw.is_object() && raw.contains("dir") && raw.at("dir").is_string()) {
                    guard(core::path_from_utf8(raw.at("dir").get<std::string>()), "www");
                }
                if (const auto www = core::default_shared_dir()) {
                    guard(*www, "www");
                }
            }
        } else {
            // Without config.json the projects aren't known: nothing is cleaned.
            return protocol::make_error(r.id, refusal.code, refusal.message);
        }
        // One clean-up (or size walk) at a time, all of it within one deadline.
        const std::lock_guard lock(folders_mutex);
        const auto deadline = Clock::now() + kFolderWalkTime;
        json out = json::object();
        if (r.method == "folders.clean") {
            const std::string what = string_param(r.params, "what");
            core::CleanResult done;
            std::vector<core::CleanSkip> places;  // places that couldn't be gone into (a link, a protected folder)
            if (what == "logs") {
                done = core::empty_logs(*data, core::log_files(*data, options, &places), options);
            } else if (what == "leftovers") {
                // Installs, removals and New project are held off while the
                // leftovers are listed and deleted, and the clean-up leaves
                // alone what one of them was already doing: checked and held
                // under each service's own lock, so nothing starts in between.
                const CleanupGate gate(runtimes.get(), templates.get());
                done = core::remove_leftovers(
                    *data, core::leftovers(*data, !gate.runtimes, !gate.templates, deadline, options, &places), options);
            } else {
                return protocol::make_error(r.id, "bad_params", R"("what" is "logs" or "leftovers")");
            }
            for (core::CleanSkip& s : places) {
                if (std::ranges::none_of(done.skipped_items, [&](const core::CleanSkip& d) { return d.path == s.path; })) {
                    done.skipped_items.push_back(std::move(s));
                }
            }
            json skipped = json::array();
            for (const core::CleanSkip& s : done.skipped_items) {
                json item = {{"path", s.path}, {"why", s.why}, {"reason", s.reason}};
                if (!s.inside.empty()) {
                    item["inside"] = s.inside;  // "project:shop", "projects", "www"
                }
                skipped.push_back(std::move(item));
            }
            out = {{"what", what},
                   {"freed", done.freed},
                   {"done", done.done},
                   {"skipped", done.skipped_items.size()},
                   {"skipped_items", std::move(skipped)}};
        } else {
            auto folder = projects->projects_folder(refusal);
            if (!folder) {
                return protocol::make_error(r.id, refusal.code, refusal.message);
            }
            out = std::move(*folder);
            out["data_dir"] = core::path_to_utf8(*data);
            const core::DiskUsage usage = core::disk_usage(*data, deadline);
            out["data_bytes"] = usage.bytes;
            out["data_complete"] = usage.complete;
        }
        // Only counted here (nothing is deleted), so a plain look at who's busy will do.
        const bool runtimes_busy = runtimes && runtimes->busy();
        const bool templates_busy = templates && templates->busy();
        out["logs_bytes"] = core::total_bytes(core::log_files(*data, options));
        out["leftovers_bytes"] =
            core::total_bytes(core::leftovers(*data, runtimes_busy, templates_busy, deadline, options));
        out["installing"] = runtimes_busy || templates_busy;
        return protocol::make_result(r.id, out);
    }
    mutable std::mutex folders_mutex;

    // A registered project as the backup jobs see it.
    [[nodiscard]] std::optional<floserver::core::BackupProject> backup_project(const std::string& name,
                                                                              std::string& error) const {
        namespace core = floserver::core;
        core::ServiceRefusal refusal;
        const auto config = projects ? projects->config(refusal) : std::nullopt;
        if (!config) {
            error = refusal.message;
            return std::nullopt;
        }
        const core::Project* p = core::find_project(*config, name);
        if (p == nullptr) {
            error = "there's no project called " + name;
            return std::nullopt;
        }
        const core::ConfigResult parsed = core::read_project_config_file(*p);
        return core::BackupProject{p->name, p->dir, p->on, parsed.config && parsed.config->database,
                                   core::project_database_name(*p)};
    }

    // Backups (D22, backup_service.h):
    //   backup.plan {name} -> {"name", "path", "bytes" (the whole folder),
    //     "complete" (false: the count stopped early), "folders": [{"name",
    //     "bytes", "tool"}] (those it can leave out), "database": {"name",
    //     "bytes"} or null, "default_file" (Documents/FloServer Backups/...)}
    //   backup.start {name, to?, database?: bool, leave_out?: [...]} -> {"job"}
    //   backup.inspect {file} -> floserver-backup.json's description, "path",
    //     "bytes", and for a new project from it: "new_name", "new_folder"
    //   backup.restore {name, file, files?, database?, install?} -> {"job"}
    //   projects.from_backup {file, name?, install?} -> {"job", "name", "folder"}
    //   backup.get / backup.cancel {id}: as jobs.get and jobs.cancel
    [[nodiscard]] std::string backup_request(const protocol::Request& r) const {
        namespace core = floserver::core;
        if (!backups || !projects || !data) {
            return protocol::make_error(r.id, "no_data_folder",
                                        "FloServer can't find a folder to keep its settings in (LOCALAPPDATA or HOME)");
        }
        core::ServiceRefusal refusal;
        std::string error;
        const std::string name = string_param(r.params, "name");
        const auto bad_bool = [&r](const char* key) {
            return r.params.contains(key) && !r.params.at(key).is_boolean();
        };
        for (const char* key : {"database", "files", "install"}) {
            if (bad_bool(key)) {
                return protocol::make_error(r.id, "bad_params", std::string(key) + " is true or false");
            }
        }
        if (r.method == "backup.get" || r.method == "backup.cancel") {
            const auto id = job_id(r.params);
            if (!id) {
                return protocol::make_error(r.id, "bad_params", "a job id is needed");
            }
            if (r.method == "backup.get") {
                const auto job = backups->job(*id);
                return job ? protocol::make_result(r.id, *job)
                           : protocol::make_error(r.id, "unknown_job", "there's no job " + std::to_string(*id));
            }
            return protocol::make_result(r.id, {{"cancelled", backups->cancel(*id)}});
        }
        const auto default_file = [](const std::string& project) -> std::optional<std::filesystem::path> {
            const auto dir = core::default_backups_dir();
            if (!dir) {
                return std::nullopt;
            }
            return *dir / core::path_from_utf8(core::backup_file_name(project, core::local_time_now()));
        };
        if (r.method == "backup.plan") {
            const auto project = backup_project(name, error);
            if (!project) {
                return protocol::make_error(r.id, "unknown_project", error);
            }
            const core::BackupProject* plan = &*project;  // checked just above
            // Walked now, for this request only (on the window's side thread),
            // each given up after a few seconds.
            const auto deadline = Clock::now() + std::chrono::seconds(8);
            const core::DiskUsage all = core::disk_usage(plan->dir, deadline);
            json folders = json::array();
            for (const std::string& f : core::leavable_folders(plan->dir)) {
                const core::DiskUsage usage =
                    core::disk_usage(plan->dir / core::path_from_utf8(f), Clock::now() + std::chrono::seconds(4));
                std::string tool;
                for (const core::LeavableFolder& l : core::kLeavableFolders) {
                    if (l.folder == f) {
                        tool = std::string(l.tool);
                    }
                }
                folders.push_back({{"name", f}, {"bytes", usage.bytes}, {"tool", tool}});
            }
            json database = nullptr;
            if (plan->database) {
                // As its server names it (MySQL's may be cut to fit, D28).
                const core::ConfigResult cfg = core::read_project_config_file(core::Project{plan->name, plan->dir, true, false, {}});
                const std::string family = cfg.config && cfg.config->database ? cfg.config->database->family : std::string();
                database = {{"name", core::server_database_name(plan->database_name, family)},
                            {"bytes", databases ? databases->project_database_bytes(plan->name).value_or(0) : 0}};
            }
            const auto file = default_file(plan->name);
            return protocol::make_result(r.id, {{"name", plan->name},
                                                {"path", core::path_to_utf8(plan->dir)},
                                                {"bytes", all.bytes},
                                                {"complete", all.complete},
                                                {"folders", std::move(folders)},
                                                {"database", std::move(database)},
                                                {"default_file", file ? json(core::path_to_utf8(*file)) : json(nullptr)}});
        }
        if (r.method == "backup.start") {
            core::BackupRequest request;
            request.project = name;
            const std::string to = string_param(r.params, "to");
            if (to.empty()) {
                const auto file = default_file(name);
                if (!file) {
                    return protocol::make_error(r.id, "bad_params", "there's no Documents folder: say where with \"to\"");
                }
                request.to = *file;
            } else {
                request.to = core::path_from_utf8(to);
            }
            request.database = bool_param(r.params, "database").value_or(true);
            if (r.params.contains("leave_out")) {
                if (!r.params.at("leave_out").is_array()) {
                    return protocol::make_error(r.id, "bad_params", "leave_out is a list of folders");
                }
                std::vector<std::string> folders;
                for (const json& f : r.params.at("leave_out")) {
                    if (!f.is_string()) {
                        return protocol::make_error(r.id, "bad_params", "leave_out is a list of folders");
                    }
                    folders.push_back(f.get<std::string>());
                }
                request.leave_out = std::move(folders);
            }
            const auto id = backups->backup(request, refusal);
            return id ? protocol::make_result(r.id, {{"job", *id}, {"file", core::path_to_utf8(request.to)}})
                      : protocol::make_error(r.id, refusal.code, refusal.message);
        }
        const std::filesystem::path file = core::path_from_utf8(string_param(r.params, "file"));
        if (!file.is_absolute()) {
            return protocol::make_error(r.id, "bad_params", "the backup must be named with its full path");
        }
        // Where new projects go, and the names already taken there or registered.
        const auto config = projects->config(refusal);
        if (!config) {
            return protocol::make_error(r.id, refusal.code, refusal.message);
        }
        const auto parent = config->projects_dir ? config->projects_dir : core::default_projects_dir();
        const auto taken = [&](const std::string& candidate) {
            std::error_code ec;
            return core::find_project(*config, candidate) != nullptr ||
                   (parent && std::filesystem::exists(*parent / core::path_from_utf8(candidate), ec));
        };
        if (r.method == "backup.inspect") {
            const auto info = core::read_backup_info(file, error);
            if (!info) {
                return protocol::make_error(r.id, "not_a_backup", error);
            }
            json out = core::backup_info_json(*info);
            std::error_code ec;
            out["path"] = core::path_to_utf8(file);
            // Its left-out packages are installed again by default only when it was made here.
            out["made_here"] = core::made_here(*info, *data);
            out["bytes"] = std::filesystem::file_size(file, ec);
            const std::string fresh = core::copy_name(info->name, taken);
            out["new_name"] = fresh;
            out["new_folder"] = parent ? json(core::path_to_utf8(*parent / core::path_from_utf8(fresh))) : json(nullptr);
            out["projects_dir"] = parent ? json(core::path_to_utf8(*parent)) : json(nullptr);
            return protocol::make_result(r.id, out);
        }
        if (r.method == "backup.restore") {
            core::RestoreRequest request;
            request.project = name;
            request.from = file;
            request.files = bool_param(r.params, "files").value_or(true);
            request.database = bool_param(r.params, "database").value_or(true);
            request.install = bool_param(r.params, "install");
            const auto id = backups->restore(request, refusal);
            return id ? protocol::make_result(r.id, {{"job", *id}})
                      : protocol::make_error(r.id, refusal.code, refusal.message);
        }
        // projects.from_backup
        if (!parent) {
            return protocol::make_error(r.id, "bad_folder", "there's no projects folder: set one in Settings → Folders");
        }
        core::FromBackupRequest request;
        request.from = file;
        request.parent = *parent;
        request.install = bool_param(r.params, "install");
        request.name = name;
        if (request.name.empty()) {
            const auto info = core::read_backup_info(file, error);
            if (!info) {
                return protocol::make_error(r.id, "not_a_backup", error);
            }
            request.name = core::copy_name(info->name, taken);
        }
        const auto id = backups->create(request, refusal);
        return id ? protocol::make_result(r.id, {{"job", *id},
                                                 {"name", request.name},
                                                 {"folder", core::path_to_utf8(*parent / core::path_from_utf8(request.name))}})
                  : protocol::make_error(r.id, refusal.code, refusal.message);
    }

    [[nodiscard]] json status() const {
        const auto memory = floserver::core::memory_in_use();
        return {{"version", floserver::core::kVersion},
                {"pid", floserver::core::current_pid()},
                {"uptime_s", std::chrono::duration_cast<std::chrono::seconds>(Clock::now() - started).count()},
                {"memory_bytes", memory ? json(*memory) : json(nullptr)}};
    }

    // One client: requests in, replies out, until it hangs up. Nothing a
    // client sends may take the service down.
    void serve(ipc::Connection connection) noexcept {
        try {
            serve_requests(connection);
        } catch (...) {  // NOLINT(bugprone-empty-catch): drop this client, keep serving others
        }
    }

    void serve_requests(ipc::Connection& connection) {
        while (auto text = connection.receive()) {
            std::string error_code;
            const auto request = protocol::parse_request(*text, error_code);
            std::string reply;
            bool quit = false;
            if (!request) {
                // Answered with its own id when it has one: the client sees a refusal, not silence.
                reply = protocol::make_error(protocol::request_id(*text), error_code, "the request couldn't be read");
            } else if (request->method == "status") {
                reply = protocol::make_result(request->id, status());
            } else if (request->method == "runtimes.list" || request->method == "runtimes.install" ||
                       request->method == "runtimes.remove" || request->method == "runtimes.default" ||
                       request->method == "jobs.get" ||
                       request->method == "jobs.cancel") {
                reply = runtime_request(*request);
            } else if (request->method == "projects.list" || request->method == "projects.add" ||
                       request->method == "projects.remove" || request->method == "projects.set" ||
                       request->method == "projects.use" || request->method == "projects.log" ||
                       request->method == "projects.php" || request->method == "projects.rename" ||
                       request->method == "shared.get" || request->method == "shared.set") {
                reply = project_request(*request);
            } else if (request->method == "php.get" || request->method == "php.set" ||
                       request->method == "php.custom_ini" || request->method == "php.final_ini") {
                reply = php_request(*request);
            } else if (request->method == "certs.status" || request->method == "certs.ensure_ca" ||
                       request->method == "certs.remove") {
                reply = cert_request(*request);
            } else if (request->method == "web.status" || request->method == "web.reload") {
                reply = web_request(*request);
            } else if (request->method == "web.settings.get" || request->method == "web.settings.set") {
                reply = web_settings_request(*request);
            } else if (request->method == "apache.get" || request->method == "apache.set" ||
                       request->method == "apache.custom_conf" || request->method == "apache.final_conf") {
                reply = apache_settings_request(*request);
            } else if (request->method == "databases.list" || request->method == "databases.login" ||
                       request->method == "shared.login") {
                reply = database_request(*request);
            } else if (request->method == "database.get" || request->method == "database.set" ||
                       request->method == "database.server" || request->method == "database.custom_ini" ||
                       request->method == "database.final_ini" || request->method == "database.root" ||
                       request->method == "database.root_set") {
                reply = database_settings_request(*request);
            } else if (request->method == "folders.get" || request->method == "folders.set" ||
                       request->method == "folders.clean") {
                reply = folders_request(*request);
            } else if (request->method == "phpmyadmin.login") {
                reply = phpmyadmin_request(*request);
            } else if (request->method == "adminer.login") {
                reply = adminer_request(*request);
            } else if (request->method == "redis.status" || request->method == "redis.set" ||
                       request->method == "redis.flush" || request->method == "redis.password") {
                reply = redis_request(*request);
            } else if (request->method == "mail.status" || request->method == "mail.set" ||
                       request->method == "mail.test" || request->method == "mail.clear" ||
                       request->method == "mail.env" || request->method == "mail.recent") {
                reply = mail_request(*request);
            } else if (request->method == "templates.list" || request->method == "projects.create" ||
                       request->method == "create.get" || request->method == "create.cancel") {
                reply = template_request(*request);
            } else if (request->method == "updates.status" || request->method == "updates.check" ||
                       request->method == "updates.cancel") {
                reply = update_request(*request);
            } else if (request->method.starts_with("backup.") || request->method == "projects.from_backup") {
                reply = backup_request(*request);
            } else if (request->method == "quit") {
                reply = protocol::make_result(request->id, json::object());
                quit = true;
            } else {
                reply = protocol::make_error(request->id, "unknown_method",
                                             "this FloServer doesn't know \"" + request->method + "\"");
            }
            if (!connection.send(reply)) {
                break;
            }
            if (quit && !quitting.exchange(true)) {
                server->stop();
            }
        }
    }
};

// What the template jobs need from the rest of the service (D9). The
// service outlives them: TemplateService::stop() runs before anything else
// stops at quit.
floserver::core::TemplateHooks template_hooks(const std::shared_ptr<Service>& service) {
    namespace core = floserver::core;
    core::TemplateHooks hooks;
    Service* s = service.get();
    hooks.find_template = [s](const std::string& id, std::string& error) -> std::optional<core::ProjectTemplate> {
        const auto list = s->runtimes->templates(error, false);
        if (!list) {
            return std::nullopt;
        }
        for (const core::ProjectTemplate& t : *list) {
            if (t.id == id) {
                return t;
            }
        }
        error = "the runtime list has no template called " + id;
        return std::nullopt;
    };
    hooks.install = [s](const std::string& name, const std::string& version, const std::atomic<bool>& cancel,
                        const std::function<void(const std::string&)>& progress, std::string& error) {
        core::ServiceRefusal refusal;
        const auto id = s->runtimes->install(name, version, refusal);
        if (!id) {
            error = refusal.message;
            return false;
        }
        while (true) {
            const auto job = s->runtimes->job(*id);
            if (!job) {
                error = "the install was forgotten";
                return false;
            }
            const std::string state = job->value("state", std::string());
            if (state == "done") {
                return true;
            }
            if (state == "failed" || state == "cancelled") {
                error = job->value("message", state);
                return false;
            }
            if (cancel) {
                // The install may be shared with one the user started: it goes on.
                error = "cancelled";
                return false;
            }
            if (state == "downloading" && job->value("total", std::uint64_t{0}) > 0) {
                const auto received = job->value("received", std::uint64_t{0});
                const auto total = job->value("total", std::uint64_t{1});
                progress("Downloading " + name + " " + job->value("version", version) + "… " +
                         std::to_string(std::min<std::uint64_t>(100, received * 100 / total)) + "%");
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(500));
        }
    };
    hooks.add_project = [s](const std::filesystem::path& dir, const std::string& name,
                            std::string& error) -> std::optional<std::string> {
        core::ServiceRefusal refusal;
        const auto added = s->projects->add(dir, name, refusal);
        if (!added) {
            error = refusal.message;
            return std::nullopt;
        }
        std::string registered = added->value("name", name);
        (void)s->projects->set(registered, true, std::nullopt, refusal);
        if (s->web) {
            (void)s->web->reload();
        }
        if (s->databases) {
            (void)s->databases->reload();
        }
        return registered;
    };
    hooks.database_login = [s](const std::string& project, std::string& error) -> std::optional<core::DatabaseLogin> {
        core::ServiceRefusal refusal;
        auto login = s->databases ? s->databases->project_login(project, refusal) : std::nullopt;
        if (!login) {
            error = refusal.message;
        }
        return login;
    };
    hooks.mail_env = [s](const std::filesystem::path& dir) {
        const auto parsed = core::read_project_config_file(core::Project{"project", dir, true, false, {}});
        return s->mail_env_lines(dir, parsed.config && parsed.config->python);
    };
    return hooks;
}

// What the backup jobs need from the rest of the service (D22). As with
// templates, the service outlives them: BackupService::stop() runs first at quit.
floserver::core::BackupHooks backup_hooks(const std::shared_ptr<Service>& service) {
    namespace core = floserver::core;
    core::BackupHooks hooks;
    Service* s = service.get();
    hooks.project = [s](const std::string& name, std::string& error) { return s->backup_project(name, error); };
    hooks.dump_database = [s](const std::string& project, const std::filesystem::path& work,
                              const std::atomic<bool>& cancel, std::string& error) {
        core::ServiceRefusal refusal;
        if (!s->databases || !s->databases->dump_project_database(project, work, cancel, refusal)) {
            error = s->databases ? refusal.message : std::string("there's no database service");
            return false;
        }
        return true;
    };
    hooks.load_database = [s](const std::string& project, const std::filesystem::path& sql,
                              const std::filesystem::path& extras, const std::atomic<bool>& cancel,
                              std::string& warning, std::string& error) {
        core::ServiceRefusal refusal;
        if (!s->databases ||
            !s->databases->load_project_database(project, sql, cancel, refusal, extras, &warning)) {
            error = s->databases ? refusal.message : std::string("there's no database service");
            return false;
        }
        return true;
    };
    hooks.database_login = [s](const std::string& project, std::string& error) -> std::optional<core::DatabaseLogin> {
        core::ServiceRefusal refusal;
        auto login = s->databases ? s->databases->project_login(project, refusal) : std::nullopt;
        if (!login) {
            error = refusal.message;
        }
        return login;
    };
    hooks.add_project = [s](const std::filesystem::path& dir, const std::string& name,
                            std::string& error) -> std::optional<std::string> {
        core::ServiceRefusal refusal;
        const auto added = s->projects->add(dir, name, refusal);
        if (!added) {
            error = refusal.message;
            return std::nullopt;
        }
        std::string registered = added->value("name", name);
        (void)s->projects->set(registered, true, std::nullopt, refusal);
        if (s->web) {
            (void)s->web->reload();
        }
        if (s->databases) {
            (void)s->databases->reload();
        }
        return registered;
    };
    hooks.set_on = [s](const std::string& project, bool on, std::string& error) {
        core::ServiceRefusal refusal;
        if (!s->projects->set(project, on, std::nullopt, refusal)) {
            error = refusal.message;
            return false;
        }
        if (s->web) {
            (void)s->web->reload();
        }
        return true;
    };
    return hooks;
}

#ifdef _WIN32
// floserverd is a Windows program, not a console one, so no console window
// ever flashes when the window, flo, Start with Windows or the installer
// starts it. What it prints as it ends (--version, "already running", an
// error at start) still reaches a console it was typed in: it borrows its
// parent's console then, and only then, since a service attached to a
// console would end when that console is closed. Output that's already
// going somewhere (a pipe or a file: CI, the tests) stays as it is.
void use_parent_console() {
    const auto missing = [](DWORD which) {
        HANDLE handle = GetStdHandle(which);
        // Inherited but unusable (a closed or odd handle) counts as none.
        return handle == nullptr || handle == INVALID_HANDLE_VALUE || GetFileType(handle) == FILE_TYPE_UNKNOWN;
    };
    const bool out = missing(STD_OUTPUT_HANDLE);
    const bool err = missing(STD_ERROR_HANDLE);
    if ((!out && !err) || AttachConsole(ATTACH_PARENT_PROCESS) == FALSE) {
        return;
    }
    std::FILE* reopened = nullptr;
    if (out && freopen_s(&reopened, "CONOUT$", "w", stdout) == 0) {
        std::cout.clear();
    }
    if (err && freopen_s(&reopened, "CONOUT$", "w", stderr) == 0) {
        std::cerr.clear();
    }
}
#else
void use_parent_console() {}
#endif

// `spawned`: started by flo or the window (--spawned), which read the
// service's state themselves; nothing is printed into their console.
// `listening` is set once it serves: a failure after that isn't one at start.
int run(bool spawned, bool& listening) {
    const std::string instance = ipc::default_instance();
    std::unique_ptr<ipc::Server> server;
    std::string error;
    switch (ipc::Server::listen(instance, server, error)) {
        case ipc::ListenStatus::AlreadyRunning:
            if (!spawned) {
                use_parent_console();
                std::cout << "FloServer is already running.\n";
            }
            return 0;
        case ipc::ListenStatus::Failed:
            use_parent_console();
            std::cerr << "floserverd: " << error << "\n";
            return 1;
        case ipc::ListenStatus::Listening:
            break;
    }
    listening = true;
    // Now that this is the only copy: end what a copy that crashed left
    // running (nginx, php-cgi, databases...), then keep a record of ours.
    if (const auto data = floserver::core::data_dir()) {
        // One per instance: a dev copy (FLOSERVER_INSTANCE) on the same data
        // folder never ends the main copy's programs.
        std::string name = "children-";
        for (const char c : instance) {
            name += (std::isalnum(static_cast<unsigned char>(c)) != 0 || c == '-' || c == '_') ? c : '_';
        }
        const auto ledger = *data / "state" / name;
        if (const auto ended = floserver::core::sweep_child_ledger(ledger); ended > 0) {
            std::cerr << "floserverd: ended " << ended << " program(s) left running by an earlier copy\n";
        }
        floserver::core::set_child_ledger(ledger);
    }

    auto service = std::make_shared<Service>();
    std::thread integration_thread;
    service->server = std::move(server);
    // One transport for the runtimes and the app's updates.
    const std::shared_ptr<floserver::core::HttpTransport> transport = floserver::core::make_system_transport();
    // Mailpit is updated in place (D27): a new install replaces the older ones.
    service->runtimes = make_runtimes(transport, [s = service.get()](const std::string& name, const std::string& version) {
        s->after_install(name, version);
    });
    if (service->runtimes) {
        service->updates = make_updates(*service->runtimes, transport);
        if (service->updates) {
            service->updates->start();
        }
    }
    if (const auto data = floserver::core::data_dir()) {
        service->projects = std::make_unique<floserver::core::ProjectService>(*data);
        service->certs = std::make_unique<floserver::core::CertStore>(*data);
        service->secrets = std::make_unique<floserver::core::SecretStore>(*data);
        floserver::core::DatabaseServiceConfig db;
        db.data_dir = *data;
        db.idle_after = web_config(*data).idle_after;
        service->databases = std::make_unique<floserver::core::DatabaseService>(db, *service->secrets);
        service->databases->start();
        {
            // Mailpit (D27): its ports and sleep, its settings in config.json.
            floserver::core::MailServiceConfig mail;
            mail.data_dir = *data;
            mail.idle_after = db.idle_after;
            const Service* s = service.get();
            mail.change_config = [s](const std::function<void(floserver::core::AppConfig&)>& change, std::string& why) {
                floserver::core::ServiceRefusal refusal;
                const bool ok = s->projects->change_config(
                                    [&change](floserver::core::AppConfig& config, floserver::core::ServiceRefusal&) {
                                        change(config);
                                        return true;
                                    },
                                    refusal)
                                    .has_value();
                why = refusal.message;
                return ok;
            };
            mail.php_changed = [s] {
                if (s->web) {
                    (void)s->web->reload();  // the pools' php.ini get the new port
                }
            };
            service->mail = std::make_unique<floserver::core::MailService>(std::move(mail), *service->secrets);
        }
        {
            // Redis through Garnet (D30): its port and sleep, its settings in config.json.
            floserver::core::RedisServiceConfig redis;
            redis.data_dir = *data;
            redis.idle_after = db.idle_after;
            const Service* s = service.get();
            redis.change_config = [s](const std::function<void(floserver::core::AppConfig&)>& change, std::string& why) {
                floserver::core::ServiceRefusal refusal;
                const bool ok = s->projects->change_config(
                                    [&change](floserver::core::AppConfig& config, floserver::core::ServiceRefusal&) {
                                        change(config);
                                        return true;
                                    },
                                    refusal)
                                    .has_value();
                why = refusal.message;
                return ok;
            };
            service->redis = std::make_unique<floserver::core::RedisService>(std::move(redis), *service->secrets);
        }
        {
            // phpMyAdmin's config.inc.php, kept in line by the web service's reloads.
            const Service* s = service.get();
            service->phpmyadmin = std::make_unique<floserver::core::PhpMyAdminConfigWriter>(
                *data, *service->secrets, [s] { return s->phpmyadmin_servers(); });
            auto config = web_config(*data);
            config.phpmyadmin_config = [s] {
                std::string ignored;  // tried again on the next reload
                (void)s->phpmyadmin->update(ignored);
            };
            config.mail_inbox = [s] { return s->mail ? s->mail->inbox() : std::nullopt; };
            service->web = std::make_unique<floserver::core::WebService>(std::move(config), *service->certs);
        }
        service->mail->start();
        service->redis->start();
        service->web->start();
        {
            floserver::core::WebSettingsService::Hooks hooks;
            const Service* s = service.get();
            hooks.in_use = [s] { return s->web->ports_in_use(); };
            hooks.reload = [s] { (void)s->web->reload(); };
            hooks.ca = [s] { return s->ca_for_settings(); };
            service->web_settings =
                std::make_unique<floserver::core::WebSettingsService>(*service->projects, std::move(hooks));
        }
        {
            floserver::core::ApacheSettingsService::Hooks hooks;
            const Service* s = service.get();
            hooks.reload = [s] { (void)s->web->reload(); };
            hooks.status = [s] { return s->web->status().value("apache", json()); };
            hooks.sites = [s] { return s->web->status().value("sites", json::object()); };
            hooks.final_config = [s](std::string& why) { return s->web->apache_final_config(why); };
#ifndef _WIN32
            hooks.posix = true;
#endif
            service->apache_settings =
                std::make_unique<floserver::core::ApacheSettingsService>(*data, *service->projects, std::move(hooks));
        }
        service->templates = std::make_unique<floserver::core::TemplateService>(*data, template_hooks(service));
        service->backups = std::make_unique<floserver::core::BackupService>(*data, backup_hooks(service));
        service->data = *data;
        service->refresh_integration();
        try {
            integration_thread = std::thread([service] {
                std::unique_lock lock(service->integration_mutex);
                while (!service->integration_wake.wait_for(lock, std::chrono::seconds(5),
                                                            [&] { return service->quitting.load(); })) {
                    lock.unlock();
                    service->refresh_integration();
                    lock.lock();
                }
            });
        } catch (const std::system_error&) {  // NOLINT(bugprone-empty-catch): the file is still written at every start
        }
    }

    while (auto connection = service->server->accept()) {
        if (!service->clients.try_add()) {
            continue;  // too many clients: this one is closed
        }
        try {
            std::thread([service, c = std::move(*connection)]() mutable {
                service->serve(std::move(c));
                service->clients.remove();
            }).detach();
        } catch (const std::system_error&) {
            service->clients.remove();  // no thread for this client; keep serving
        }
    }
    // The integration thread ends before anything it reads stops.
    {
        const std::lock_guard lock(service->integration_mutex);
        service->quitting.store(true);
    }
    service->integration_wake.notify_all();
    if (integration_thread.joinable()) {
        integration_thread.join();
    }
    // The app's download first: its check reads the list through the runtimes.
    if (service->updates) {
        service->updates->stop();
    }
    // Backups and templates first: their jobs use the databases and add projects.
    if (service->backups) {
        service->backups->stop();
    }
    if (service->templates) {
        service->templates->stop();
    }
    if (service->runtimes) {
        service->runtimes->stop();
    }
    // nginx and php-cgi end with the service ("quit stops everything").
    if (service->web) {
        service->web->stop();
    }
    if (service->mail) {
        service->mail->stop();
    }
    if (service->redis) {
        service->redis->stop();  // saved first: the data comes back next time
    }
    if (service->databases) {
        service->databases->stop();  // a clean shutdown of each MariaDB
    }
    if (!service->clients.wait_until_idle(std::chrono::seconds(2))) {
        // A client thread is still busy and holds the service, so it can't be
        // torn down safely here. Exit now; the next start clears what an
        // interrupted install left.
        std::cout.flush();
        std::_Exit(0);
    }
    // Waits for the cancelled install to wind down (a moment: the transfer
    // ends as soon as it's cancelled).
    service->updates.reset();
    service->runtimes.reset();
    return 0;
}

}  // namespace

int main(int argc, char** argv) {
#ifdef _WIN32
    // No "System Error" box for a missing DLL or an empty drive: in the
    // service's session nobody would see it, and the program asking (the
    // php CLI listing its settings) would wait on it forever. Programs the
    // service starts inherit this; they report such errors themselves.
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOOPENFILEERRORBOX);
#endif
    if (argc > 1 && std::string_view(argv[1]) == "--version") {
        use_parent_console();
        std::cout << "floserverd " << floserver::core::kVersion << "\n";
        return 0;
    }
    const bool spawned = argc > 1 && std::string_view(argv[1]) == "--spawned";
    // A failure hours after it started isn't said in a console: the one it
    // was started from may be gone, its process number someone else's.
    bool listening = false;
    try {
        return run(spawned, listening);
    } catch (const std::exception& e) {
        if (!listening) {
            use_parent_console();
        }
        std::cerr << "floserverd: " << e.what() << "\n";
    } catch (...) {
        if (!listening) {
            use_parent_console();
        }
        std::cerr << "floserverd: unexpected error\n";
    }
    return 1;
}
