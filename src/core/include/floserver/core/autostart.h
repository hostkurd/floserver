#pragma once

// Starting FloServer with the computer off Windows (D36.12). Windows' Run
// key stays in the window's Settings.
//
// Linux: a systemd user service, ~/.config/systemd/user/floserver.service
// (Restart=on-failure, so a crash brings it back; "flo service stop" ends it
// cleanly and it stays stopped until the next login), enabled with
// systemctl --user. Without systemd: an XDG autostart entry,
// ~/.config/autostart/floserver.desktop, run when the desktop starts.
// macOS: not yet (a LaunchAgent comes with the macOS app).

#include <cstdint>
#include <filesystem>
#include <string>
#include <utility>
#include <vector>

namespace floserver::core {

enum class AutostartChange : std::uint8_t { Done, AlreadyDone, Unsupported, Failed };

// $XDG_CONFIG_HOME, else ~/.config; empty when neither is known.
[[nodiscard]] std::filesystem::path config_home();

// The files' text, for `daemon` (floserverd's absolute path). Exposed for tests.
// `env`: set for the service (the user's PATH, FLOSERVER_DATA_DIR...), since
// systemd's user manager has its own environment.
[[nodiscard]] std::string systemd_unit_text(const std::filesystem::path& daemon,
                                            const std::vector<std::pair<std::string, std::string>>& env = {});
[[nodiscard]] std::string desktop_entry_text(const std::filesystem::path& daemon);

[[nodiscard]] AutostartChange enable_autostart(const std::filesystem::path& daemon, std::string& error);
[[nodiscard]] AutostartChange disable_autostart(std::string& error);
[[nodiscard]] bool autostart_enabled();

}  // namespace floserver::core
