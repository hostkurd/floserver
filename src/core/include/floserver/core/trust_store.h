#pragma once

// The user's trust store (D7): where the local CA is added so browsers accept
// the project certificates.
//
// Windows: the current user's "Root" store, no admin rights. Adding or
// removing a root makes Windows show its own security prompt, so these are
// called from the CLI or the window, never from the background service.
// Linux (D36.7): the user's own browser stores, no root: Chromium's NSS
// shared database (~/.pki/nssdb when it exists, else
// ~/.local/share/pki/nssdb) and each Firefox profile's, through NSS's
// certutil (libnss3-tools); when it's missing, the error says what to
// install. trust_ca_system() also adds it to the system's store (curl, PHP,
// Node) through pkexec, which asks for the password.
// macOS: not done yet (with its app, D36).

#include <cstdint>
#include <filesystem>
#include <span>
#include <string>
#include <vector>

namespace floserver::core {

enum class TrustState : std::uint8_t { Trusted, NotTrusted, Unsupported };

[[nodiscard]] TrustState ca_trust_state(std::span<const std::uint8_t> certificate_der);

// Adds the CA. False with `error` when the user said no or it failed;
// `cancelled` is set when the user said no.
[[nodiscard]] bool trust_ca(std::span<const std::uint8_t> certificate_der, bool& cancelled, std::string& error);

// Linux: also the system's store, through pkexec (the system's password
// prompt; `cancelled` when the user says no). Elsewhere: false with `error`.
[[nodiscard]] bool trust_ca_system(std::span<const std::uint8_t> certificate_der, bool& cancelled, std::string& error);
// Linux: whether the system's store has it (FloServer's file there).
[[nodiscard]] bool ca_in_system_store(std::span<const std::uint8_t> certificate_der);

// Linux details, exposed for tests: the NSS databases under `home` the CA
// goes into (Chromium's, made when there's none; each Firefox profile with
// a cert9.db), and the name it has there ("FloServer local CA <first 16 hex
// of its SHA-256>"), which tells FloServer's CAs apart.
struct NssDatabase {
    std::filesystem::path dir;
    bool chromium = false;  // made when missing
};
[[nodiscard]] std::vector<NssDatabase> nss_databases(const std::filesystem::path& home);
[[nodiscard]] std::string nss_nickname(std::span<const std::uint8_t> certificate_der);
// What to install for certutil on this distribution (/etc/os-release's ID
// and ID_LIKE): "sudo apt install libnss3-tools", ...
[[nodiscard]] std::string certutil_install_hint(const std::string& os_release_text);

// Removes the CA (Linux: from the browser stores, and the system's store
// through pkexec when it's there). True when it's gone (or was never there).
[[nodiscard]] bool untrust_ca(std::span<const std::uint8_t> certificate_der, bool& cancelled, std::string& error);

}  // namespace floserver::core
