// floserver: the command line (D2). Built as `floserver` and copied as the
// short name `flo` (FloCMS's own CLI is `php flo`, a PHP script, so they don't clash).

#include "floserver/core/app_package.h"
#include "floserver/core/build_info.h"
#include "floserver/core/encoding.h"
#include "floserver/core/manifest.h"
#include "floserver/core/integration.h"
#include "floserver/core/ipc.h"
#include "floserver/core/mailpit.h"
#include "floserver/core/mariadb.h"
#include "floserver/core/mcp_server.h"
#include "floserver/core/paths.h"
#include "floserver/core/project_config.h"
#include "floserver/core/process.h"
#include "floserver/core/shim.h"
#include "floserver/core/autostart.h"
#include "floserver/core/user_path.h"
#include "floserver/core/version.h"
#include "floserver/core/service_client.h"
#include "floserver/core/trust_store.h"
#include "floserver/core/update_service.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cerrno>
#include <csignal>
#include <iomanip>
#include <optional>
#include <thread>

#ifdef _WIN32
#include <windows.h>

#include <fcntl.h>
#include <io.h>
#include <shellapi.h>
#else
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>

extern char** environ;  // NOLINT(readability-redundant-declaration): POSIX gives no header for it
#endif

#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

namespace {

namespace fs = std::filesystem;
using floserver::core::parse_project_config;

// Paths are shown as UTF-8 on every platform. On Windows, path::string() would
// use the ANSI code page and throw on names it can't hold (an Arabic or
// Kurdish folder on an English Windows).
std::string shown(const fs::path& p) {
    const std::u8string u = p.u8string();
    return {u.begin(), u.end()};
}

void print_help(std::ostream& out) {
    out << "FloServer " << floserver::core::kVersion << "\n\n"
        << "Usage: floserver <command>   (or: flo <command>)\n\n"
        << "Commands:\n"
        << "  status [--json]            Show whether FloServer is running\n"
        << "  service start              Start FloServer in the background\n"
        << "  service stop               Stop FloServer and everything it runs\n"
        << "  start [project]            Start FloServer, or turn a project on and show its address\n"
        << "  stop [project]             Turn a project off, or stop FloServer and everything it runs\n"
        << "  runtimes [--refresh]       List installed runtimes and the ones you can install\n"
        << "  install <name> [version]   Install a runtime: flo install php 8.5\n"
        << "  uninstall <name> <version> Remove an installed runtime: flo uninstall php 8.5.12\n"
        << "  projects [--json]          List your projects and what each one needs\n"
        << "  add [folder] [--name <n>] [--json]  Add a folder as a project (this folder if none)\n"
        << "  add --from-backup <zip> [--name <n>]  A new project from a backup (its own copy of the database)\n"
        << "  remove <name> [--drop-database] [--yes]  Forget a project (its files are kept); also delete its database\n"
        << "  rename <name> <new> [--folder]  Rename a project (its address follows); --folder: its folder too\n"
        << "  backup <project> [--to <zip>] [--no-database]  Back up a project as a .zip (Documents\\FloServer Backups)\n"
        << "  restore <project> <zip>    Put a project's files and database back from a backup\n"
        << "  use <php|node|bun|deno|python|mariadb|mysql> <v>  Set a version in this project's floserver.json\n"
        << "  use php <none|newest|auto>  ...no PHP, always the newest PHP, or PHP when there are .php files\n"
        << "  use redis <on|off>         The shared Redis server for this project (its .env gets REDIS_*)\n"
        << "  php <series>               PHP settings for a series (8.5): extensions and php.ini values\n"
        << "  php <series> ext <name> <on|off|default>   ...turn an extension on or off for every project on it\n"
        << "  php <series> ini <key> <value|default>     ...set a php.ini value: flo php 8.5 ini memory_limit 1G\n"
        << "  php <series> edit          ...make its custom.ini (your own lines, added to every php.ini) and show where\n"
        << "  php <project> [ext ...|ini ...]  A project's own changes, kept in its floserver.json\n"
        << "  db                         Show the databases and the projects using them\n"
        << "  shared [on|off]            Shared sites: every folder in the www folder at localhost (D19)\n"
        << "  shared php <v|newest>      ...their PHP version; shared web <apache|nginx>; shared dir <folder|default>\n"
        << "  shared db <11.4|mysql-8.4|none>  ...their database; shared login [--show]: its user and password\n"
        << "  env [project] [--write]    A project's database (and Mailpit) settings as .env lines (--show: the password)\n"
        << "  mail                       Mailpit: where email goes (SMTP), the inbox's address, how many emails\n"
        << "  mail open                  Open the inbox in your browser\n"
        << "  mail test [address]        Send a test email to the inbox\n"
        << "  mail clear [--yes]         Delete every email in the inbox\n"
        << "  redis                      Redis (Garnet on Windows, Valkey elsewhere): its state, address, keys\n"
        << "  redis flush [--yes]        Delete every key on the shared Redis server\n"
        << "  trust                      Let your browsers trust FloServer's HTTPS certificates\n"
#if !defined(_WIN32) && !defined(__APPLE__)
        << "  trust --system             ...and curl, PHP and Node too (the system's store; asks for your password)\n"
#endif
        << "  untrust                    Remove FloServer's certificate authority\n"
        << "  check [folder]             Check the floserver.json for a project\n"
        << "  studio [project|folder]    Open a FloCMS project in FloCMS Studio\n"
        << "  shims [install|remove]     php, node, npm, composer, python, bun, deno... in your terminal, at each project's version\n"
#if !defined(_WIN32) && !defined(__APPLE__)
        << "  autostart [on|off]         Start FloServer when you log in (a systemd user service)\n"
#endif
        << "  mcp                        For AI coding tools: a read-only MCP server on stdin/stdout\n"
        << "                             (Claude Code: claude mcp add floserver -- flo mcp)\n"
#if !defined(_WIN32) && !defined(__APPLE__)
        << "  update [--check]           Install the newest FloServer (--check: only say whether there is one)\n"
#endif
        << "  version                    Show the version\n"
        << "  help                       Show this help\n";
}

std::string human_bytes(std::uint64_t bytes) {
    std::ostringstream out;
    out.precision(1);
    out << std::fixed;
    if (bytes >= std::uint64_t{1024} * 1024U) {
        out << static_cast<double>(bytes) / (1024.0 * 1024.0) << " MB";
    } else {
        out << static_cast<double>(bytes) / 1024.0 << " KB";
    }
    return out.str();
}

std::string human_duration(std::int64_t seconds) {
    std::ostringstream out;
    if (seconds >= 86400) {
        out << seconds / 86400 << "d " << (seconds % 86400) / 3600 << "h";
    } else if (seconds >= 3600) {
        out << seconds / 3600 << "h " << (seconds % 3600) / 60 << "m";
    } else if (seconds >= 60) {
        out << seconds / 60 << "m " << seconds % 60 << "s";
    } else {
        out << seconds << "s";
    }
    return out.str();
}

int status(bool as_json) {
    std::string error;
    auto client = floserver::core::ServiceClient::connect(floserver::core::ipc::default_instance(), error);
    if (!client) {
        if (!error.empty()) {
            std::cerr << "FloServer: " << error << "\n";
            return 1;
        }
        std::cout << "FloServer isn't running. Start it with: flo service start\n";
        return 3;
    }
    const auto reply = client->call("status");
    if (!reply || !reply->ok || !reply->result.is_object()) {
        std::cerr << "FloServer is running but didn't answer properly.\n";
        return 1;
    }
    const auto& r = reply->result;
    if (as_json) {
        // As the service says it: memory_bytes is private bytes on Windows (CI's budget, D15).
        std::cout << r.dump(2, ' ', false, nlohmann::json::error_handler_t::replace) << "\n";
        return 0;
    }
    std::cout << "FloServer " << r.value("version", std::string("?")) << " is running (pid "
              << r.value("pid", 0) << ", up " << human_duration(r.value("uptime_s", std::int64_t{0}));
    if (r.contains("memory_bytes") && r["memory_bytes"].is_number_unsigned()) {
        std::cout << ", memory " << human_bytes(r["memory_bytes"].get<std::uint64_t>());
    }
    std::cout << ")\n";
    return 0;
}

int service(const std::vector<std::string>& args) {
    const std::string instance = floserver::core::ipc::default_instance();
    std::string error;
    if (args.size() == 2 && args[1] == "start") {
        switch (floserver::core::start_service(instance, error)) {
            case floserver::core::StartResult::Started:
                std::cout << "FloServer started.\n";
                return 0;
            case floserver::core::StartResult::AlreadyRunning:
                std::cout << "FloServer is already running.\n";
                return 0;
            case floserver::core::StartResult::Failed:
                std::cerr << "FloServer didn't start: " << error << "\n";
                return 1;
        }
    }
    if (args.size() == 2 && args[1] == "stop") {
        if (!floserver::core::stop_service(instance, error)) {
            std::cerr << "FloServer didn't stop: " << error << "\n";
            return 1;
        }
        std::cout << "FloServer is stopped.\n";
        return 0;
    }
    std::cerr << "Usage: flo service start | flo service stop\n";
    return 2;
}

volatile std::sig_atomic_t g_interrupted = 0;

extern "C" void on_interrupt(int /*signal*/) { g_interrupted = 1; }

// Connects to the service, starting it first if it isn't running.
std::optional<floserver::core::ServiceClient> connect_or_start(std::chrono::milliseconds timeout) {
    const std::string instance = floserver::core::ipc::default_instance();
    std::string error;
    if (auto client = floserver::core::ServiceClient::connect(instance, error, timeout)) {
        return client;
    }
    if (!error.empty()) {
        std::cerr << "FloServer: " << error << "\n";
        return std::nullopt;
    }
    if (floserver::core::start_service(instance, error) == floserver::core::StartResult::Failed) {
        std::cerr << "FloServer didn't start: " << error << "\n";
        return std::nullopt;
    }
    auto client = floserver::core::ServiceClient::connect(instance, error, timeout);
    if (!client) {
        std::cerr << "FloServer started but can't be reached" << (error.empty() ? "" : ": " + error) << "\n";
    }
    return client;
}

// Prints a refused request and returns the exit code.
int print_refusal(const std::optional<floserver::core::protocol::Reply>& reply) {
    if (!reply) {
        std::cerr << "FloServer stopped answering.\n";
    } else {
        std::cerr << reply->error_message << "\n";
    }
    return 1;
}

int runtimes(const std::vector<std::string>& args) {
    const bool refresh = args.size() > 1 && args[1] == "--refresh";
    auto client = connect_or_start(std::chrono::seconds(90));
    if (!client) {
        return 1;
    }
    const auto reply = client->call("runtimes.list", {{"refresh", refresh}});
    if (!reply || !reply->ok || !reply->result.is_object()) {
        return print_refusal(reply);
    }
    const auto& r = reply->result;
    const auto text = [](const nlohmann::json& j, const char* key) {
        return j.contains(key) && j[key].is_string() ? j[key].get<std::string>() : std::string();
    };
    std::cout << "Installed:\n";
    if (r["installed"].empty()) {
        std::cout << "  nothing yet\n";
    }
    for (const auto& i : r["installed"]) {
        std::cout << "  " << std::left << std::setw(10) << text(i, "name") << std::setw(10) << text(i, "folder")
                  << text(i, "path") << "\n";
    }
    std::cout << "\n";
    if (!r["list"].is_object()) {
        std::cout << "The runtime list isn't available: " << text(r, "list_error") << "\n";
        return 1;
    }
    std::cout << "Available for " << text(r, "platform") << " (list " << r["list"].value("sequence", 0)
              << ", valid until " << text(r["list"], "expires") << "):\n";
    for (const auto& a : r["available"]) {
        const std::string variant = text(a, "variant");
        std::cout << "  " << std::left << std::setw(10) << text(a, "name") << std::setw(10)
                  << (text(a, "version") + (variant.empty() || variant == "nts" ? "" : "-" + variant))
                  << std::right << std::setw(10) << human_bytes(a.value("size", std::uint64_t{0}))
                  << (a.value("installed", false) ? "   installed" : "") << "\n";
    }
    for (const auto& w : r["list"]["warnings"]) {
        if (w.is_string()) {
            std::cout << "  warning: " << w.get<std::string>() << "\n";
        }
    }
    return 0;
}

int install(const std::vector<std::string>& args) {
    if (args.size() < 2 || args.size() > 3) {
        std::cerr << "Usage: flo install <name> [version]   for example: flo install php 8.5\n";
        return 2;
    }
    auto client = connect_or_start(std::chrono::seconds(15));
    if (!client) {
        return 1;
    }
    nlohmann::json params = {{"name", args[1]}};
    if (args.size() == 3) {
        params["version"] = args[2];
    }
    const auto started = client->call("runtimes.install", params);
    if (!started || !started->ok || !started->result.contains("job")) {
        return print_refusal(started);
    }
    const std::int64_t job = started->result["job"].get<std::int64_t>();

    (void)std::signal(SIGINT, on_interrupt);
    bool cancel_sent = false;
    std::size_t last_width = 0;
    for (;;) {
        if (g_interrupted != 0 && !cancel_sent) {
            (void)client->call("jobs.cancel", {{"id", job}});
            cancel_sent = true;
        }
        const auto reply = client->call("jobs.get", {{"id", job}});
        if (!reply || !reply->ok || !reply->result.is_object()) {
            std::cout << "\n";
            return print_refusal(reply);
        }
        const auto& j = reply->result;
        const std::string state = j.value("state", std::string());
        const std::string what = j.value("name", std::string()) + " " +
                                 (j.value("version", std::string()).empty() ? j.value("requested", std::string())
                                                                            : j.value("version", std::string()));
        std::string line;
        if (state == "queued") {
            line = "Waiting for another install to finish...";
        } else if (state == "checking") {
            line = "Checking the runtime list...";
        } else if (state == "downloading") {
            const auto received = j.value("received", std::uint64_t{0});
            const auto total = j.value("total", std::uint64_t{0});
            line = "Downloading " + what + ": " + human_bytes(received) + " of " + human_bytes(total);
            if (total > 0) {
                line += " (" + std::to_string(received * 100 / total) + "%)";
            }
        } else if (state == "installing") {
            line = "Installing " + what + "...";
        }
        if (!line.empty()) {
            std::cout << "\r" << line << std::string(last_width > line.size() ? last_width - line.size() : 0, ' ')
                      << std::flush;
            last_width = line.size();
            std::this_thread::sleep_for(std::chrono::milliseconds(250));
            continue;
        }
        if (last_width > 0) {
            std::cout << "\r" << std::string(last_width, ' ') << "\r";
        }
        const std::string message = j.value("message", std::string());
        if (state == "done") {
            std::cout << message << "\n";
            return 0;
        }
        if (state == "cancelled") {
            std::cout << "Install cancelled.\n";
            return 130;
        }
        std::cerr << "Install failed: " << message << "\n";
        return 1;
    }
}

int uninstall(const std::vector<std::string>& args) {
    if (args.size() != 3) {
        std::cerr << "Usage: flo uninstall <name> <version>   for example: flo uninstall php 8.5.12\n"
                  << "(see the installed versions with: flo runtimes)\n";
        return 2;
    }
    auto client = connect_or_start(std::chrono::seconds(60));
    if (!client) {
        return 1;
    }
    const auto reply = client->call("runtimes.remove", {{"name", args[1]}, {"version", args[2]}});
    if (!reply || !reply->ok) {
        return print_refusal(reply);
    }
    std::cout << args[1] << " " << args[2] << " is removed.\n";
    return 0;
}

std::string text_of(const nlohmann::json& j, const char* key) {
    return j.contains(key) && j[key].is_string() ? j[key].get<std::string>() : std::string();
}

std::string missing_list(const nlohmann::json& p) {
    std::string out;
    if (p.contains("missing") && p["missing"].is_array()) {
        for (const auto& m : p["missing"]) {
            if (m.is_string()) {
                out += (out.empty() ? "" : ", ") + m.get<std::string>();
            }
        }
    }
    return out;
}

std::string state_line(const nlohmann::json& p) {
    const std::string state = text_of(p, "state");
    const std::string missing = missing_list(p);
    if (state == "ready") {
        const std::string run = text_of(p, "run");
        if (run == "failed") {
            // One line of it, printable: the rest is in the app's log.
            std::string why = text_of(p, "error");
            why = why.substr(0, why.find('\n'));
            std::erase_if(why, [](char c) { return static_cast<unsigned char>(c) < 0x20 || c == 0x7F; });
            if (text_of(p, "web") == "apache") {
                return "on, Apache can't start" + (why.empty() ? "" : ": " + why);
            }
            const bool own_server = !text_of(p, "node").empty() || !text_of(p, "bun").empty() ||
                                    !text_of(p, "deno").empty() || !text_of(p, "python").empty();
            return !own_server ? "on, PHP can't start" : "on, its server can't start" + (why.empty() ? "" : ": " + why);
        }
        return run == "running" ? "on, running" : run == "starting" ? "on, starting" : run.empty() ? "on" : "on, asleep";
    }
    if (state == "off") {
        return missing.empty() ? "off" : "off (needs " + missing + ")";
    }
    if (state == "needs_download") {
        return "needs " + missing;
    }
    return "problem: " + text_of(p, "problem");
}

int projects(const std::vector<std::string>& args) {
    const bool as_json = args.size() == 2 && args[1] == "--json";
    if (args.size() > 1 && !as_json) {
        std::cerr << "Usage: flo projects [--json]\n";
        return 2;
    }
    auto client = connect_or_start(std::chrono::seconds(15));
    if (!client) {
        return 1;
    }
    const auto reply = client->call("projects.list");
    if (!reply || !reply->ok || !reply->result.is_object()) {
        return print_refusal(reply);
    }
    const auto& list = reply->result["projects"];
    if (as_json) {
        // For FloCMS Studio and scripts (D14): the service's own description.
        std::cout << nlohmann::json{{"projects", list}}.dump(2, ' ', false, nlohmann::json::error_handler_t::replace)
                  << "\n";
        return 0;
    }
    if (list.empty()) {
        std::cout << "No projects yet. Add a folder with: flo add <folder>\n";
        return 0;
    }
    for (const auto& p : list) {
        const std::string php = text_of(p, "php");
        const std::string node = text_of(p, "node");
        const std::string bun = text_of(p, "bun");
        const std::string deno = text_of(p, "deno");
        const std::string python = text_of(p, "python");
        std::cout << std::left << std::setw(22) << text_of(p, "name") << std::setw(16)
                  << (!php.empty()      ? "php " + php
                      : !python.empty() ? "python " + python
                      : !node.empty()   ? "node " + node
                      : !bun.empty()    ? "bun " + bun
                      : !deno.empty()   ? "deno " + deno
                                        : std::string("-"))
                  << (p.value("keep_running", false) ? "keep running  " : "") << state_line(p) << "\n";
        if (!text_of(p, "address").empty()) {
            std::cout << "  " << text_of(p, "address") << "\n";
        }
        std::cout << "  " << text_of(p, "path") << "\n";
    }
    return 0;
}

// One line per On project: its address, or what keeps it from running.
void print_served(const nlohmann::json& p) {
    const std::string address = text_of(p, "address");
    if (!address.empty()) {
        std::cout << "  " << std::left << std::setw(20) << text_of(p, "name") << address << "\n";
    } else {
        std::cout << "  " << std::left << std::setw(20) << text_of(p, "name") << state_line(p) << "\n";
    }
}

// A project's database as its server names it: the name it kept through a
// rename (D22), and MySQL's cut to fit its limits (D28). The service works it
// out again itself.
std::string server_database_of(floserver::core::ServiceClient& client, const std::string& name) {
    std::string database = floserver::core::project_database_name(name);
    std::string family;
    if (const auto listed = client.call("projects.list"); listed && listed->ok && listed->result.contains("projects")) {
        for (const auto& p : listed->result["projects"]) {
            if (text_of(p, "name") != name) {
                continue;
            }
            if (!text_of(p, "database_name").empty()) {
                database = text_of(p, "database_name");
            }
            // "mysql-8.4": the one it runs on, else the one its floserver.json asks for.
            std::string db = text_of(p, "database");
            if (db.empty() && p.contains("wants") && p["wants"].is_object()) {
                db = text_of(p["wants"], "database");
            }
            family = db.substr(0, db.find('-'));
        }
    }
    return floserver::core::server_database_name(database, family);
}

// What the web server says when something is wrong, and the HTTPS hint.
void print_web_notes(floserver::core::ServiceClient& client) {
    const auto web = client.call("web.status");
    if (!web || !web->ok) {
        return;
    }
    const auto& w = web->result;
    if (w.contains("error") && w["error"].is_string()) {
        std::cout << "Note: " << w["error"].get<std::string>() << "\n";
    }
    if (w["nginx"].contains("error") && w["nginx"]["error"].is_string()) {
        std::cout << "nginx: " << w["nginx"]["error"].get<std::string>() << "\n";
    }
    if (w["nginx"].value("running", false) && !w["nginx"].value("tls", false) && !w["nginx"].value("https_off", false)) {
        std::cout << "For https addresses, run: flo trust\n";
    }
}

// flo start [name]: FloServer and every project that's On, or turns one on.
int start(const std::vector<std::string>& args) {
    if (args.size() > 2) {
        std::cerr << "Usage: flo start [project]\n";
        return 2;
    }
    auto client = connect_or_start(std::chrono::seconds(60));
    if (!client) {
        return 1;
    }
    if (args.size() == 2) {
        const auto reply = client->call("projects.set", {{"name", args[1]}, {"on", true}});
        if (!reply || !reply->ok) {
            return print_refusal(reply);
        }
        print_served(reply->result);
        print_web_notes(*client);
        return text_of(reply->result, "address").empty() ? 1 : 0;
    }
    (void)client->call("web.reload");
    const auto list = client->call("projects.list");
    if (!list || !list->ok) {
        return print_refusal(list);
    }
    bool any = false;
    for (const auto& p : list->result["projects"]) {
        if (p.value("on", false)) {
            any = true;
            print_served(p);
        }
    }
    if (!any) {
        std::cout << "FloServer is running. No project is on yet: flo start <project>\n";
    }
    print_web_notes(*client);
    return 0;
}

// flo stop [name]: turns one project off, or stops everything.
int stop(const std::vector<std::string>& args) {
    if (args.size() > 2) {
        std::cerr << "Usage: flo stop [project]\n";
        return 2;
    }
    if (args.size() == 1) {
        return service({"service", "stop"});
    }
    auto client = connect_or_start(std::chrono::seconds(60));
    if (!client) {
        return 1;
    }
    const auto reply = client->call("projects.set", {{"name", args[1]}, {"on", false}});
    if (!reply || !reply->ok) {
        return print_refusal(reply);
    }
    std::cout << args[1] << " is off.\n";
    return 0;
}

int add_from_backup(const fs::path& zip, const std::string& name, std::optional<bool> install);

int add(const std::vector<std::string>& args, const std::vector<fs::path>& paths) {
    std::optional<fs::path> folder;
    std::optional<fs::path> backup_zip;
    std::string name;
    bool as_json = false;
    std::optional<bool> install;
    for (std::size_t i = 1; i < args.size(); ++i) {
        if (args[i] == "--name" && i + 1 < args.size()) {
            name = args[++i];
        } else if (args[i] == "--from-backup" && i + 1 < args.size()) {
            backup_zip = paths[++i];
        } else if (args[i] == "--no-install") {
            install = false;
        } else if (args[i] == "--install") {
            install = true;
        } else if (args[i] == "--json") {
            as_json = true;
        } else if (!folder && !args[i].starts_with("--")) {
            folder = paths[i];
        } else {
            std::cerr << "Usage: flo add [folder] [--name <name>] [--json]\n"
                      << "       flo add --from-backup <backup.zip> [--name <name>] [--install | --no-install]\n";
            return 2;
        }
    }
    if (backup_zip) {
        if (folder || as_json) {
            std::cerr << "Usage: flo add --from-backup <backup.zip> [--name <name>] [--install | --no-install]\n"
                      << "(the new project goes in the projects folder: see Settings → Folders)\n";
            return 2;
        }
        return add_from_backup(*backup_zip, name, install);
    }
    std::error_code ec;
    const fs::path dir = fs::absolute(folder.value_or(fs::current_path()), ec).lexically_normal();
    if (ec) {
        std::cerr << "Can't use that folder: " << floserver::core::error_text(ec) << "\n";
        return 1;
    }
    auto client = connect_or_start(std::chrono::seconds(15));
    if (!client) {
        return 1;
    }
    nlohmann::json params = {{"path", shown(dir)}};
    if (!name.empty()) {
        params["name"] = name;
    }
    const auto reply = client->call("projects.add", params);
    if (!reply || !reply->ok) {
        return print_refusal(reply);
    }
    if (as_json) {
        std::cout << reply->result.dump(2, ' ', false, nlohmann::json::error_handler_t::replace) << "\n";
        return 0;
    }
    std::cout << "Added " << text_of(reply->result, "name") << " (" << shown(dir) << ").\n";
    const std::string missing = missing_list(reply->result);
    if (!missing.empty()) {
        std::cout << "It needs " << missing << ". Install with: flo install <name> <version>\n";
    }
    return 0;
}

int remove_cmd(const std::vector<std::string>& args) {
    std::string name;
    bool drop = false;
    bool yes = false;
    bool bad = false;
    for (std::size_t i = 1; i < args.size(); ++i) {
        if (args[i] == "--drop-database") {
            drop = true;
        } else if (args[i] == "--yes" || args[i] == "-y") {
            yes = true;
        } else if (name.empty() && !args[i].starts_with("-")) {
            name = args[i];
        } else {
            bad = true;
        }
    }
    if (name.empty() || bad) {
        std::cerr << "Usage: flo remove <name> [--drop-database] [--yes]   (see your projects with: flo projects)\n";
        return 2;
    }
    // Dropping may start MariaDB or MySQL first (its first start sets it up).
    auto client = connect_or_start(drop ? std::chrono::seconds(200) : std::chrono::seconds(15));
    if (!client) {
        return 1;
    }
    if (drop && !yes) {
        // The service names the database itself; this is what it will be
        // (a renamed project keeps its own, D22).
        const std::string database = server_database_of(*client, name);
        std::cout << "Remove " << name << " from FloServer and delete its database " << database
                  << " and its user? This can't be undone. Its folder stays where it is. [y/N] " << std::flush;
        std::string answer;
        if (!std::getline(std::cin, answer) || (answer != "y" && answer != "Y" && answer != "yes")) {
            std::cout << "Nothing was removed.\n";
            return 1;
        }
    }
    nlohmann::json params = {{"name", name}};
    if (drop) {
        params["drop_database"] = true;
    }
    const auto reply = client->call("projects.remove", params);
    if (!reply || !reply->ok) {
        return print_refusal(reply);
    }
    const bool dropped = drop && reply->result.is_object() && reply->result.value("database_dropped", false);
    std::cout << name << " is no longer a FloServer project"
              << (dropped ? ", and its database is deleted" : drop ? " (it had no database to delete)" : "")
              << ". Its files are untouched.\n";
    return 0;
}

// Whether to install what a backup left out: as asked, else only for a
// backup made on this computer (the packages' own scripts run as you).
bool install_for(const nlohmann::json& inspected, std::optional<bool> asked) {
    if (asked) {
        return *asked;
    }
    if (inspected.value("made_here", false)) {
        return true;
    }
    if (inspected.contains("left_out") && inspected["left_out"].is_array() && !inspected["left_out"].empty()) {
        std::cout << "This backup was made on another computer, so the packages it left out aren't installed\n"
                  << "(installing runs the packages' own scripts as you). Add --install to install them.\n";
    }
    return false;
}

// Follows a backup job (backup.get) until it ends, a progress line on one
// line meanwhile; Ctrl+C asks for backup.cancel. The job's last answer, or
// nothing when the service stopped answering.
std::optional<nlohmann::json> follow_backup(floserver::core::ServiceClient& client, std::int64_t job) {
    (void)std::signal(SIGINT, on_interrupt);
    bool cancel_sent = false;
    std::size_t last_width = 0;
    std::size_t log_shown = 0;
    for (;;) {
        if (g_interrupted != 0 && !cancel_sent) {
            const auto cancelled = client.call("backup.cancel", {{"id", job}});
            cancel_sent = true;
            if (cancelled && cancelled->ok && !cancelled->result.value("cancelled", false)) {
                std::cout << "\rIt's replacing things now, so it can't be stopped; wait for it to finish.\n";
            }
        }
        const auto reply = client.call("backup.get", {{"id", job}});
        if (!reply || !reply->ok || !reply->result.is_object()) {
            std::cout << "\n";
            (void)print_refusal(reply);
            return std::nullopt;
        }
        const auto& j = reply->result;
        // Commands it runs (composer install...) and what they said, as they come.
        if (j.contains("log") && j["log"].is_array()) {
            const auto& log = j["log"];
            for (; log_shown < log.size(); ++log_shown) {
                const std::string line = log[log_shown].is_string() ? log[log_shown].get<std::string>() : "";
                const bool backup_step = j.value("kind", std::string()) == "backup" && !line.starts_with("$ ");
                if (!backup_step) {
                    if (last_width > 0) {
                        std::cout << "\r" << std::string(last_width, ' ') << "\r";
                        last_width = 0;
                    }
                    std::cout << line << "\n";
                }
            }
        }
        if (j.value("state", std::string()) != "running") {
            if (last_width > 0) {
                std::cout << "\r" << std::string(last_width, ' ') << "\r";
            }
            return j;
        }
        // The files as they go; the other steps are in the log already.
        const auto total = j.value("total_files", std::uint64_t{0});
        const std::string step = j.value("step", std::string());
        if (total == 0 || step.starts_with("$ ")) {
            std::this_thread::sleep_for(std::chrono::milliseconds(250));
            continue;
        }
        const std::string line =
            step + " " + std::to_string(j.value("files", std::uint64_t{0})) + " of " + std::to_string(total) + " files";
        std::cout << "\r" << line << std::string(last_width > line.size() ? last_width - line.size() : 0, ' ')
                  << std::flush;
        last_width = line.size();
        std::this_thread::sleep_for(std::chrono::milliseconds(250));
    }
}

int backup(const std::vector<std::string>& args, const std::vector<fs::path>& paths) {
    std::string name;
    std::optional<fs::path> to;
    bool database = true;
    bool bad = false;
    for (std::size_t i = 1; i < args.size(); ++i) {
        if (args[i] == "--to" && i + 1 < args.size()) {
            to = paths[++i];
        } else if (args[i] == "--no-database") {
            database = false;
        } else if (name.empty() && !args[i].starts_with("-")) {
            name = args[i];
        } else {
            bad = true;
        }
    }
    if (name.empty() || bad) {
        std::cerr << "Usage: flo backup <project> [--to <file.zip>] [--no-database]\n"
                  << "(vendor, node_modules and .venv are left out; composer, npm and pip bring them back)\n";
        return 2;
    }
    nlohmann::json params = {{"name", name}, {"database", database}};
    if (to) {
        std::error_code ec;
        const fs::path file = fs::absolute(*to, ec).lexically_normal();
        params["to"] = shown(file);
    }
    // Saving the database may start MariaDB or MySQL first.
    auto client = connect_or_start(std::chrono::seconds(200));
    if (!client) {
        return 1;
    }
    const auto started = client->call("backup.start", params);
    if (!started || !started->ok || !started->result.contains("job")) {
        return print_refusal(started);
    }
    const auto j = follow_backup(*client, started->result["job"].get<std::int64_t>());
    if (!j) {
        return 1;
    }
    const std::string state = j->value("state", std::string());
    if (state == "done") {
        std::cout << "Backed up " << name << ": " << j->value("file", std::string()) << " ("
                  << human_bytes(j->value("size", std::uint64_t{0})) << ")\n";
        return 0;
    }
    if (state == "cancelled") {
        std::cout << "Backup cancelled; nothing was saved.\n";
        return 130;
    }
    std::cerr << "The backup failed: " << j->value("error", std::string()) << "\n";
    return 1;
}

int restore(const std::vector<std::string>& args, const std::vector<fs::path>& paths) {
    std::string name;
    std::optional<fs::path> zip;
    bool files = true;
    bool database = true;
    std::optional<bool> install;
    bool yes = false;
    bool bad = false;
    for (std::size_t i = 1; i < args.size(); ++i) {
        if (args[i] == "--files-only") {
            database = false;
        } else if (args[i] == "--database-only") {
            files = false;
        } else if (args[i] == "--no-install") {
            install = false;
        } else if (args[i] == "--install") {
            install = true;
        } else if (args[i] == "--yes" || args[i] == "-y") {
            yes = true;
        } else if (name.empty() && !args[i].starts_with("-")) {
            name = args[i];
        } else if (!zip && !args[i].starts_with("-")) {
            zip = paths[i];
        } else {
            bad = true;
        }
    }
    if (name.empty() || !zip || bad || (!files && !database)) {
        std::cerr << "Usage: flo restore <project> <backup.zip> [--files-only | --database-only] [--install | --no-install]"
                     " [--yes]\n";
        return 2;
    }
    std::error_code ec;
    const fs::path file = fs::absolute(*zip, ec).lexically_normal();
    auto client = connect_or_start(std::chrono::seconds(200));
    if (!client) {
        return 1;
    }
    const auto info = client->call("backup.inspect", {{"file", shown(file)}});
    if (!info || !info->ok || !info->result.is_object()) {
        return print_refusal(info);
    }
    const bool has_database = info->result.value("database", false);
    if (!yes) {
        std::cout << "Restore " << name << " from the backup of " << info->result.value("date", std::string()) << "?\n";
        if (files) {
            std::cout << "  Its files are replaced; today's are moved to a folder beside it.\n";
        }
        if (database && has_database) {
            // Its own (a renamed project keeps its database's name).
            const std::string db = server_database_of(*client, name);
            std::cout << "  Its database " << db << " is replaced; today's is saved as a .sql next to the backup.\n";
        }
        std::cout << "  The project stops while it's restored, then starts again. [y/N] " << std::flush;
        std::string answer;
        if (!std::getline(std::cin, answer) || (answer != "y" && answer != "Y" && answer != "yes")) {
            std::cout << "Nothing was changed.\n";
            return 1;
        }
    }
    const auto started = client->call(
        "backup.restore",
        {{"name", name}, {"file", shown(file)}, {"files", files}, {"database", database && has_database}, {"install", files && install_for(info->result, install)}});
    if (!started || !started->ok || !started->result.contains("job")) {
        return print_refusal(started);
    }
    const auto j = follow_backup(*client, started->result["job"].get<std::int64_t>());
    if (!j) {
        return 1;
    }
    const std::string state = j->value("state", std::string());
    if (state == "done") {
        std::cout << name << " is restored from the backup.\n";
        if (j->contains("set_aside")) {
            std::cout << "Today's files are in " << j->value("set_aside", std::string()) << "\n";
        }
        if (j->contains("saved_database")) {
            std::cout << "Today's database is in " << j->value("saved_database", std::string()) << "\n";
        }
        return 0;
    }
    if (state == "cancelled") {
        std::cout << "Restore cancelled; nothing was changed.\n";
        return 130;
    }
    std::cerr << "The restore failed: " << j->value("error", std::string()) << "\n";
    return 1;
}

int add_from_backup(const fs::path& zip, const std::string& name, std::optional<bool> install) {
    std::error_code ec;
    const fs::path file = fs::absolute(zip, ec).lexically_normal();
    auto client = connect_or_start(std::chrono::seconds(200));
    if (!client) {
        return 1;
    }
    const auto info = client->call("backup.inspect", {{"file", shown(file)}});
    if (!info || !info->ok || !info->result.is_object()) {
        return print_refusal(info);
    }
    nlohmann::json params = {{"file", shown(file)}, {"install", install_for(info->result, install)}};
    if (!name.empty()) {
        params["name"] = name;
    }
    const auto started = client->call("projects.from_backup", params);
    if (!started || !started->ok || !started->result.contains("job")) {
        return print_refusal(started);
    }
    const std::string made = started->result.value("name", name);
    std::cout << "Making " << made << " in " << started->result.value("folder", std::string()) << "\n";
    const auto j = follow_backup(*client, started->result["job"].get<std::int64_t>());
    if (!j) {
        return 1;
    }
    const std::string state = j->value("state", std::string());
    if (state == "done") {
        std::cout << "Added " << made << " from the backup.\n";
        if (const auto list = client->call("projects.list"); list && list->ok && list->result.contains("projects")) {
            for (const auto& p : list->result["projects"]) {
                if (text_of(p, "name") == made) {
                    print_served(p);
                }
            }
        }
        return 0;
    }
    if (state == "cancelled") {
        std::cout << j->value("error", std::string("cancelled")) << "\n";
        return 130;
    }
    std::cerr << "It couldn't be made: " << j->value("error", std::string()) << "\n";
    return 1;
}

// Renames a project (D22): its address becomes https://<new>.localhost and
// the old one stops; its database keeps its name, so .env keeps working.
int rename_cmd(const std::vector<std::string>& args) {
    std::vector<std::string> names;
    bool folder = false;
    bool bad = false;
    for (std::size_t i = 1; i < args.size(); ++i) {
        if (args[i] == "--folder") {
            folder = true;
        } else if (!args[i].starts_with("-") && names.size() < 2) {
            names.push_back(args[i]);
        } else {
            bad = true;
        }
    }
    if (names.size() != 2 || bad) {
        std::cerr << "Usage: flo rename <name> <new name> [--folder]   (--folder: rename its folder too)\n";
        return 2;
    }
    auto client = connect_or_start(std::chrono::seconds(15));
    if (!client) {
        return 1;
    }
    const auto reply =
        client->call("projects.rename", {{"name", names[0]}, {"new_name", names[1]}, {"rename_folder", folder}});
    if (!reply || !reply->ok) {
        return print_refusal(reply);
    }
    const nlohmann::json& p = reply->result;
    std::cout << names[0] << " is now " << text_of(p, "name");
    if (const std::string address = text_of(p, "address"); !address.empty()) {
        std::cout << ": " << address;
    }
    std::cout << ".\n";
    if (folder && text_of(p, "path") != text_of(p, "old_path")) {
        std::cout << "Its folder is now " << text_of(p, "path") << ".\n";
    }
    const bool database = p.contains("database") ||
                          (p.contains("wants") && p["wants"].is_object() && p["wants"].contains("database"));
    if (database) {
        const std::string now = text_of(p, "database_name");
        const std::string before = text_of(p, "old_database_name");
        if (before.empty() || before == now) {
            std::cout << "Its database " << now << " and its user keep their names, so its .env keeps working.\n";
        } else {
            // MariaDB's own name (root): FloServer never made it, so it follows the new name.
            std::cout << "FloServer never makes a database called " << before << ", so its database is now " << now
                      << ".\n";
        }
    }
    return 0;
}

// The registered project folder that holds `here`, when the service is
// running and knows one. The CLI doesn't start the service just for this.
// `here` is `dir` or inside it. Windows compares paths without regard to
// case (c:\ and C:\ are the same folder).
bool is_inside(const fs::path& here, const fs::path& dir) {
#ifdef _WIN32
    auto lower = [](const fs::path& p) {
        std::wstring w = p.lexically_normal().native();
        if (!w.empty()) {
            CharLowerBuffW(w.data(), static_cast<DWORD>(w.size()));
        }
        return fs::path(w);
    };
    const fs::path inside = lower(here).lexically_relative(lower(dir));
#else
    const fs::path inside = here.lexically_relative(dir);
#endif
    return !inside.empty() && *inside.begin() != "..";
}

std::optional<fs::path> project_folder_for(const fs::path& here) {
    std::string error;
    auto client = floserver::core::ServiceClient::connect(floserver::core::ipc::default_instance(), error);
    if (!client) {
        return std::nullopt;
    }
    const auto reply = client->call("projects.list");
    if (!reply || !reply->ok || !reply->result.contains("projects")) {
        return std::nullopt;
    }
    std::error_code ec;
    const fs::path real_here = fs::weakly_canonical(here, ec);
    std::optional<fs::path> best;
    for (const auto& p : reply->result["projects"]) {
        const fs::path dir = floserver::core::path_from_utf8(text_of(p, "path"));
        if (is_inside(real_here, dir) && (!best || dir.native().size() > best->native().size())) {
            best = dir;
        }
    }
    return best;
}

// Sets one version in the project's floserver.json, keeping every other key
// and its order as it was. The file is the registered project's own when the
// current folder is inside one; otherwise the nearest one above, or a new one
// here. PHP also takes none (false: no PHP), newest (always PHP, the newest
// installed) and auto (no key: the folder decides).
int use(const std::vector<std::string>& args) {
    const bool redis_word = args.size() == 3 && args[1] == "redis" && (args[2] == "on" || args[2] == "off");
    if (args.size() != 3 || (args[1] != "php" && args[1] != "node" && args[1] != "bun" && args[1] != "deno" &&
                             args[1] != "python" && args[1] != "mariadb" && args[1] != "mysql" &&
                             args[1] != "postgresql" && !redis_word)) {
        std::cerr << "Usage: flo use <php|node|bun|deno|python|mariadb|mysql|postgresql> <version>   for example: flo use php 8.4\n"
                  << "       flo use php <none|newest|auto>   no PHP, always the newest PHP, or as the folder says\n"
                  << "       (a project has one JavaScript runtime: flo use bun 1.3 replaces its node or deno)\n"
                  << "       (and one database: flo use postgresql 18 replaces its mariadb or mysql, and so on)\n"
                  << "       flo use redis <on|off>   the shared Redis server for this project\n";
        return 2;
    }
    const bool php_word = args[1] == "php" && (args[2] == floserver::core::kPhpNone ||
                                               args[2] == floserver::core::kPhpNewest || args[2] == "auto");
    const auto version = floserver::core::Version::parse(args[2]);
    if (!version && !php_word && !redis_word) {
        std::cerr << "\"" << args[2] << "\" is not a version such as 8.4 or 8.4.27"
                  << (args[1] == "php" ? " (or none, newest or auto)" : "") << "\n";
        return 2;
    }
    const fs::path here = fs::current_path();
    const fs::path name = floserver::core::path_from_utf8(floserver::core::kProjectConfigFileName);
    fs::path file;
    bool registered = false;
    if (const auto project = project_folder_for(here)) {
        file = *project / name;
        registered = true;
    } else {
        file = floserver::core::find_project_config(here).value_or(here / name);
    }

    std::string error;
    const auto key = floserver::core::parse_config_key(args[1]);
    const std::optional<std::string> value = args[2] == "auto" && php_word ? std::nullopt : std::optional(args[2]);
    if (!key || !floserver::core::set_project_config_file_value(file.parent_path(), *key, args[1], value, error)) {
        std::cerr << shown(file) << ": " << error << "\n";
        return 1;
    }
    std::cout << shown(file) << ": " << args[1] << " " << (version && !redis_word ? version->to_string() : args[2]) << "\n";
    if (!registered) {
        std::cout << "(This folder isn't a FloServer project yet. Add it with: flo add)\n";
    }
    return 0;
}

std::optional<std::vector<std::uint8_t>> ca_der(const nlohmann::json& ca) {
    return floserver::core::from_base64(text_of(ca, "der"));
}

// Makes the CA (in the service) and adds it to the user's trust store here,
// in the foreground, because Windows asks the user to confirm.
int trust([[maybe_unused]] bool system) {
    auto client = connect_or_start(std::chrono::seconds(30));
    if (!client) {
        return 1;
    }
    const auto reply = client->call("certs.ensure_ca");
    if (!reply || !reply->ok || !reply->result.contains("ca")) {
        return print_refusal(reply);
    }
    const auto& ca = reply->result["ca"];
    const auto der = ca_der(ca);
    if (!der) {
        std::cerr << "FloServer sent a certificate that can't be read.\n";
        return 1;
    }
    const std::string name = text_of(ca, "common_name");
    switch (floserver::core::ca_trust_state(*der)) {
        case floserver::core::TrustState::Trusted:
#ifdef _WIN32
            std::cout << name << " is already trusted.\n";
            return 0;
#else
            break;  // Linux: a Firefox profile made since may still need it
#endif
        case floserver::core::TrustState::Unsupported:
            std::cout << "On this system, add " << text_of(ca, "path")
                      << " to your browser's or system's trusted certificates by hand.\n";
            return 1;
        case floserver::core::TrustState::NotTrusted:
            break;
    }
#ifdef _WIN32
    std::cout << "Adding " << name << " to your certificates.\n"
              << "Windows will ask you to confirm; the prompt names \"" << name << "\".\n"
              << "It can only sign localhost names, so it can't be used for any real website.\n";
#else
    // D36.7: the browsers' own stores (no password), then the system's if asked.
    std::cout << "Adding " << name << " to your browsers' certificates (Chrome, Chromium, Edge, Firefox).\n"
              << "It can only sign localhost names, so it can't be used for any real website.\n";
#endif
    bool cancelled = false;
    std::string error;
    const bool browsers = floserver::core::trust_ca(*der, cancelled, error);
#if defined(_WIN32) || defined(__APPLE__)
    if (!browsers) {
        std::cerr << (cancelled ? "Not added: you said no. Run flo trust again when you're ready.\n"
                                : "Not added: " + error + "\n");
        return 1;
    }
#else
    if (!browsers) {
        std::cerr << "Not added to the browsers: " << error << "\n";
    } else if (!error.empty()) {
        std::cout << "Note: not added to every browser store: " << error << ".\n";
    }
    if (system) {
        std::cout << "Adding it to the system's certificates too, for curl, PHP and Node: the system asks for your "
                     "password.\n";
        if (!floserver::core::trust_ca_system(*der, cancelled, error)) {
            std::cerr << "Not added to the system's certificates: " << error << ". Run flo trust --system again.\n";
            return 1;
        }
    }
    if (!browsers && !system) {
        return 1;
    }
#endif
    const auto web = client->call("web.reload");  // projects switch to https now
    const nlohmann::json nginx =
        web && web->ok && web->result.contains("nginx") ? web->result.at("nginx") : nlohmann::json::object();
    if (nginx.value("https_off", false)) {
        std::cout << "Done. HTTPS for projects is off in Settings > Ports & HTTPS; turn it on there for https addresses.\n";
    } else {
        // The https port nginx uses now (Settings > Ports & HTTPS may have chosen another).
        const auto port = nginx.contains("https_port") && nginx.at("https_port").is_number_unsigned()
                              ? nginx.at("https_port").get<unsigned>()
                              : 443U;
        std::cout << "Done. Browsers accept https://<project>.localhost" << (port == 443U ? "" : ":" + std::to_string(port))
                  << " now (restart a browser that was open).\n";
    }
#ifdef _WIN32
    std::cout << "Firefox: if it still warns, open about:config and set security.enterprise_roots.enabled to true.\n";
#elif !defined(__APPLE__)
    if (!system && !floserver::core::ca_in_system_store(*der)) {
        std::cout << "For curl, PHP and Node too: flo trust --system (asks for your password).\n";
    }
#endif
    return 0;
}

int untrust() {
    auto client = connect_or_start(std::chrono::seconds(30));
    if (!client) {
        return 1;
    }
    const auto status = client->call("certs.status");
    if (!status || !status->ok) {
        // A damaged CA can still be removed from disk; its store entry needs
        // the certificate, which we no longer have.
        if (status && status->error_code == "ca_damaged") {
            const auto removed = client->call("certs.remove");
            if (removed && removed->ok) {
                std::cout << "Removed the damaged certificate authority's files. If Windows still lists a "
                             "\"FloServer local CA\", remove it in certmgr.msc under Trusted Root Certification "
                             "Authorities.\n";
                return 0;
            }
        }
        return print_refusal(status);
    }
    const auto& ca = status->result["ca"];
    if (ca.is_object()) {
        const auto der = ca_der(ca);
        if (!der) {
            std::cerr << "FloServer sent a certificate that can't be read, so nothing was removed.\n";
            return 1;
        }
        bool cancelled = false;
        std::string error;
        if (!floserver::core::untrust_ca(*der, cancelled, error)) {
            std::cerr << (cancelled ? "Not removed: you said no.\n" : "Not removed: " + error + "\n");
            return 1;
        }
    }
    const auto removed = client->call("certs.remove");
    if (!removed || !removed->ok) {
        return print_refusal(removed);
    }
    std::cout << "FloServer's certificate authority and project certificates are removed.\n"
              << "Run flo trust to make a new one.\n";
    return 0;
}

// Names a new terminal finds somewhere else first (on Windows the machine's
// Path comes before the user's: a Node installed for all users wins).
void print_shadowed(const fs::path& dir) {
    namespace core = floserver::core;
    std::error_code ec;
    const fs::path real = fs::weakly_canonical(dir, ec);
    for (const std::string& name : core::shim_names()) {
        const auto found = core::first_on_path(name);
        if (found && fs::weakly_canonical(found->parent_path(), ec) != real) {
            std::cout << "  Note: " << name << " in a new terminal runs " << shown(*found)
                      << ", which comes first on the Path; FloServer's " << name << " is used only where that's removed.\n";
        }
    }
}

// flo autostart [on|off] (D36.12): FloServer started at login, off Windows
// (there it's the window's Settings → Start with Windows).
int autostart(const std::vector<std::string>& args) {
    namespace core = floserver::core;
#ifdef _WIN32
    (void)args;
    std::cout << "On Windows: FloServer's window, Settings → General → Start with Windows.\n";
    return 0;
#elif defined(__APPLE__)
    (void)args;
    std::cout << "Starting at login comes with FloServer's macOS app.\n";
    return 0;
#else
    const std::string action = args.size() > 1 ? args[1] : "";
    std::string error;
    if (action == "on") {
        const auto daemon = core::sibling_program("floserverd");
        std::error_code ec;
        if (!daemon || !fs::is_regular_file(*daemon, ec)) {
            std::cerr << "floserverd is missing next to this program.\n";
            return 1;
        }
        const auto change = core::enable_autostart(fs::absolute(*daemon, ec), error);
        if (change == core::AutostartChange::Failed) {
            std::cerr << "Can't set FloServer to start at login: " << error << "\n";
            return 1;
        }
        std::cout << (change == core::AutostartChange::Done ? "FloServer will start when you log in.\n"
                                                            : "FloServer already starts when you log in.\n");
        return 0;
    }
    if (action == "off") {
        const auto change = core::disable_autostart(error);
        if (change == core::AutostartChange::Failed) {
            std::cerr << error << "\n";
            return 1;
        }
        std::cout << "FloServer won't start at login" << (change == core::AutostartChange::Done ? "" : " (it didn't)")
                  << ". It still starts when flo or the window needs it.\n";
        return 0;
    }
    if (!action.empty()) {
        std::cerr << "Usage: flo autostart [on|off]\n";
        return 2;
    }
    std::cout << (core::autostart_enabled() ? "FloServer starts when you log in (flo autostart off to stop that).\n"
                                            : "FloServer doesn't start at login (flo autostart on to change that).\n");
    return 0;
#endif
}

#if !defined(_WIN32) && !defined(__APPLE__)
// Runs `program` with `args` in this terminal (its output shown as it comes)
// and waits for it: its exit code, or nothing if it couldn't run.
std::optional<int> run_here(const fs::path& program, const std::vector<std::string>& args) {
    std::vector<std::string> owned{program.string()};
    owned.insert(owned.end(), args.begin(), args.end());
    std::vector<char*> argv;
    argv.reserve(owned.size() + 1);
    for (std::string& a : owned) {
        argv.push_back(a.data());
    }
    argv.push_back(nullptr);
    pid_t pid = 0;
    if (posix_spawn(&pid, program.c_str(), nullptr, nullptr, argv.data(), environ) != 0) {
        return std::nullopt;
    }
    int status = 0;
    while (waitpid(pid, &status, 0) < 0) {
        if (errno != EINTR) {
            return std::nullopt;
        }
    }
    return WIFEXITED(status) ? std::optional<int>(WEXITSTATUS(status)) : std::nullopt;
}
#endif

// flo update [--check] (D36.13): the Linux package updates itself. The
// service checks the signed list and downloads the newer package (the
// window's updates.check, update_service.h); flo unpacks it beside the
// installed versions, checked against the list's SHA-256 once more, and runs
// its install.sh --update, which stops FloServer, switches app/current to
// the new version and starts it again.
int update(const std::vector<std::string>& args) {
    namespace core = floserver::core;
    const bool only_check = args.size() == 2 && args[1] == "--check";
    if (args.size() > 2 || (args.size() == 2 && !only_check)) {
        std::cerr << "Usage: flo update [--check]\n";
        return 2;
    }
#ifdef _WIN32
    std::cout << "On Windows, FloServer's window offers updates (Settings -> General -> Updates).\n";
    return 0;
#elif defined(__APPLE__)
    std::cout << "Updates come with FloServer's macOS app.\n";
    return 0;
#else
    // FloServer is the user's own: a root flo would start a root service
    // from the user's files and write root-owned files into their folder.
    if (geteuid() == 0) {
        std::cerr << "Run flo update as your own user, not root: FloServer lives in your home folder.\n";
        return 1;
    }
    const auto self = core::sibling_program("flo");
    const auto app = self ? core::package_app_folder(*self) : std::nullopt;
    if (!app && !only_check) {
        std::cerr << "This flo isn't from FloServer's Linux package (it runs from "
                  << (self ? shown(self->parent_path()) : std::string("an unknown folder"))
                  << "), so it can't update itself. flo update --check says whether there's a newer FloServer.\n";
        return 1;
    }
    const auto data = core::data_dir();
    if (!data) {
        std::cerr << "FloServer can't find its folder (HOME).\n";
        return 1;
    }
    // install.sh finds the data folder as FloServer does (XDG_DATA_HOME,
    // FLOSERVER_DATA_DIR): it must be the one this flo is installed in.
    std::error_code ec;
    if (app && fs::weakly_canonical(app->parent_path(), ec) != fs::weakly_canonical(*data, ec)) {
        std::cerr << "This flo is installed in " << shown(app->parent_path()) << ", but FloServer's folder is "
                  << shown(*data) << " here (XDG_DATA_HOME or FLOSERVER_DATA_DIR differs from when it was "
                  << "installed). Update from a terminal where they match.\n";
        return 1;
    }
    auto client = connect_or_start(std::chrono::seconds(15));
    if (!client) {
        return 1;
    }
    const auto started = client->call("updates.check");
    if (!started || !started->ok) {
        return print_refusal(started);
    }
    (void)std::signal(SIGINT, on_interrupt);
    std::size_t last_width = 0;
    const auto clear_line = [&] {
        if (last_width > 0) {
            std::cout << "\r" << std::string(last_width, ' ') << "\r" << std::flush;
            last_width = 0;
        }
    };
    nlohmann::json st;
    // The check runs in the service: done once its count of finished checks
    // reaches the one updates.check named.
    const auto wait_for =
        started->result.value("wait_for", started->result.value("checks", std::uint64_t{0}) + 1);
    bool cancelling = false;  // Ctrl+C during the download: cancelled, waiting for it to end
    for (;;) {
        if (g_interrupted != 0 && !cancelling) {
            const auto cancel = client->call("updates.cancel");
            if (!(cancel && cancel->ok && cancel->result.value("cancelled", false))) {
                // Nothing downloading yet: the service finishes its check on its own.
                clear_line();
                std::cout << "Stopped waiting; nothing was installed.\n";
                return 130;
            }
            cancelling = true;
        }
        const auto reply = client->call("updates.status");
        if (!reply || !reply->ok || !reply->result.is_object()) {
            std::cout << "\n";
            return print_refusal(reply);
        }
        st = reply->result;
        const std::string state = st.value("state", std::string());
        const bool finished = st.value("checks", std::uint64_t{0}) >= wait_for;
        if (only_check && state == "downloading" && !cancelling) {
            break;  // the answer is known: there's a newer one
        }
        std::string line;
        if (state == "downloading") {
            const auto done = st.value("done", std::uint64_t{0});
            const auto total = st.value("size", std::uint64_t{0});
            line = "Downloading FloServer " + st.value("version", std::string()) + ": " + human_bytes(done) + " of " +
                   human_bytes(total);
            if (total > 0) {
                line += " (" + std::to_string(done * 100 / total) + "%)";
            }
        } else if (!finished) {
            line = "Checking for a newer FloServer...";
        }
        if (line.empty()) {
            clear_line();
            break;
        }
        std::cout << "\r" << line << std::string(last_width > line.size() ? last_width - line.size() : 0, ' ')
                  << std::flush;
        last_width = line.size();
        std::this_thread::sleep_for(std::chrono::milliseconds(250));
    }
    clear_line();
    const std::string state = st.value("state", std::string());
    const std::string current = st.value("current", std::string(core::kVersion));
    if (cancelling) {
        std::cout << "Update cancelled.\n";
        return 130;
    }
    if (state == "failed") {
        std::cerr << "Can't update: " << st.value("error", std::string("the check failed")) << "\n";
        return 1;
    }
    if (state != "ready" && state != "downloading") {
        std::cout << "FloServer " << current << " is the newest.\n";
        return 0;
    }
    const std::string version = st.value("version", std::string());
    // x.y.z only (it names a file and a folder below), and newer than this one.
    const auto parsed = core::Version::parse(version);
    const auto mine = core::Version::parse(core::kVersion);
    if (!parsed || parsed->parts().size() != 3 || parsed->to_string() != version || !mine || !(*parsed > *mine)) {
        std::cerr << "Can't update: the service didn't name a newer FloServer.\n";
        return 1;
    }
    if (only_check) {
        std::cout << "FloServer " << version << " is available (you have " << current << "). "
                  << (state == "ready" ? "flo update installs it.\n"
                                       : "It's downloading in the background; flo update installs it.\n");
        return 0;
    }
    const auto sha = core::from_hex(st.value("sha256", std::string()));
    if (!sha || sha->size() != 32) {
        std::cerr << "Can't update: the service didn't say which file it downloaded.\n";
        return 1;
    }
    core::Sha256Digest digest{};
    std::copy(sha->begin(), sha->end(), digest.begin());
    // The file named as the service names it, not as its reply says.
    const fs::path file =
        core::updates_dir(*data) / core::UpdateService::file_name(version, core::kAppPlatformLinux);
    std::string error;
    std::cout << "Unpacking FloServer " << version << "...\n";
    const auto unpacked = core::unpack_package(file, digest, version, *app, error);
    if (!unpacked) {
        std::cerr << "Can't update: " << error << "\n";
        return 1;
    }
    client.reset();  // install.sh stops the service: nothing should hold it
    const auto code = run_here("/bin/sh", {core::path_to_utf8(*unpacked / "install.sh"), "--update"});
    fs::remove_all(*unpacked, ec);
    if (!code || *code != 0) {
        std::cerr << "The update didn't finish (see above).\n";
        return 1;
    }
    // The download has done its job: the service's next check clears it.
    fs::remove(file, ec);
    return 0;
#endif
}

// The terminal shims (D10): the folder, its programs, and the user's PATH.
int shims(const std::vector<std::string>& args) {
    namespace core = floserver::core;
    const auto data = core::data_dir();
    if (!data) {
        std::cerr << "FloServer can't find its folder (LOCALAPPDATA or HOME).\n";
        return 1;
    }
    const fs::path dir = core::shims_dir(*data);
    std::error_code ec;
    std::string error;
    const std::string action = args.size() > 1 ? args[1] : "";
    if (action == "install") {
        const auto shim = core::sibling_program("floserver-shim");
        if (!shim || !fs::is_regular_file(*shim, ec)) {
            std::cerr << "floserver-shim is missing next to this program.\n";
            return 1;
        }
        // One copy of the program in the folder; each name a hard link to
        // it (or a copy where links aren't possible): no extra disk space.
        // Files of a shim that's running can't be replaced on Windows, but
        // can be renamed: the old ones are put aside and removed next time.
        fs::create_directories(dir, ec);
        for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
            if (it->path().filename().native().find(fs::path(".old-").native()) != fs::path::string_type::npos) {
                std::error_code ignored;
                fs::remove(it->path(), ignored);
            }
        }
        ec.clear();
        const std::string suffix = ".old-" + std::to_string(core::current_pid());
        const auto put_aside = [&suffix](const fs::path& p) {
            std::error_code e;
            if (fs::exists(fs::symlink_status(p, e))) {
                fs::path aside = p;
                aside += suffix;
                fs::rename(p, aside, e);
                if (e) {
                    fs::remove(p, e);
                }
            }
        };
        const std::string exe = shim->extension().string();
        const fs::path base = dir / core::path_from_utf8("floserver-shim" + exe);
        put_aside(base);
        fs::copy_file(*shim, base, fs::copy_options::overwrite_existing, ec);
        if (ec) {
            std::cerr << "Can't write " << shown(base) << ": " << core::error_text(ec) << "\n";
            return 1;
        }
        for (const std::string& name : core::shim_names()) {
            const fs::path to = dir / core::path_from_utf8(name + exe);
            put_aside(to);
            ec.clear();
            fs::create_hard_link(base, to, ec);
            if (ec) {
                ec.clear();
                fs::copy_file(base, to, fs::copy_options::overwrite_existing, ec);
            }
            if (ec) {
                std::cerr << "Can't write " << shown(to) << ": " << core::error_text(ec) << "\n";
                return 1;
            }
        }
#ifdef _WIN32
        // Some Node tools look for npm.cmd and npx.cmd by name.
        for (const char* name : {"npm", "npx"}) {
            if (!core::write_file_atomically(dir / (std::string(name) + ".cmd"),
                                             std::string("@\"%~dp0") + name + ".exe\" %*\r\n", error)) {
                std::cerr << error << "\n";
                return 1;
            }
        }
#endif
        const auto change = core::add_to_user_path(dir, error);
        if (change == core::PathChange::Failed) {
            std::cerr << error << "\n";
            return 1;
        }
        std::cout << "Shims for php, node, npm, npx, composer, python, pip, bun, bunx and deno are in " << shown(dir) << "\n";
        if (change == core::PathChange::Unsupported) {
            std::cout << "Add this line to your shell's profile (~/.zshrc, ~/.bashrc):\n  export PATH=\""
                      << core::path_to_utf8(dir) << ":$PATH\"\n";
        } else {
#ifdef _WIN32
            std::cout << (change == core::PathChange::Done ? "Added to your Path. " : "Already on your Path. ")
                      << "New terminals use them; one open now needs restarting.\n";
#else
            // D36.11: a marked block in ~/.profile, ~/.bashrc, ~/.zshrc (and fish's conf.d).
            std::cout << (change == core::PathChange::Done ? "Added to your shell's start files (~/.profile, ~/.bashrc"
                                                           : "Already in your shell's start files (~/.profile, ~/.bashrc")
                      << "...). New terminals use them first.\n";
            if (!error.empty()) {
                std::cout << "Note: " << error << ".\n";
            }
#endif
#ifndef _WIN32
            if (core::on_process_path(dir))  // this terminal's PATH: the start files aren't read yet
#endif
                print_shadowed(dir);
        }
        return 0;
    }
    if (action == "remove") {
        const auto change = core::remove_from_user_path(dir, error);
        if (change == core::PathChange::Failed) {
            std::cerr << error << "\n";
            return 1;
        }
        fs::remove_all(dir, ec);
        if (ec) {
            std::cerr << "Taken off your Path, but " << shown(dir) << " can't be removed (" << core::error_text(ec)
                      << "; is a shim still running?).\n";
            return 1;
        }
        std::cout << "The shims are removed" << (change == core::PathChange::Done ? ", and taken off your Path" : "")
                  << ".\n";
        if (!error.empty()) {
            std::cout << "Note: " << error << ": take FloServer's lines out of it yourself.\n";
        }
        return 0;
    }
    if (!action.empty()) {
        std::cerr << "Usage: flo shims [install|remove]\n";
        return 2;
    }
    // What `php` (and the rest) would run here.
    std::cout << "Shims folder: " << shown(dir) << (core::on_user_path(dir) ? "  (on your Path)" : "  (not on your Path: flo shims install)")
              << "\n";
    if (core::on_user_path(dir)
#ifndef _WIN32
        && core::on_process_path(dir)
#endif
    ) {
        print_shadowed(dir);
    }
    for (const std::string& name : core::shim_names()) {
        const auto target = core::resolve_shim(name, fs::current_path(ec), *data, error);
        std::cout << "  " << std::left << std::setw(10) << name
                  << (target ? core::path_to_utf8(target->program) + (target->version.empty() ? "" : "  (" + target->version + ")")
                             : "-  " + error)
                  << "\n";
    }
    return 0;
}

int check(const fs::path& start) {
    const auto file = floserver::core::find_project_config(start);
    if (!file) {
        std::cerr << "No floserver.json found in " << shown(start) << " or the folders above it.\n";
        return 1;
    }
    const std::ifstream in(*file, std::ios::binary);
    if (!in) {
        std::cerr << "Can't read " << shown(*file) << "\n";
        return 1;
    }
    std::stringstream buffer;
    buffer << in.rdbuf();
    const auto result = parse_project_config(buffer.str());

    std::cout << shown(*file) << "\n";
    for (const auto& w : result.warnings) {
        std::cout << "  warning: " << (w.key.empty() ? "file" : w.key) << " " << w.message << "\n";
    }
    for (const auto& e : result.errors) {
        std::cout << "  error: " << (e.key.empty() ? "file" : e.key) << " " << e.message << "\n";
    }
    if (!result.config) {
        return 1;
    }
    const auto& c = *result.config;
    const std::string php = c.php                                              ? *c.php
                            : c.php_choice == floserver::core::PhpChoice::Off    ? std::string("none")
                            : c.php_choice == floserver::core::PhpChoice::Newest ? std::string("newest")
                                                                                 : std::string("default");
    const auto js = floserver::core::js_runtime(c);
    std::cout << "  php " << php << ", "
              << (js ? js->name : std::string("node")) << " " << (js ? js->version : std::string("default"))
              << ", database "
              << (c.database ? c.database->family + "-" + c.database->version : std::string("none"))
              << ", web " << (c.web == floserver::core::WebServer::Apache ? "apache" : "nginx")
              << ", root " << c.root << "\n";
    return 0;
}

// flo db: the MariaDB and MySQL servers and the projects using each.
// Shared sites (D19): flo shared [on|off|php <v>|web <apache|nginx>|dir <folder>].
int shared(const std::vector<std::string>& args) {
    nlohmann::json changes = nlohmann::json::object();
    if (args.size() == 2 && (args[1] == "on" || args[1] == "off")) {
        changes["on"] = args[1] == "on";
    } else if (args.size() == 3 && args[1] == "php") {
        changes["php"] = args[2] == "newest" ? nlohmann::json(nullptr) : nlohmann::json(args[2]);
    } else if (args.size() == 3 && args[1] == "web") {
        changes["web"] = args[2];
    } else if (args.size() == 3 && args[1] == "db") {
        // "11.4" is MariaDB's; "mysql-8.4" (or "mariadb-11.4") names the engine too (D28).
        const bool named = args[2].find('-') != std::string::npos;
        changes["database"] = args[2] == "none" ? nlohmann::json(nullptr)
                                                : nlohmann::json(named ? args[2] : "mariadb-" + args[2]);
    } else if ((args.size() == 2 || args.size() == 3) && args[1] == "login") {
        const bool show = args.size() == 3 && args[2] == "--show";
        if (args.size() == 3 && !show) {
            std::cerr << "Usage: flo shared login [--show]\n";
            return 2;
        }
        auto client = connect_or_start(std::chrono::seconds(120));
        if (!client) {
            return 1;
        }
        const auto reply = client->call("shared.login");
        if (!reply || !reply->ok) {
            return print_refusal(reply);
        }
        const auto& r = reply->result;
        std::cout << "Shared sites' database login:\n"
                  << "  host:     " << text_of(r, "host") << "\n"
                  << "  port:     " << r.value("port", 0) << "\n"
                  << "  user:     " << text_of(r, "user") << "\n"
                  << "  password: " << (show ? text_of(r, "password") : std::string("(hidden; add --show)")) << "\n"
                  << "  database: " << text_of(r, "database") << ", or any name starting with " << text_of(r, "prefix")
                  << " (it can create them)\n";
        return 0;
    } else if (args.size() == 3 && args[1] == "dir") {
        if (args[2] == "default") {
            changes["dir"] = nullptr;
        } else {
            std::error_code ec;
            const fs::path dir = fs::absolute(floserver::core::path_from_utf8(args[2]), ec);
            changes["dir"] = floserver::core::path_to_utf8(dir);
        }
    } else if (args.size() != 1) {
        std::cerr << "Usage: flo shared [on|off] | flo shared php <version|newest> | flo shared web <apache|nginx>"
                     " | flo shared dir <folder|default> | flo shared db <version|none> | flo shared login [--show]\n";
        return 2;
    }
    auto client = connect_or_start(std::chrono::seconds(60));
    if (!client) {
        return 1;
    }
    const auto reply = changes.empty() ? client->call("shared.get") : client->call("shared.set", changes);
    if (!reply || !reply->ok) {
        return print_refusal(reply);
    }
    const auto& r = reply->result;
    const bool on = r.value("on", false);
    std::cout << "Shared sites: " << (on ? "on" : "off") << "\n"
              << "  www folder: " << (r["dir"].is_string() ? r["dir"].get<std::string>() : std::string("(none)")) << "\n"
              << "  PHP:        " << (r.contains("php") ? r["php"].get<std::string>() : std::string("newest installed")) << "\n"
              << "  web server: " << text_of(r, "web") << "\n"
              << "  database:   " << (r.contains("database") ? r["database"].get<std::string>() : std::string("none"))
              << (r.contains("database") ? "  (flo shared login)" : "") << "\n";
    const auto& status = r.value("status", nlohmann::json());
    std::string address;
    if (status.is_object()) {
        address = text_of(status, "address");
        if (!address.empty()) {
            std::cout << "  address:    " << address << "/\n";
        }
        if (status.contains("missing")) {
            std::string missing;
            for (const auto& m : status["missing"]) {
                missing += (missing.empty() ? "" : ", ") + m.get<std::string>();
            }
            std::cout << "  needs:      " << missing << " (flo install ...)\n";
        }
        if (status.contains("problem")) {
            std::cout << "  problem:    " << text_of(status, "problem") << "\n";
        }
    }
    const auto& folders = r["folders"];
    if (on && folders.empty()) {
        std::cout << "\nThe www folder is empty. Put a folder with an index.php or index.html in it.\n";
    }
    if (!folders.empty()) {
        std::cout << "\n";
    }
    const std::string suffix = address.size() > std::string("http://localhost").size()
                                   ? address.substr(std::string("http://localhost").size())
                                   : std::string();
    for (const auto& f : folders) {
        const std::string name = text_of(f, "name");
        const std::string kind = text_of(f, "kind");
        std::cout << "  " << name;
        if (kind == "node" || kind == "python") {
            std::cout << "  (" << (kind == "node" ? "Node.js" : "Python")
                      << " app: it needs its own server; add it as a project: flo add)";
        } else if (!address.empty()) {
            std::cout << "  " << address << "/" << name << "/";
            if (f.contains("clash")) {
                std::cout << "  (" << name << ".localhost is the project " << text_of(f, "clash") << ")";
            } else if (f.value("host", false)) {
                std::cout << "  http://" << name << ".localhost" << suffix;
            }
        }
        std::cout << "\n";
    }
    return 0;
}

// Settings → PHP (D20) from the terminal:
//   flo php <series> [ext <name> on|off|default | ini <key> <value|default> | edit]
//   flo php <project> [ext <name> on|off|default | ini <key> <value|default>]
// A series is two numbers ("8.5"), which no project name can be.
int php(const std::vector<std::string>& args) {
    const auto usage = [] {
        std::cerr << "Usage: flo php <series|project> [ext <name> <on|off|default> | ini <key> <value|default>]"
                     " | flo php <series> edit\n"
                     "  for example: flo php 8.5 ini memory_limit 1G, flo php shop ext bcmath on\n";
        return 2;
    };
    if (args.size() < 2) {
        return usage();
    }
    const auto version = floserver::core::Version::parse(args[1]);
    const bool series = version && version->parts().size() == 2;
    nlohmann::json extensions = nlohmann::json::object();
    nlohmann::json ini = nlohmann::json::object();
    bool edit = false;
    if (args.size() == 5 && args[2] == "ext" && (args[4] == "on" || args[4] == "off" || args[4] == "default")) {
        if (args[4] == "default") {
            extensions[args[3]] = nullptr;
        } else if (series) {
            extensions[args[3]] = args[4] == "on";
        } else {
            extensions[args[3]] = args[4];
        }
    } else if (args.size() == 5 && args[2] == "ini") {
        ini[args[3]] = args[4] == "default" ? nlohmann::json(nullptr) : nlohmann::json(args[4]);
    } else if (args.size() == 3 && args[2] == "edit" && series) {
        edit = true;
    } else if (args.size() != 2) {
        return usage();
    }
    auto client = connect_or_start(std::chrono::seconds(60));
    if (!client) {
        return 1;
    }
    const bool change = !extensions.empty() || !ini.empty();
    if (edit) {
        const auto reply = client->call("php.custom_ini", {{"series", args[1]}});
        if (!reply || !reply->ok) {
            return print_refusal(reply);
        }
        std::cout << text_of(reply->result, "path") << "\n"
                  << "Your lines there are added after FloServer's settings in every php.ini for PHP " << args[1]
                  << ";\nPHP restarts with them within a few seconds of saving.\n";
        return 0;
    }
    if (series) {
        const auto reply = change ? client->call("php.set", {{"series", args[1]}, {"extensions", extensions}, {"ini", ini}})
                                  : client->call("php.get", {{"series", args[1]}});
        if (!reply || !reply->ok) {
            return print_refusal(reply);
        }
        const auto& r = reply->result;
        const auto& v = r.value("version", nlohmann::json());
        std::cout << "PHP " << text_of(r, "series")
                  << (v.is_string() ? " (" + v.get<std::string>() + " installed)" : std::string(" (not installed)")) << "\n";
        std::string on;
        std::string off;
        for (const auto& e : r["extensions"]) {
            const std::string name = text_of(e, "name") + (e.value("missing", false) ? " (missing)" : "");
            if (e.value("on", false)) {
                on += (on.empty() ? "" : " ") + name;
            } else {
                off += (off.empty() ? "" : " ") + name;
            }
        }
        std::cout << "  extensions on:  " << on << "\n";
        if (r.value("extensions_fixed", false)) {
            std::cout << "  (these come with this PHP build and can't be changed here)\n";
        } else if (!off.empty()) {
            std::cout << "  extensions off: " << off << "\n";
        }
        std::cout << "  php.ini:\n";
        const auto& changed = r["changed"];
        for (const auto& [key, value] : r["ini"].items()) {
            std::cout << "    " << std::left << std::setw(28) << key << value.get<std::string>()
                      << (changed.contains(key) ? "  (changed)" : "") << "\n";
        }
        std::cout << "  custom.ini:     " << text_of(r, "custom_ini")
                  << (r.value("custom_ini_exists", false) ? "" : " (none yet: flo php " + args[1] + " edit)") << "\n";
        std::string users;
        for (const auto& u : r["used_by"]) {
            const std::string n = u.get<std::string>();
            users += (users.empty() ? "" : ", ") + (n == "_shared" ? std::string("shared sites") : n);
        }
        std::cout << "  used by:        " << (users.empty() ? std::string("nothing") : users) << "\n";
        for (const auto& p : r.value("problems", nlohmann::json::array())) {
            std::cout << "  problem: " << p.get<std::string>() << "\n";
        }
        return 0;
    }
    nlohmann::json project;
    if (change) {
        const auto reply =
            client->call("projects.php", {{"name", args[1]}, {"extensions", extensions}, {"ini", ini}});
        if (!reply || !reply->ok) {
            return print_refusal(reply);
        }
        project = reply->result;
    } else {
        const auto reply = client->call("projects.list");
        if (!reply || !reply->ok) {
            return print_refusal(reply);
        }
        for (const auto& p : reply->result["projects"]) {
            if (text_of(p, "name") == args[1]) {
                project = p;
            }
        }
        if (project.is_null()) {
            std::cerr << "There's no project called " << args[1] << " (a PHP series is two numbers, such as 8.5)\n";
            return 1;
        }
    }
    const auto& wants = project.value("wants", nlohmann::json::object());
    std::string list;
    for (const auto& e : wants.value("extensions", nlohmann::json::array())) {
        list += (list.empty() ? "" : " ") + e.get<std::string>();
    }
    if (wants.contains("php") && wants.at("php").is_boolean()) {
        std::cout << text_of(project, "name") << ": PHP is off (\"php\": false in its floserver.json)\n";
    }
    const std::string wanted_php = text_of(wants, "php");
    std::cout << text_of(project, "name") << ": PHP " << (wanted_php.empty() || wanted_php == floserver::core::kPhpNewest ? std::string("default") : wanted_php)
              << "'s settings, with these changes (in its floserver.json):\n"
              << "  extensions: " << (list.empty() ? std::string("no changes") : list) << "\n"
              << "  php.ini:    " << (wants.contains("php_ini") ? "" : "no changes") << "\n";
    for (const auto& [key, value] : wants.value("php_ini", nlohmann::json::object()).items()) {
        std::cout << "    " << std::left << std::setw(28) << key << value.get<std::string>() << "\n";
    }
    return 0;
}

int db() {
    auto client = connect_or_start(std::chrono::seconds(60));
    if (!client) {
        return 1;
    }
    const auto reply = client->call("databases.list");
    if (!reply || !reply->ok) {
        return print_refusal(reply);
    }
    const auto& servers = reply->result["servers"];
    if (servers.empty()) {
        std::cout << "No database is in use. A project asks for one in its floserver.json: flo use mariadb 11.4 "
                     "(or flo use mysql 8.4)\n";
        return 0;
    }
    for (const auto& s : servers) {
        std::string projects;
        for (const auto& p : s["projects"]) {
            projects += (projects.empty() ? "" : ", ") + p.get<std::string>();
        }
        if (s.value("shared", false)) {
            projects += (projects.empty() ? "" : ", ") + std::string("shared sites");
        }
        std::cout << floserver::core::database_family_title(s.contains("family") ? text_of(s, "family") : "mariadb")
                  << " " << text_of(s, "version") << "  127.0.0.1:" << s.value("port", 0) << "  "
                  << text_of(s, "state") << (s.value("keep_running", false) ? " (keep running)" : "") << "  " << projects
                  << "\n";
        if (s.contains("error")) {
            std::cout << "  " << text_of(s, "error") << "\n";
        }
    }
    return 0;
}

// flo env [project] [--show] [--write]: a project's database settings as
// .env lines (the password hidden unless --show), or written into its .env.
int env(const std::vector<std::string>& args) {
    std::string name;
    bool show = false;
    bool write = false;
    for (std::size_t i = 1; i < args.size(); ++i) {
        if (args[i] == "--show") {
            show = true;
        } else if (args[i] == "--write") {
            write = true;
        } else if (name.empty() && !args[i].starts_with("-")) {
            name = args[i];
        } else {
            std::cerr << "Usage: flo env [project] [--show] [--write]\n";
            return 2;
        }
    }
    auto client = connect_or_start(std::chrono::seconds(180));  // the first time, MariaDB (MySQL) sets up its data folder
    if (!client) {
        return 1;
    }
    if (name.empty()) {
        const auto list = client->call("projects.list");
        if (!list || !list->ok) {
            return print_refusal(list);
        }
        std::error_code ec;
        const fs::path here = fs::weakly_canonical(fs::current_path(), ec);
        std::size_t best = 0;
        for (const auto& p : list->result["projects"]) {
            const fs::path dir = floserver::core::path_from_utf8(text_of(p, "path"));
            if (is_inside(here, dir) && dir.native().size() > best) {
                best = dir.native().size();
                name = text_of(p, "name");
            }
        }
        if (name.empty()) {
            std::cerr << "This folder isn't in a project. Name one: flo env <project>\n";
            return 2;
        }
    }
    // The first time can take a while: MariaDB (MySQL) sets up its data folder.
    auto reply = client->call("databases.login", {{"name", name}});
    if (reply && !reply->ok && reply->error_code == "no_database") {
        // No database: Mailpit's and Redis's lines alone, when there are any (D27, D30).
        const auto mail = client->call("mail.env", {{"name", name}});
        if (mail && mail->ok && mail->result.contains("env") && mail->result["env"].is_array() &&
            !mail->result["env"].empty()) {
            reply = mail;
        }
    }
    if (!reply || !reply->ok) {
        return print_refusal(reply);
    }
    const auto& r = reply->result;
    if (!r.contains("env")) {
        std::cerr << "The project's folder can't be found.\n";
        return 1;
    }
    std::vector<std::pair<std::string, std::string>> values;
    for (const auto& kv : r["env"]) {
        values.emplace_back(kv[0].get<std::string>(), kv[1].get<std::string>());
    }
    if (write) {
        const fs::path file = floserver::core::path_from_utf8(text_of(r, "env_file"));
        std::error_code ec;
        std::string text;
        if (fs::exists(file, ec)) {
            const auto old = floserver::core::read_small_file(file, std::size_t{1024} * 1024);
            if (!old) {
                std::cerr << "Can't read " << shown(file) << "\n";
                return 1;
            }
            text = *old;
        }
        std::string error;
        const bool existed = fs::exists(file, ec);
        const auto perms = existed ? fs::status(file, ec).permissions() : fs::perms::none;
        if (!floserver::core::write_file_atomically(file, floserver::core::update_env_text(text, values), error)) {
            std::cerr << error << "\n";
            return 1;
        }
#ifndef _WIN32
        // The file keeps who may read it; a new one is the user's only (it
        // holds a password). The project folder is left as it is.
        fs::permissions(file, existed ? perms : (fs::perms::owner_read | fs::perms::owner_write),
                        fs::perm_options::replace, ec);
#else
        (void)perms;
#endif
        std::cout << (r.contains("password") ? "Database settings" : "Mail settings") << " written to " << shown(file)
                  << "\n";
        return 0;
    }
    for (const auto& [key, value] : values) {
        std::string line = value;
        if (!show && key.ends_with("_PASSWORD")) {  // DB_PASSWORD, REDIS_PASSWORD
            line = "********   (flo env --show)";
        } else if (!show && key == "DATABASE_URL") {
            // mysql://user:<password>@host...: the password hidden, or all
            // of it when it isn't in that shape.
            const auto scheme = value.find("://");
            const auto colon = scheme == std::string::npos ? scheme : value.find(':', scheme + 3);
            const auto at = value.rfind('@');
            line = colon != std::string::npos && at != std::string::npos && colon < at
                       ? value.substr(0, colon + 1) + "********" + value.substr(at) + "   (flo env --show)"
                       : "********   (flo env --show)";
        }
        std::cout << key << "=" << line << "\n";
    }
    return 0;
}

// mail.status's "inbox_missing" names nginx: nothing serves the inbox until it's installed.
bool inbox_needs_nginx(const nlohmann::json& st) {
    const auto it = st.find("inbox_missing");
    if (it == st.end() || !it->is_array()) {
        return false;
    }
    for (const nlohmann::json& m : *it) {
        if (m.is_string() && m.get<std::string>() == "nginx") {
            return true;
        }
    }
    return false;
}

// True for http(s)://mail.localhost followed by '/', ':' or nothing: the
// only address `flo mail open` hands to the browser.
bool is_inbox_url(const std::string& url) {
    for (const char* start : {"http://mail.localhost", "https://mail.localhost"}) {
        const std::string_view s(start);
        if (url.starts_with(s) && (url.size() == s.size() || url[s.size()] == '/' || url[s.size()] == ':')) {
            return std::all_of(url.begin(), url.end(), [](char c) {
                return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == ':' || c == '/' || c == '.';
            });
        }
    }
    return false;
}

// Text from the service to print: no terminal escapes or other control
// characters, whatever Mailpit's log or an email held.
std::string printable(const nlohmann::json& j, const char* key) {
    return floserver::core::clean_error_text(text_of(j, key));
}

// A refusal's message, printed the same way.
int print_mail_refusal(const std::optional<floserver::core::protocol::Reply>& reply) {
    std::cerr << (reply ? floserver::core::clean_error_text(reply->error_message) : std::string("FloServer stopped answering."))
              << "\n";
    return 1;
}

// flo mail [open | test [address] | clear [--yes]]: Mailpit (D27).
int mail(const std::vector<std::string>& args) {
    const std::string what = args.size() > 1 ? args[1] : "";
    bool yes = false;
    std::string to;
    bool bad = !(what.empty() || what == "open" || what == "test" || what == "clear");
    for (std::size_t i = 2; i < args.size() && !bad; ++i) {
        if (what == "clear" && (args[i] == "--yes" || args[i] == "-y")) {
            yes = true;
        } else if (what == "test" && to.empty() && !args[i].starts_with("-")) {
            to = args[i];
        } else {
            bad = true;
        }
    }
    if (bad) {
        std::cerr << "Usage: flo mail | flo mail open | flo mail test [address] | flo mail clear [--yes]\n";
        return 2;
    }
    auto client = connect_or_start(std::chrono::seconds(60));
    if (!client) {
        return 1;
    }
    const auto status = client->call("mail.status");
    if (!status || !status->ok) {
        return print_mail_refusal(status);
    }
    const auto& st = status->result;
    if (!st.value("installed", false)) {
        std::cout << "Mailpit isn't installed. Install it with: flo install mailpit\n";
        return what.empty() ? 0 : 1;
    }
    const std::string url = printable(st, "inbox_url");
    if (what.empty()) {
        const std::string state = printable(st, "state");
        std::cout << "Mailpit " << printable(st, "version") << "  " << state << "\n"
                  << "  SMTP   127.0.0.1:" << st.value("smtp_port", 0) << "   (any user name and password)\n"
                  << "  Inbox  " << url;
        if (!st.value("inbox_served", false)) {
            if (st.contains("inbox_blocked_by")) {
                std::cout << "   (not served: the project " << printable(st, "inbox_blocked_by") << " has this address)";
            } else if (inbox_needs_nginx(st)) {
                std::cout << "   (not served: nginx isn't installed; flo install nginx)";
            } else {
                std::cout << "   (not served yet)";
            }
        }
        std::cout << "\n  Emails " << st.value("total", 0) << " (" << st.value("unread", 0) << " unread), "
                  << human_bytes(st.value("size_bytes", std::uint64_t{0})) << "\n";
        for (const char* key : {"error", "php_error"}) {
            if (st.contains(key)) {
                std::cout << "  " << printable(st, key) << "\n";
            }
        }
        return 0;
    }
    if (what == "open") {
        if (!st.value("inbox_served", false) || !is_inbox_url(url)) {
            std::cerr << "The inbox isn't served"
                      << (st.contains("inbox_blocked_by")
                              ? ": the project " + printable(st, "inbox_blocked_by") + " has the address mail.localhost"
                          : inbox_needs_nginx(st) ? std::string(": nginx isn't installed. Install it with: flo install nginx")
                                                  : std::string(" yet; try again in a few seconds"))
                      << "\n";
            return 1;
        }
#ifdef _WIN32
        const std::wstring wide(url.begin(), url.end());  // checked above: ASCII only
        const auto opened = reinterpret_cast<std::intptr_t>(
            ShellExecuteW(nullptr, L"open", wide.c_str(), nullptr, nullptr, SW_SHOWNORMAL));
        if (opened > 32) {
            std::cout << "Opened " << url << "\n";
            return 0;
        }
#endif
        std::cout << "Open " << url << " in your browser.\n";
        return 0;
    }
    if (what == "test") {
        // The first email may wait for Mailpit to start.
        nlohmann::json params = nlohmann::json::object();
        if (!to.empty()) {
            params["to"] = to;
        }
        const auto reply = client->call("mail.test", params);
        if (!reply || !reply->ok) {
            return print_mail_refusal(reply);
        }
        std::cout << "A test email is in the inbox: " << url << "\n";
        return 0;
    }
    if (!yes) {
        std::cout << "Delete all " << st.value("total", 0) << " emails in Mailpit's inbox? This can't be undone. [y/N] "
                  << std::flush;
        std::string answer;
        if (!std::getline(std::cin, answer) || (answer != "y" && answer != "Y" && answer != "yes")) {
            std::cout << "Nothing was deleted.\n";
            return 1;
        }
    }
    const auto reply = client->call("mail.clear");
    if (!reply || !reply->ok) {
        return print_mail_refusal(reply);
    }
    std::cout << "The inbox is empty.\n";
    return 0;
}

// flo redis [flush [--yes]]: the shared Redis server, Garnet (D30) or Valkey (D39).
int redis(const std::vector<std::string>& args) {
    const std::string what = args.size() > 1 ? args[1] : "";
    bool yes = false;
    bool bad = !(what.empty() || what == "flush");
    for (std::size_t i = 2; i < args.size() && !bad; ++i) {
        if (what == "flush" && (args[i] == "--yes" || args[i] == "-y")) {
            yes = true;
        } else {
            bad = true;
        }
    }
    if (bad) {
        std::cerr << "Usage: flo redis | flo redis flush [--yes]\n";
        return 2;
    }
    auto client = connect_or_start(std::chrono::seconds(60));
    if (!client) {
        return 1;
    }
    const auto status = client->call("redis.status", {{"projects", true}});  // with the projects that have Redis on
    if (!status || !status->ok) {
        return print_mail_refusal(status);
    }
    const auto& st = status->result;
    // Older services don't say: Garnet.
    const std::string runtime = st.value("server", std::string("garnet")) == "valkey" ? "valkey" : "garnet";
    const std::string server = runtime == "valkey" ? "Valkey" : "Garnet";
    if (!st.value("installed", false)) {
        std::cout << "Redis (" << server << ") isn't installed. Install it with: flo install " << runtime << "\n";
        return what.empty() ? 0 : 1;
    }
    if (what.empty()) {
        std::cout << "Redis (" << server << " " << printable(st, "version") << ")  " << printable(st, "state") << "\n"
                  << "  Address  127.0.0.1:" << st.value("port", 0) << "   (password: flo env --show, REDIS_PASSWORD)\n"
                  << "  Keys     " << st.value("keys", 0) << "\n";
        std::string names;
        if (st.contains("projects") && st["projects"].is_array()) {
            for (const auto& n : st["projects"]) {
                if (n.is_string()) {
                    names += (names.empty() ? "" : ", ") + floserver::core::clean_error_text(n.get<std::string>());
                }
            }
        }
        std::cout << "  Projects " << (names.empty() ? std::string("none has Redis on (flo use redis on)") : names) << "\n";
        if (st.contains("error")) {
            std::cout << "  " << printable(st, "error") << "\n";
        }
        if (st.contains("save_error")) {
            std::cout << "  " << server << "'s last save failed, so its data may not come back after it stops: "
                      << printable(st, "save_error") << "\n";
        }
        if (runtime == "garnet") {
            std::cout << "  Not supported by Garnet: streams (XADD, XREAD) and WAIT.\n";
        }
        return 0;
    }
    if (!yes) {
        std::cout << "Delete all " << st.value("keys", 0)
                  << " keys on the shared Redis server, for every project? This can't be undone. [y/N] " << std::flush;
        std::string answer;
        if (!std::getline(std::cin, answer) || (answer != "y" && answer != "Y" && answer != "yes")) {
            std::cout << "Nothing was deleted.\n";
            return 1;
        }
    }
    const auto reply = client->call("redis.flush");
    if (!reply || !reply->ok) {
        return print_mail_refusal(reply);
    }
    std::cout << "Redis is empty.\n";
    return 0;
}

// flo studio [project|folder]: opens a FloCMS project in FloCMS Studio (D14).
// A name is a project's; anything else is a folder; nothing is the project
// this folder is in, else this folder.
int studio(const std::vector<std::string>& args, const std::vector<fs::path>& paths) {
    if (args.size() > 2) {
        std::cerr << "Usage: flo studio [project|folder]\n";
        return 2;
    }
    std::error_code ec;
    std::optional<fs::path> folder;
    if (args.size() == 2) {
        const fs::path given = fs::absolute(paths[1], ec).lexically_normal();
        if (!ec && fs::is_directory(given, ec)) {
            folder = given;
        }
    }
    if (!folder) {
        // A project name (the service is started for it), or the project
        // this folder is in (asked only when the service already runs).
        std::string connect_error;
        auto client = args.size() == 2
                          ? connect_or_start(std::chrono::seconds(15))
                          : floserver::core::ServiceClient::connect(floserver::core::ipc::default_instance(),
                                                                    connect_error);
        if (client) {
            if (const auto list = client->call("projects.list"); list && list->ok) {
                const fs::path here = fs::weakly_canonical(fs::current_path(), ec);
                std::size_t best = 0;
                for (const auto& p : list->result["projects"]) {
                    const fs::path dir = floserver::core::path_from_utf8(text_of(p, "path"));
                    if (args.size() == 2 ? text_of(p, "name") == args[1]
                                         : is_inside(here, dir) && dir.native().size() > best) {
                        best = dir.native().size();
                        folder = dir;
                    }
                }
            }
        }
    }
    if (!folder && args.size() == 2) {
        std::cerr << args[1] << " isn't a project or a folder. See your projects with: flo projects\n";
        return 2;
    }
    if (!folder) {
        folder = fs::current_path(ec);
    }
    const std::string label = folder->filename().empty() ? shown(*folder) : shown(folder->filename());
    if (!floserver::core::is_flocms_project(*folder)) {
        std::cerr << label << " isn't a FloCMS project, so Studio can't open it.\n";
        return 1;
    }
    const auto program = floserver::core::find_studio();
    if (!program) {
        std::cerr << "FloCMS Studio isn't installed on this computer.\n";
        return 1;
    }
    std::string error;
    if (!floserver::core::open_in_studio(*program, *folder, error)) {
        std::cerr << "Couldn't open FloCMS Studio: " << error << "\n";
        return 1;
    }
    std::cout << "Opened " << label << " in FloCMS Studio.\n";
    return 0;
}

// What `flo mcp` asks of FloServer (D32): the service through its channel,
// started when it isn't running (as flo start does), and a project's
// floserver.json from the folder the service named. Messages go to stderr
// only: stdout carries the MCP messages and nothing else.
class McpBackend final : public floserver::core::mcp::Backend {
public:
    std::optional<floserver::core::protocol::Reply> call(const std::string& method, const nlohmann::json& params,
                                                         std::string& error) override {
        if (!floserver::core::mcp::read_only_method(method)) {
            error = method + " isn't a read-only request";
            return std::nullopt;
        }
        // Once more on a fresh connection when it broke (the service restarted, say).
        for (int attempt = 0; attempt < 2; ++attempt) {
            if (!client_ && !connect(error)) {
                return std::nullopt;
            }
            if (!client_) {
                return std::nullopt;
            }
            if (auto reply = client_->call(method, params)) {
                return reply;
            }
            client_.reset();
        }
        error = "it stopped answering";
        return std::nullopt;
    }

    std::optional<std::string> project_file(const fs::path& folder, std::string& why) override {
        return floserver::core::mcp::read_project_json(folder, why);
    }

private:
    // As connect_or_start(), with the reason kept for the tool's answer (and stderr).
    bool connect(std::string& why) {
        namespace core = floserver::core;
        const std::string instance = core::ipc::default_instance();
        const auto timeout = std::chrono::seconds(60);
        std::string error;
        client_ = core::ServiceClient::connect(instance, error, timeout);
        if (!client_ && error.empty()) {
            if (core::start_service(instance, error) == core::StartResult::Failed) {
                why = "it didn't start: " + (error.empty() ? std::string("no reason given") : error);
            } else {
                client_ = core::ServiceClient::connect(instance, error, timeout);
                if (!client_) {
                    why = "it started but can't be reached" + (error.empty() ? std::string() : ": " + error);
                }
            }
        } else if (!client_) {
            why = error;
        }
        if (!client_) {
            std::cerr << "FloServer: " << why << "\n";
        }
        return client_.has_value();
    }

    std::optional<floserver::core::ServiceClient> client_;
};

// One line of input without its newline; nothing at the end of input. A
// line longer than the limit is cut there and `too_long` is set (the rest of
// it is read and dropped).
std::optional<std::string> read_mcp_line(std::streambuf& in, bool& too_long) {
    using traits = std::char_traits<char>;
    std::string line;
    too_long = false;
    bool any = false;
    for (;;) {
        const traits::int_type c = in.sbumpc();
        if (traits::eq_int_type(c, traits::eof())) {
            return any ? std::optional<std::string>(std::move(line)) : std::nullopt;
        }
        any = true;
        if (traits::to_char_type(c) == '\n') {
            return line;
        }
        if (line.size() < floserver::core::mcp::kMaxLine) {
            line.push_back(traits::to_char_type(c));
        } else {
            too_long = true;
        }
    }
}

int mcp(const std::vector<std::string>& args) {
    if (args.size() > 1) {
        std::cerr << "Usage: flo mcp   (an AI coding tool starts it: claude mcp add floserver -- flo mcp)\n";
        return 2;
    }
#ifdef _WIN32
    // The bytes as they are: no CRLF for LF, no Ctrl+Z as the end.
    (void)_setmode(_fileno(stdin), _O_BINARY);
    (void)_setmode(_fileno(stdout), _O_BINARY);
#else
    (void)std::signal(SIGPIPE, SIG_IGN);  // the tool went away: writing fails, the loop ends
#endif
    McpBackend backend;
    floserver::core::mcp::Server server(backend);
    std::streambuf* in = std::cin.rdbuf();
    bool too_long = false;
    while (auto line = read_mcp_line(*in, too_long)) {
        std::optional<std::string> reply;
        if (too_long) {
            reply = R"({"jsonrpc":"2.0","id":null,"error":{"code":-32700,"message":"Parse error: the message is too long"}})";
        } else {
            reply = server.handle_line(*line);
        }
        if (reply) {
            std::cout << *reply << '\n' << std::flush;
            if (!std::cout) {
                return 0;  // nobody reads any more
            }
        }
    }
    return 0;
}

int run_command(const std::vector<std::string>& args, const std::vector<fs::path>& paths) {
    if (args.empty() || args[0] == "help" || args[0] == "--help" || args[0] == "-h") {
        print_help(std::cout);
        return 0;
    }
    if (args[0] == "version" || args[0] == "--version") {
        std::cout << "FloServer " << floserver::core::kVersion << "\n";
        return 0;
    }
    if (args[0] == "status") {
        if (args.size() > 2 || (args.size() == 2 && args[1] != "--json")) {
            std::cerr << "Usage: flo status [--json]\n";
            return 2;
        }
        return status(args.size() == 2);
    }
    if (args[0] == "start") {
        return start(args);
    }
    if (args[0] == "stop") {
        return stop(args);
    }
    if (args[0] == "service") {
        return service(args);
    }
    if (args[0] == "runtimes") {
        return runtimes(args);
    }
    if (args[0] == "install") {
        return install(args);
    }
    if (args[0] == "uninstall") {
        return uninstall(args);
    }
    if (args[0] == "projects") {
        return projects(args);
    }
    if (args[0] == "studio") {
        return studio(args, paths);
    }
    if (args[0] == "add") {
        return add(args, paths);
    }
    if (args[0] == "remove") {
        return remove_cmd(args);
    }
    if (args[0] == "backup") {
        return backup(args, paths);
    }
    if (args[0] == "restore") {
        return restore(args, paths);
    }
    if (args[0] == "rename") {
        return rename_cmd(args);
    }
    if (args[0] == "use") {
        return use(args);
    }
    if (args[0] == "trust" && (args.size() == 1 || (args.size() == 2 && args[1] == "--system"))) {
        return trust(args.size() == 2);
    }
    if (args[0] == "untrust" && args.size() == 1) {
        return untrust();
    }
    if (args[0] == "shared") {
        return shared(args);
    }
    if (args[0] == "php") {
        return php(args);
    }
    if (args[0] == "db" && args.size() == 1) {
        return db();
    }
    if (args[0] == "env") {
        return env(args);
    }
    if (args[0] == "mail") {
        return mail(args);
    }
    if (args[0] == "redis") {
        return redis(args);
    }
    if (args[0] == "shims") {
        return shims(args);
    }
    if (args[0] == "autostart") {
        return autostart(args);
    }
    if (args[0] == "update") {
        return update(args);
    }
    if (args[0] == "check") {
        return check(paths.size() > 1 ? paths[1] : fs::current_path());
    }
    if (args[0] == "mcp") {
        return mcp(args);
    }
    std::cerr << "Unknown command: " << args[0] << "\n\n";
    print_help(std::cerr);
    return 2;
}

// Nothing a command does may end the program with an unhandled exception.
int run(const std::vector<std::string>& args, const std::vector<fs::path>& paths) noexcept {
    try {
        return run_command(args, paths);
    } catch (const std::exception& e) {
        std::cerr << "FloServer: unexpected error: " << e.what() << "\n";
    } catch (...) {
        std::cerr << "FloServer: unexpected error\n";
    }
    return 1;
}

}  // namespace

#ifdef _WIN32
int wmain(int argc, wchar_t** argv) {
    SetConsoleOutputCP(CP_UTF8);
    std::vector<std::string> args;
    std::vector<fs::path> paths;
    for (int i = 1; i < argc; ++i) {
        paths.emplace_back(argv[i]);
        args.push_back(shown(paths.back()));
    }
    return run(args, paths);
}
#else
int main(int argc, char** argv) {
    const std::vector<std::string> args(argv + 1, argv + argc);
    const std::vector<fs::path> paths(args.begin(), args.end());
    return run(args, paths);
}
#endif
