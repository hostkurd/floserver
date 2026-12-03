#pragma once

// The shims folder on the user's PATH (D10). On Windows: the user's own Path
// (HKCU\Environment, no admin rights), with other programs told it changed;
// new terminals see it. Windows puts the machine-wide Path before the user's,
// so a program installed for all users (C:\Program Files\nodejs) is still
// found first: first_on_path() says which one a new terminal finds.
// Elsewhere (D36.11): a marked block in the user's shell start files
// (~/.profile, ~/.bashrc, ~/.zshrc, and fish's conf.d when fish is used)
// puts the folder first on PATH; removing it takes exactly that block out.

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace floserver::core {

enum class PathChange : std::uint8_t { Done, AlreadyDone, Unsupported, Failed };

[[nodiscard]] PathChange add_to_user_path(const std::filesystem::path& dir, std::string& error);
[[nodiscard]] PathChange remove_from_user_path(const std::filesystem::path& dir, std::string& error);
// True when `dir` is on the user's saved Path (Windows), or on this
// process's PATH or in the shell start files (elsewhere).
[[nodiscard]] bool on_user_path(const std::filesystem::path& dir);

// Whether `dir` is on this process's PATH (not the saved one).
[[nodiscard]] bool on_process_path(const std::filesystem::path& dir);

// The program a new terminal runs for `name` ("node"): the machine's Path,
// then the user's, each folder tried with PATHEXT's endings (Windows); this
// process's PATH elsewhere.
[[nodiscard]] std::optional<std::filesystem::path> first_on_path(const std::string& name);

// D36.11: the start files `home`'s shells read, and the block for `dir` in
// each. Exposed for tests; add_to_user_path() and the rest use $HOME.
struct ShellFile {
    std::filesystem::path file;
    bool fish = false;  // its own file and syntax
};
[[nodiscard]] std::vector<ShellFile> shell_files(const std::filesystem::path& home, bool mac);
[[nodiscard]] std::string shell_block(const std::filesystem::path& dir, bool fish);
// A file that can't be read or written is left, the others done: Done
// (or AlreadyDone) with `error` naming it; Failed when none could be.
[[nodiscard]] PathChange add_to_shell_files(const std::filesystem::path& home, const std::filesystem::path& dir, bool mac,
                                            std::string& error);
[[nodiscard]] PathChange remove_from_shell_files(const std::filesystem::path& home, std::string& error);
// Whether ~/.profile has the block for `dir`.
[[nodiscard]] bool in_shell_files(const std::filesystem::path& home, const std::filesystem::path& dir);

// A Path value with `dir` added at the front or taken out; entries compared
// without case and trailing '\' (Windows' rules). Exposed for tests.
[[nodiscard]] std::wstring path_with(const std::wstring& path, const std::wstring& dir);
[[nodiscard]] std::wstring path_without(const std::wstring& path, const std::wstring& dir);
[[nodiscard]] bool path_has(const std::wstring& path, const std::wstring& dir);

}  // namespace floserver::core
