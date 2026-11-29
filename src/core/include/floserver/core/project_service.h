#pragma once

// The service's project work (D8, D10, D11): the project list in
// config.json and what each project needs. Running nginx and the PHP pools
// builds on this in the next step.
//
// config.json is read again on every request, so a change made by hand (or
// by a newer window) is seen at once; changes are written back atomically.
// A config.json that can't be read is never overwritten: requests that would
// change it are refused until it's fixed.

#include "floserver/core/database_engine.h"
#include "floserver/core/project_registry.h"
#include "floserver/core/runtime_service.h"
#include "floserver/core/runtime_store.h"  // ServiceRefusal

#include <nlohmann/json.hpp>

#include <chrono>
#include <filesystem>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <string>

namespace floserver::core {

// The folder part of a project's rename (D22): `project`'s folder (as
// `config` has it) renamed to `new_name` in the same parent folder, then
// `save` (config.json, with the folder as it's now named); when that fails
// the folder is renamed back, and the refusal says where it is if it can't
// be. Refused like Remove's Recycle Bin (model/folder_removal.h): a folder
// reached through a link, a drive's top folder, the user's own folders (the
// profile, Desktop, Documents, Downloads, OneDrive, the projects and www
// folders) or one holding them, anything inside or holding Windows' own
// folders, AppData or FloServer's data folder, another project's folder
// (inside it or holding it); and when a folder of that name is there (never
// replaced) or it's in use. The folder as it's kept after.
[[nodiscard]] std::optional<std::filesystem::path> rename_project_folder(
    const AppConfig& config, const Project& project, const std::string& new_name,
    const std::filesystem::path& data_dir,
    const std::function<bool(const std::filesystem::path&, ServiceRefusal&)>& save, ServiceRefusal& refusal);

class ProjectService {
public:
    explicit ProjectService(std::filesystem::path data_dir);

    // Every project with what it needs:
    //   {"projects": [{"name", "path", "on", "keep_running", "database_name" (its database and user),
    //                  "state": "off" | "ready" | "needs_download" | "problem",
    //                  "php"?: "8.4.27", "missing": ["php 8.2"], "problem"?: "...",
    //                  "database"?: "mariadb-11.4",
    //                  "static"?: true, "php_files"?: true (PHP is off and the folder has .php files),
    //                  "wants"?: {"web": "nginx" | "apache", "php"?: "8.4" | "newest" | false,
    //                             "node"?, "python"?, "database"?,
    //                             "extensions"?: ["bcmath", "-exif"], "php_ini"?: {"memory_limit": "1024M"}}}],
    //    "projects_dir": "..."}
    [[nodiscard]] std::optional<nlohmann::json> list(ServiceRefusal& refusal) const;

    // Adds an existing folder ({"path", "name"?}); the reply is that project.
    [[nodiscard]] std::optional<nlohmann::json> add(const std::filesystem::path& dir, const std::string& name,
                                                    ServiceRefusal& refusal);

    // Forgets a project; its folder is never touched.
    [[nodiscard]] bool remove(const std::string& name, ServiceRefusal& refusal);

    // Renames a project (D22): the new name follows the name rules and
    // isn't taken; every other setting stays, and its database and user keep
    // their names (rename_project()). With `rename_folder` its folder is
    // renamed to the new name too, in the same parent folder (refused when
    // a folder of that name is there or it's in use). The reply is that
    // project, with "old_name", "old_path" (its folder before) and
    // "old_database_name" (its database's name before: the same unless it
    // followed the name, database_follows_rename()).
    // Its certificate, logs and what runs are the caller's (the daemon's).
    [[nodiscard]] std::optional<nlohmann::json> rename(const std::string& name, const std::string& new_name,
                                                       bool rename_folder, ServiceRefusal& refusal);
    // Whether rename() would take the name (it's checked again there): the
    // config as it is, or nothing with `refusal`. Asked before anything is
    // stopped for the rename.
    [[nodiscard]] std::optional<AppConfig> check_rename(const std::string& name, const std::string& new_name,
                                                        ServiceRefusal& refusal) const;

    // Turns a project On or Off, or Keep running on or off.
    [[nodiscard]] std::optional<nlohmann::json> set(const std::string& name, std::optional<bool> on,
                                                    std::optional<bool> keep_running, ServiceRefusal& refusal);

    // Sets one key of the project's floserver.json ("php", "node",
    // "python", "database", "web"; nothing for `value` removes it), keeping
    // the file's other keys; "php" also takes "none" (written as false) and
    // "newest". The reply is that project.
    [[nodiscard]] std::optional<nlohmann::json> use(const std::string& name, const std::string& key,
                                                    const std::optional<std::string>& value, ServiceRefusal& refusal);

    // Shared sites (D19): the settings and the www folder's folders:
    //   {"on", "dir", "default_dir"?, "php"?, "web": "apache"|"nginx", "database"?,
    //    "folders": [{"name", "kind": "php"|"static"|"node"|"python"|"empty", "host", "clash"?}]}
    // Without `folders` the www folder isn't read and the reply has no
    // "folders" key (the window asks every 2 seconds and shows no folders).
    [[nodiscard]] std::optional<nlohmann::json> shared(ServiceRefusal& refusal, bool folders = true) const;

    // Changes some of {"on", "dir", "php", "web", "database"} (null resets
    // dir, php and database to their defaults). Turning them on makes the
    // default www folder when it isn't there; another folder must exist.
    // The reply is shared()'s, with or without the folders.
    [[nodiscard]] std::optional<nlohmann::json> set_shared(const nlohmann::json& changes, ServiceRefusal& refusal,
                                                           bool folders = true);

    // Settings (D20): who uses each installed runtime, as runtime_users()
    // says it: {"php/8.5.12": ["blog", "shop"], ...}. Reads every project's
    // floserver.json: for a request, never a timer.
    [[nodiscard]] std::optional<nlohmann::json> runtime_users(const std::vector<InstalledRuntime>& installed,
                                                              ServiceRefusal& refusal) const;

    // The series new projects start with (D20), from config.json's
    // "defaults": {"php": "8.5", "mariadb": "11.8", "node": "24", "python": "3.13"}.
    // A runtime that isn't there has no default (the newest installed).
    [[nodiscard]] std::optional<nlohmann::json> defaults(ServiceRefusal& refusal) const;
    // Sets one ("php", "mariadb", "node" or "python") to a series such as
    // "8.5", or clears it with nothing. Returns all of them.
    [[nodiscard]] std::optional<nlohmann::json> set_default(const std::string& runtime,
                                                            const std::optional<std::string>& series,
                                                            ServiceRefusal& refusal);

    // Settings → PHP (D20) for one series ("8.5"):
    //   {"series": "8.5", "version": "8.5.12" | null (the install used: the newest of the series),
    //    "extensions_fixed": bool (true: they come with the build and can't be changed here),
    //    "extensions": [{"name", "on", "base", "missing"?}],
    //    "ini": {every value the series gives: FloServer's defaults and its own},
    //    "changed": {the series' own values}, "custom_ini": "<data>/php/8.5/custom.ini",
    //    "custom_ini_exists": bool, "used_by": ["blog", "_shared"], "problems"?: ["..."],
    //    "known_ini"?: [every php.ini name the install knows, sorted]}
    // Reads the install's ext folder and every project's floserver.json:
    // for a request, never a timer. "known_ini" is asked of the install's
    // php CLI the first time (known_php_ini_names), then read from
    // <data>/php/<series>/known-ini-<version>.json; it's left out when PHP
    // can't tell (and not asked again of that install while the service runs).
    [[nodiscard]] std::optional<nlohmann::json> php_get(const std::string& series, ServiceRefusal& refusal) const;
    // Changes the series' settings: `extensions` {"bcmath": true|false|null},
    // `ini` {"memory_limit": "1G"|null}; null goes back to the default. Either
    // may be null. The reply is php_get()'s.
    [[nodiscard]] std::optional<nlohmann::json> php_set(const std::string& series, const nlohmann::json& extensions,
                                                        const nlohmann::json& ini, ServiceRefusal& refusal);
    // The series' custom.ini, made (with a comment saying what it's for) when
    // it isn't there.
    [[nodiscard]] std::optional<std::filesystem::path> php_custom_ini(const std::string& series,
                                                                      ServiceRefusal& refusal) const;
    // The php.ini the series' newest install uses for shared sites and for
    // projects without changes of their own, written to
    // <data>/php/<series>/final-php.ini (read-only) for the user to look at.
    // Written fresh on each call; nothing reads it back.
    [[nodiscard]] std::optional<std::filesystem::path> php_final_ini(const std::string& series,
                                                                     ServiceRefusal& refusal) const;
    // A project's own PHP changes, in its floserver.json: `extensions`
    // {"bcmath": "on"|"off"|null}, `ini` {"memory_limit": "1024M"|null}; null
    // goes back to the series' setting. The reply is that project.
    [[nodiscard]] std::optional<nlohmann::json> project_php(const std::string& name, const nlohmann::json& extensions,
                                                            const nlohmann::json& ini, ServiceRefusal& refusal);

    // Settings → Folders: where New project makes projects (config.json's
    // "projects_dir"; the wizard gets it from list()):
    //   {"projects_dir": "C:/Users/me/FloServer/projects" | null (no home folder),
    //    "default_projects_dir": "..." | null, "custom": bool (set here, not the default)}
    [[nodiscard]] std::optional<nlohmann::json> projects_folder(ServiceRefusal& refusal) const;
    // Sets it to a folder on a drive (stored as real_folder() names it), or
    // back to the default with nothing (or the default's own path). It needn't
    // exist yet: it's made when the first project goes there (or Open is
    // pressed). Projects already made stay where they are. Refused: a network
    // share, a file, inside FloServer's data folder. The reply is
    // projects_folder()'s.
    [[nodiscard]] std::optional<nlohmann::json> set_projects_folder(const std::optional<std::filesystem::path>& dir,
                                                                    ServiceRefusal& refusal);

    // config.json as it is now, for settings kept beside the projects
    // (Settings → Ports & HTTPS, web_settings.h).
    [[nodiscard]] std::optional<AppConfig> config(ServiceRefusal& refusal) const;
    // Changes config.json under the lock every other change takes, so no
    // change is lost. `change` returns false (with `refusal`) to save
    // nothing. The config as saved.
    [[nodiscard]] std::optional<AppConfig> change_config(const std::function<bool(AppConfig&, ServiceRefusal&)>& change,
                                                         ServiceRefusal& refusal);
    // Settings → Database for one series ("11.4") of `family` (MariaDB, or
    // MySQL since D28), what config.json and the series' files say (the
    // server's state comes from DatabaseService::series_status()):
    //   {"family": "mariadb", "series": "11.4", "version": "11.4.5" | null (the newest install of it),
    //    "port": 3307 | null (the one chosen; null: 3306 or the next free one),
    //    "keep_running": bool, "kept_by": ["shop"] (projects set to keep running that use it),
    //    "ini": {FloServer's defaults and the series' values}, "changed": {the series' own values},
    //    "custom_ini": "<data>/mariadb/11.4/custom.ini" (<data>/mysql/8.4/...), "custom_ini_exists": bool,
    //    "custom_problems"?: ["line 3: ..."] (lines left out), "custom_keys": [names custom.ini sets],
    //    "used_by": ["blog", "_shared"], "problems"?: ["..."],
    //    "known_options"?: [every option name the install knows, canonical, sorted]}
    // "known_options" is asked of the install's mariadbd the first time
    // (known_mariadb_options), then read from
    // <data>/mariadb/<series>/known-options-<version>.json.
    [[nodiscard]] std::optional<nlohmann::json> database_get(const std::string& series, ServiceRefusal& refusal,
                                                             std::string_view family = kMariaDbFamily) const;
    // Changes the series' settings: `ini` {"max_connections": "300"|null},
    // `port` 3307|null (null: back to the automatic one), `keep_running`
    // true|false; each may be left out (a json null for `ini`, nothing for
    // the others). `changed_ini` says whether my.ini's values changed (the
    // server then restarts). The reply is database_get()'s.
    [[nodiscard]] std::optional<nlohmann::json> database_set(const std::string& series, const nlohmann::json& ini,
                                                             const nlohmann::json* port, const nlohmann::json* keep_running,
                                                             bool& changed_ini, ServiceRefusal& refusal,
                                                             std::string_view family = kMariaDbFamily);
    // The series' custom.ini, made (with a comment saying what it's for) when it isn't there.
    [[nodiscard]] std::optional<std::filesystem::path> database_custom_ini(
        const std::string& series, ServiceRefusal& refusal, std::string_view family = kMariaDbFamily) const;

    // The registered folder of a project, or nothing.
    [[nodiscard]] std::optional<std::filesystem::path> folder(const std::string& name, ServiceRefusal& refusal) const;

private:
    [[nodiscard]] std::optional<AppConfig> load(ServiceRefusal& refusal) const;
    [[nodiscard]] bool save(const AppConfig& config, ServiceRefusal& refusal) const;
    [[nodiscard]] nlohmann::json describe(const AppConfig& config, const std::string& name) const;
    [[nodiscard]] std::optional<nlohmann::json> describe_shared(const AppConfig& config, ServiceRefusal& refusal,
                                                                bool folders) const;

    std::filesystem::path data_dir_;
    mutable std::mutex mutex_;  // one change at a time: load, change, save
    mutable std::mutex known_mutex_;
    mutable std::set<std::string> known_failed_;  // installs whose php (or mariadbd) couldn't list its settings
    mutable std::set<std::string> built_in_failed_;  // installs whose php couldn't list its built-in extensions (D38.3)
    std::optional<std::vector<std::string>> built_in_extensions(const InstalledRuntime& php) const;
    // MariaDB installs whose option list took too long, and when: not asked
    // again for a while, so a slow PC doesn't wait on every database.get.
    mutable std::map<std::string, std::chrono::steady_clock::time_point> known_timed_out_;
};

}  // namespace floserver::core
