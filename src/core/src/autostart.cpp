#include "floserver/core/autostart.h"

#include "floserver/core/paths.h"
#include "floserver/core/process.h"
#include "floserver/core/user_path.h"

#include <chrono>
#include <utility>
#include <vector>

namespace floserver::core {

namespace fs = std::filesystem;
using namespace std::chrono_literals;

namespace {


// A path in a systemd unit's ExecStart: quoted, with \ and " escaped, and %
// (a unit specifier) doubled.
std::string unit_quoted(const std::string& text) {
    std::string out = "\"";
    for (const char c : text) {
        if (c == '"' || c == '\\') {
            out += '\\';
        }
        out += c;
        if (c == '%') {
            out += '%';
        }
    }
    return out + "\"";
}

// A path in a desktop entry's Exec: quoted, with the characters its
// specification says to escape.
std::string desktop_quoted(const std::string& text) {
    std::string out = "\"";
    for (const char c : text) {
        // Escaped once for the quoting and again for the file's string rules:
        // \ becomes \\\\, the others \\ and themselves.
        if (c == '\\') {
            out += R"(\\\\)";
            continue;
        }
        if (c == '"' || c == '`' || c == '$') {
            out += "\\\\";
        }
        out += c;
        if (c == '%') {
            out += '%';
        }
    }
    return out + "\"";
}

#if !defined(_WIN32) && !defined(__APPLE__)
constexpr const char* kUnit = "floserver.service";

fs::path unit_file() { return config_home() / "systemd" / "user" / kUnit; }
fs::path desktop_file() { return config_home() / "autostart" / "floserver.desktop"; }

// systemctl --user, when this user has a systemd user manager: its exit code.
std::optional<int> systemctl(const std::vector<std::string>& args, std::string& error) {
    const auto program = first_on_path("systemctl");
    if (!program) {
        error = "systemctl isn't on the PATH";
        return std::nullopt;
    }
    std::vector<std::string> all = {"--user"};
    all.insert(all.end(), args.begin(), args.end());
    return run_and_wait(*program, all, 30s, error);
}

bool has_systemd_user(std::string& error) {
    const auto code = systemctl({"show-environment"}, error);
    return code && *code == 0;
}
#endif

}  // namespace

fs::path config_home() {
    if (const auto xdg = get_env("XDG_CONFIG_HOME"); xdg && !xdg->empty() && xdg->front() == '/') {
        return path_from_utf8(*xdg);
    }
    if (const auto home = get_env("HOME"); home && !home->empty()) {
        return path_from_utf8(*home) / ".config";
    }
    return {};
}

std::string systemd_unit_text(const fs::path& daemon, const std::vector<std::pair<std::string, std::string>>& env) {
    std::string t;
    t += "# Written by FloServer (flo autostart on); flo autostart off removes it.\n";
    t += "[Unit]\n";
    t += "Description=FloServer, the local web server for development\n";
    // A copy that fails at every start stops trying after 3 in 2 minutes.
    t += "StartLimitIntervalSec=120\n";
    t += "StartLimitBurst=3\n";
    t += "\n[Service]\n";
    t += "Type=simple\n";
    // The user's own settings, as flo sees them (the user manager has its own).
    for (const auto& [name, value] : env) {
        std::string pair = name;
        pair += '=';
        pair += value;
        t += "Environment=" + unit_quoted(pair) + "\n";
    }
    t += "ExecStart=" + unit_quoted(path_to_utf8(daemon)) + " --spawned\n";
    // A crash brings it back; "flo service stop" (exit 0) leaves it stopped.
    t += "Restart=on-failure\n";
    t += "RestartSec=5\n";
    t += "\n[Install]\n";
    t += "WantedBy=default.target\n";
    return t;
}

std::string desktop_entry_text(const fs::path& daemon) {
    std::string t;
    t += "# Written by FloServer (flo autostart on); flo autostart off removes it.\n";
    t += "[Desktop Entry]\n";
    t += "Type=Application\n";
    t += "Name=FloServer\n";
    t += "Comment=The local web server for development\n";
    t += "Exec=" + desktop_quoted(path_to_utf8(daemon)) + " --spawned\n";
    t += "Terminal=false\n";
    t += "NoDisplay=true\n";
    t += "X-GNOME-Autostart-enabled=true\n";
    return t;
}

AutostartChange enable_autostart(const fs::path& daemon, std::string& error) {
#if defined(_WIN32) || defined(__APPLE__)
    (void)daemon;
    (void)error;
    return AutostartChange::Unsupported;
#else
    if (config_home().empty()) {
        error = "HOME isn't set";
        return AutostartChange::Failed;
    }
    // systemd refuses an ExecStart program with these in its path.
    const std::string where = path_to_utf8(daemon);
    if (where.find_first_of("\"'\\\n") != std::string::npos) {
        error = "FloServer's folder has a quote or a backslash in its path, which systemd can't start: " + where;
        return AutostartChange::Failed;
    }
    std::string why;
    if (has_systemd_user(why)) {
        std::vector<std::pair<std::string, std::string>> env;
        for (const char* name : {"PATH", "FLOSERVER_DATA_DIR", "FLOSERVER_INSTANCE"}) {
            if (const auto value = get_env(name); value && !value->empty() &&
                value->find_first_of("\n\r") == std::string::npos) {
                env.emplace_back(name, *value);
            }
        }
        const std::string text = systemd_unit_text(daemon, env);
        const bool same = read_small_file(unit_file(), std::size_t{64} * 1024) == text;
        std::error_code ec;
        fs::create_directories(unit_file().parent_path(), ec);
        if (!same && !write_file_atomically(unit_file(), text, error)) {
            return AutostartChange::Failed;
        }
        const auto enabled = systemctl({"is-enabled", kUnit}, why);
        if (same && enabled && *enabled == 0) {
            return AutostartChange::AlreadyDone;
        }
        if (const auto code = systemctl({"daemon-reload"}, error); !code || *code != 0) {
            error = error.empty() ? "systemctl --user daemon-reload failed" : error;
            return AutostartChange::Failed;
        }
        if (const auto code = systemctl({"enable", kUnit}, error); !code || *code != 0) {
            error = error.empty() ? "systemctl --user enable floserver.service failed" : error;
            return AutostartChange::Failed;
        }
        std::error_code ignored;
        fs::remove(desktop_file(), ignored);  // one way only
        return AutostartChange::Done;
    }
    const std::string text = desktop_entry_text(daemon);
    if (read_small_file(desktop_file(), std::size_t{64} * 1024) == text) {
        return AutostartChange::AlreadyDone;
    }
    std::error_code ec;
    fs::create_directories(desktop_file().parent_path(), ec);
    return write_file_atomically(desktop_file(), text, error) ? AutostartChange::Done : AutostartChange::Failed;
#endif
}

AutostartChange disable_autostart(std::string& error) {
#if defined(_WIN32) || defined(__APPLE__)
    (void)error;
    return AutostartChange::Unsupported;
#else
    if (config_home().empty()) {
        error = "HOME isn't set";
        return AutostartChange::Failed;
    }
    bool changed = false;
    std::error_code ec;
    if (fs::exists(unit_file(), ec)) {
        std::string why;
        const bool systemd = has_systemd_user(why);
        if (systemd) {
            (void)systemctl({"disable", kUnit}, why);  // it may be disabled already
        }
        // Without a user manager to ask: its link in default.target.wants too.
        fs::remove(config_home() / "systemd" / "user" / "default.target.wants" / kUnit, ec);
        fs::remove(unit_file(), ec);
        if (ec) {
            error = "can't remove " + path_to_utf8(unit_file()) + ": " + ec.message();
            return AutostartChange::Failed;
        }
        if (systemd) {
            (void)systemctl({"daemon-reload"}, why);
        }
        changed = true;
    }
    if (fs::exists(desktop_file(), ec)) {
        fs::remove(desktop_file(), ec);
        if (ec) {
            error = "can't remove " + path_to_utf8(desktop_file()) + ": " + ec.message();
            return AutostartChange::Failed;
        }
        changed = true;
    }
    return changed ? AutostartChange::Done : AutostartChange::AlreadyDone;
#endif
}

bool autostart_enabled() {
#if defined(_WIN32) || defined(__APPLE__)
    return false;
#else
    std::error_code ec;
    if (config_home().empty()) {
        return false;
    }
    if (fs::exists(unit_file(), ec)) {
        std::string why;
        const auto enabled = systemctl({"is-enabled", kUnit}, why);
        return enabled && *enabled == 0;
    }
    return fs::exists(desktop_file(), ec);
#endif
}

}  // namespace floserver::core
