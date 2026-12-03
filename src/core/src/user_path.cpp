#include "floserver/core/user_path.h"

#include "floserver/core/paths.h"
#include "floserver/core/process.h"

#include <algorithm>
#include <cwctype>
#include <fstream>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#else
#include <unistd.h>
#endif

namespace floserver::core {

namespace fs = std::filesystem;

namespace {

std::wstring normal(std::wstring s) {
    while (s.size() > 1 && (s.back() == L'\\' || s.back() == L'/')) {
        s.pop_back();
    }
    std::transform(s.begin(), s.end(), s.begin(), [](wchar_t c) { return static_cast<wchar_t>(std::towlower(static_cast<wint_t>(c))); });
    return s;
}

std::vector<std::wstring> entries(const std::wstring& path) {
    std::vector<std::wstring> out;
    std::size_t start = 0;
    while (start <= path.size()) {
        const auto end = path.find(L';', start);
        std::wstring part = path.substr(start, end == std::wstring::npos ? std::wstring::npos : end - start);
        if (!part.empty()) {
            out.push_back(std::move(part));
        }
        if (end == std::wstring::npos) {
            break;
        }
        start = end + 1;
    }
    return out;
}

std::wstring joined(const std::vector<std::wstring>& parts) {
    std::wstring out;
    for (const std::wstring& p : parts) {
        if (!out.empty()) {
            out += L';';
        }
        out += p;
    }
    return out;
}

#ifdef _WIN32
// The user's saved Path and its type (REG_EXPAND_SZ keeps %VARS% working).
bool read_user_path(std::wstring& value, DWORD& type) {
    HKEY key = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Environment", 0, KEY_QUERY_VALUE, &key) != ERROR_SUCCESS) {
        return false;
    }
    DWORD size = 0;
    type = REG_EXPAND_SZ;
    const LONG r = RegQueryValueExW(key, L"Path", nullptr, &type, nullptr, &size);
    if (r == ERROR_FILE_NOT_FOUND) {
        RegCloseKey(key);
        value.clear();
        type = REG_EXPAND_SZ;
        return true;
    }
    std::wstring buf(size / sizeof(wchar_t) + 1, L'\0');
    const bool ok = r == ERROR_SUCCESS &&
                    RegQueryValueExW(key, L"Path", nullptr, &type, reinterpret_cast<BYTE*>(buf.data()), &size) ==
                        ERROR_SUCCESS;
    RegCloseKey(key);
    buf.resize(wcsnlen(buf.c_str(), buf.size()));
    value = buf;
    return ok && (type == REG_SZ || type == REG_EXPAND_SZ);
}

bool write_user_path(const std::wstring& value, DWORD type, std::string& error) {
    HKEY key = nullptr;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, L"Environment", 0, nullptr, 0, KEY_SET_VALUE, nullptr, &key, nullptr) !=
        ERROR_SUCCESS) {
        error = "can't open the user's environment settings";
        return false;
    }
    const auto bytes = static_cast<DWORD>((value.size() + 1) * sizeof(wchar_t));
    const LONG r = RegSetValueExW(key, L"Path", 0, type, reinterpret_cast<const BYTE*>(value.c_str()), bytes);
    RegCloseKey(key);
    if (r != ERROR_SUCCESS) {
        error = "can't save the user's Path (" + std::to_string(r) + ")";
        return false;
    }
    // New terminals started from Explorer pick it up.
    DWORD_PTR ignored = 0;
    SendMessageTimeoutW(HWND_BROADCAST, WM_SETTINGCHANGE, 0, reinterpret_cast<LPARAM>(L"Environment"),
                        SMTO_ABORTIFHUNG, 2000, &ignored);
    return true;
}
#endif

}  // namespace

bool path_has(const std::wstring& path, const std::wstring& dir) {
    const std::wstring want = normal(dir);
    const auto parts = entries(path);
    return std::any_of(parts.begin(), parts.end(), [&want](const std::wstring& p) { return normal(p) == want; });
}

std::wstring path_with(const std::wstring& path, const std::wstring& dir) {
    if (path_has(path, dir)) {
        return path;
    }
    // First: the shims before any other php or node.
    const std::wstring rest = joined(entries(path));
    return rest.empty() ? dir : dir + L";" + rest;
}

std::wstring path_without(const std::wstring& path, const std::wstring& dir) {
    const std::wstring want = normal(dir);
    std::vector<std::wstring> parts = entries(path);
    std::erase_if(parts, [&want](const std::wstring& p) { return normal(p) == want; });
    return joined(parts);
}

namespace {

constexpr std::string_view kBegin = "# >>> FloServer: its php, node, composer... first on PATH (flo shims remove takes this out)";
constexpr std::string_view kEnd = "# <<< FloServer <<<";

// `text` in single quotes for sh and fish: ' becomes '\'' (sh) or \' (fish).
std::string single_quoted(std::string_view text, bool fish) {
    std::string out = "'";
    for (const char c : text) {
        if (c == '\'') {
            out += fish ? "\\'" : "'\\''";
        } else if (fish && c == '\\') {
            out += "\\\\";
        } else {
            out += c;
        }
    }
    return out + "'";
}

// Rewritten whole (atomically), with the permissions it had.
bool write_file_keeping_mode(const fs::path& file, const std::string& text, std::string& error) {
    std::error_code ec;
    const auto perms = fs::status(file, ec).permissions();
    const bool had = !ec;
    if (!write_file_atomically(file, text, error)) {
        return false;
    }
    if (had) {
        fs::permissions(file, perms, fs::perm_options::replace, ec);
    }
    return true;
}

// A start file's text: empty when it doesn't exist, nothing when it can't
// be read (it's then left alone).
std::optional<std::string> file_text(const fs::path& file) {
    std::error_code ec;
    if (!fs::exists(file, ec)) {
        return ec ? std::nullopt : std::optional<std::string>(std::string());
    }
    return read_small_file(file, std::size_t{4} * 1024 * 1024);
}

// `text` without FloServer's blocks (and the blank line before each). A
// block is the begin line, at most 4 lines, then the end line, each a whole
// line; anything else (a half-deleted block) is left as it is.
std::string without_block(const std::string& text, bool& had) {
    had = false;
    std::vector<std::string> lines;
    std::size_t start = 0;
    while (start < text.size()) {
        const auto end = text.find('\n', start);
        lines.push_back(text.substr(start, end == std::string::npos ? std::string::npos : end - start));
        start = end == std::string::npos ? text.size() : end + 1;
    }
    const bool ends_with_newline = !text.empty() && text.back() == '\n';
    std::vector<std::string> kept;
    for (std::size_t i = 0; i < lines.size(); ++i) {
        if (lines[i] == kBegin) {
            std::size_t j = i + 1;
            while (j < lines.size() && j <= i + 5 && lines[j] != kEnd && lines[j] != kBegin) {
                ++j;
            }
            if (j < lines.size() && j <= i + 5 && lines[j] == kEnd) {
                if (!kept.empty() && kept.back().empty()) {
                    kept.pop_back();
                }
                had = true;
                i = j;
                continue;
            }
        }
        kept.push_back(lines[i]);
    }
    std::string out;
    for (std::size_t i = 0; i < kept.size(); ++i) {
        out += kept[i];
        if (i + 1 < kept.size() || ends_with_newline) {
            out += '\n';
        }
    }
    return out;
}

}  // namespace

std::vector<ShellFile> shell_files(const fs::path& home, bool mac) {
    std::error_code ec;
    std::vector<ShellFile> out;
    // Login shells: ~/.profile, or bash's ~/.bash_profile when there is one
    // (bash then doesn't read ~/.profile). Interactive bash: ~/.bashrc.
    // Login bash reads the first of ~/.bash_profile, ~/.bash_login and
    // ~/.profile; other login shells read ~/.profile.
    out.push_back({home / ".profile"});
    if (fs::exists(home / ".bash_profile", ec)) {
        out.push_back({home / ".bash_profile"});
    } else if (fs::exists(home / ".bash_login", ec)) {
        out.push_back({home / ".bash_login"});
    }
    if (!mac || fs::exists(home / ".bashrc", ec)) {
        out.push_back({home / ".bashrc"});
    }
    // zsh: macOS's default shell; elsewhere when it's used.
    const std::string shell = get_env("SHELL").value_or("");
    if (mac || fs::exists(home / ".zshrc", ec) || shell.ends_with("/zsh")) {
        out.push_back({home / ".zshrc"});
    }
    if (fs::is_directory(home / ".config" / "fish", ec) || shell.ends_with("/fish")) {
        out.push_back({home / ".config" / "fish" / "conf.d" / "floserver.fish", true});
    }
    return out;
}

std::string shell_block(const fs::path& dir, bool fish) {
    const std::string d = path_to_utf8(dir);
    std::string b(kBegin);
    b += "\n";
    // First, not just on PATH: nvm, pyenv and the like put theirs in front
    // in ~/.bashrc after ~/.profile has run.
    if (fish) {
        b += "if test \"$PATH[1]\" != " + single_quoted(d, true) + "\n    set -gx PATH " + single_quoted(d, true) +
             " $PATH\nend\n";
    } else {
        const std::string q = single_quoted(d, false);
        b += "case \"$PATH\" in " + q + "|" + q + ":*) ;; *) export PATH=" + q + "\":$PATH\" ;; esac\n";
    }
    b += kEnd;
    b += "\n";
    return b;
}

PathChange add_to_shell_files(const fs::path& home, const fs::path& dir, bool mac, std::string& error) {
    bool changed = false;
    bool any = false;  // a file has the block, now or already
    error.clear();
    // A file that can't be changed (a read-only link into /nix/store, say)
    // is left; the others are still done, and `error` names it.
    const auto skipped = [&](const fs::path& file, const std::string& why) {
        error += (error.empty() ? "" : "; ") + path_to_utf8(file) + " was left as it is (" + why + ")";
    };
    for (const ShellFile& f : shell_files(home, mac)) {
        const std::string block = shell_block(dir, f.fish);
        const auto read = file_text(f.file);
        if (!read) {
            skipped(f.file, "it can't be read");
            continue;
        }
        const std::string& text = *read;
        if (text.find(block) != std::string::npos) {
            any = true;
            continue;
        }
        bool had = false;
        std::string kept = without_block(text, had);
        if (had) {
            // An older folder's block: replaced (the file rewritten in place,
            // through a link to it, keeping its permissions).
            const fs::path target = fs::weakly_canonical(f.file);
            if (!kept.empty()) {
                kept += kept.back() == '\n' ? "\n" : "\n\n";
            }
            kept += block;
            std::string why;
            if (!write_file_keeping_mode(target, kept, why)) {
                skipped(f.file, why);
                continue;
            }
        } else {
            // Appended: a dotfile that's a link stays a link.
            std::error_code ec;
            fs::create_directories(f.file.parent_path(), ec);
            std::ofstream out(f.file, std::ios::binary | std::ios::app);
            out << (text.empty() || text.back() == '\n' ? "" : "\n") << (text.empty() ? "" : "\n") << block;
            out.close();
            if (!out) {
                skipped(f.file, "it can't be written");
                continue;
            }
        }
        changed = true;
        any = true;
    }
    if (!any) {
        return PathChange::Failed;  // no file has it: `error` says why
    }
    return changed ? PathChange::Done : PathChange::AlreadyDone;
}

PathChange remove_from_shell_files(const fs::path& home, std::string& error) {
    bool changed = false;
    error.clear();
    const auto skipped = [&](const fs::path& file, const std::string& why) {
        error += (error.empty() ? "" : "; ") + path_to_utf8(file) + " was left as it is (" + why + ")";
    };
    // Every file it may have been written to, whatever the shell is now.
    const std::vector<fs::path> files = {home / ".profile", home / ".bash_profile", home / ".bash_login",
                                         home / ".bashrc", home / ".zshrc",
                                         home / ".config" / "fish" / "conf.d" / "floserver.fish"};
    for (const fs::path& file : files) {
        std::error_code ec;
        if (!fs::exists(file, ec)) {
            continue;
        }
        const auto text = file_text(file);
        if (!text) {
            skipped(file, "it can't be read");
            continue;
        }
        bool had = false;
        const std::string kept = without_block(*text, had);
        if (!had) {
            continue;
        }
        if (file.filename() == "floserver.fish" && kept.find_first_not_of(" \n\t") == std::string::npos) {
            fs::remove(file, ec);  // FloServer's own file
        } else if (std::string why; !write_file_keeping_mode(fs::weakly_canonical(file), kept, why)) {
            skipped(file, why);
            continue;
        }
        changed = true;
    }
    if (!changed && !error.empty()) {
        return PathChange::Failed;
    }
    return changed ? PathChange::Done : PathChange::AlreadyDone;
}

bool in_shell_files(const fs::path& home, const fs::path& dir) {
    const auto text = file_text(home / ".profile");
    return text && text->find(shell_block(dir, false)) != std::string::npos;
}

PathChange add_to_user_path(const fs::path& dir, std::string& error) {
#ifdef _WIN32
    std::wstring value;
    DWORD type = REG_EXPAND_SZ;
    if (!read_user_path(value, type)) {
        error = "can't read the user's Path";
        return PathChange::Failed;
    }
    if (path_has(value, dir.wstring())) {
        return PathChange::AlreadyDone;
    }
    return write_user_path(path_with(value, dir.wstring()), type, error) ? PathChange::Done : PathChange::Failed;
#else
    const auto home = get_env("HOME");
    if (!home || home->empty()) {
        error = "HOME isn't set";
        return PathChange::Failed;
    }
#ifdef __APPLE__
    return add_to_shell_files(path_from_utf8(*home), dir, true, error);
#else
    return add_to_shell_files(path_from_utf8(*home), dir, false, error);
#endif
#endif
}

PathChange remove_from_user_path(const fs::path& dir, std::string& error) {
#ifdef _WIN32
    std::wstring value;
    DWORD type = REG_EXPAND_SZ;
    if (!read_user_path(value, type)) {
        error = "can't read the user's Path";
        return PathChange::Failed;
    }
    if (!path_has(value, dir.wstring())) {
        return PathChange::AlreadyDone;
    }
    return write_user_path(path_without(value, dir.wstring()), type, error) ? PathChange::Done : PathChange::Failed;
#else
    (void)dir;
    const auto home = get_env("HOME");
    if (!home || home->empty()) {
        error = "HOME isn't set";
        return PathChange::Failed;
    }
    return remove_from_shell_files(path_from_utf8(*home), error);
#endif
}

std::optional<fs::path> first_on_path(const std::string& name) {
    std::error_code ec;
#ifdef _WIN32
    std::wstring machine;
    HKEY key = nullptr;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"SYSTEM\\CurrentControlSet\\Control\\Session Manager\\Environment", 0,
                      KEY_QUERY_VALUE, &key) == ERROR_SUCCESS) {
        DWORD size = 0;
        DWORD type = 0;
        if (RegQueryValueExW(key, L"Path", nullptr, &type, nullptr, &size) == ERROR_SUCCESS) {
            machine.assign(size / sizeof(wchar_t) + 1, L'\0');
            (void)RegQueryValueExW(key, L"Path", nullptr, &type, reinterpret_cast<BYTE*>(machine.data()), &size);
            machine.resize(wcsnlen(machine.c_str(), machine.size()));
        }
        RegCloseKey(key);
    }
    std::wstring user;
    DWORD user_type = 0;
    (void)read_user_path(user, user_type);
    const auto expand = [](const std::wstring& s) {
        const DWORD n = ExpandEnvironmentStringsW(s.c_str(), nullptr, 0);
        std::wstring out(n, L'\0');
        ExpandEnvironmentStringsW(s.c_str(), out.data(), n);
        out.resize(wcsnlen(out.c_str(), out.size()));
        return out;
    };
    std::wstring exts = L".COM;.EXE;.BAT;.CMD";
    if (const auto pathext = get_env("PATHEXT")) {
        exts = fs::path(path_from_utf8(*pathext)).wstring();
    }
    const fs::path wname = path_from_utf8(name);
    for (const std::wstring& dir : entries(expand(machine) + L";" + expand(user))) {
        for (const std::wstring& ext : entries(exts)) {
            fs::path p = fs::path(dir) / wname;
            p += ext;
            if (fs::is_regular_file(p, ec)) {
                return p;
            }
        }
    }
    return std::nullopt;
#else
    const std::string path = get_env("PATH").value_or("");
    std::size_t start = 0;
    while (start <= path.size()) {
        const auto end = path.find(':', start);
        const std::string dir = path.substr(start, end == std::string::npos ? std::string::npos : end - start);
        if (!dir.empty()) {
            fs::path p = fs::path(dir) / name;
            if (fs::is_regular_file(p, ec) && access(p.c_str(), X_OK) == 0) {
                return p;
            }
        }
        if (end == std::string::npos) {
            break;
        }
        start = end + 1;
    }
    return std::nullopt;
#endif
}

bool on_user_path(const fs::path& dir) {
#ifdef _WIN32
    std::wstring value;
    DWORD type = REG_EXPAND_SZ;
    return read_user_path(value, type) && path_has(value, dir.wstring());
#else
    if (const auto home = get_env("HOME"); home && !home->empty() && in_shell_files(path_from_utf8(*home), dir)) {
        return true;  // new terminals have it
    }
    return on_process_path(dir);
#endif
}

bool on_process_path(const fs::path& dir) {
#ifdef _WIN32
    const std::wstring path = fs::path(path_from_utf8(get_env("PATH").value_or(""))).wstring();
    return path_has(path, dir.wstring());
#else
    const std::string path = get_env("PATH").value_or("");
    std::string want = path_to_utf8(dir);
    while (want.size() > 1 && want.back() == '/') {
        want.pop_back();
    }
    std::size_t start = 0;
    while (start <= path.size()) {
        const auto end = path.find(':', start);
        std::string part = path.substr(start, end == std::string::npos ? std::string::npos : end - start);
        while (part.size() > 1 && part.back() == '/') {
            part.pop_back();
        }
        if (part == want) {
            return true;
        }
        if (end == std::string::npos) {
            break;
        }
        start = end + 1;
    }
    return false;
#endif
}

}  // namespace floserver::core
