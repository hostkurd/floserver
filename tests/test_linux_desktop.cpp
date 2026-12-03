// Linux and macOS integration (D36.11, D36.12): the shims folder first on
// PATH through a marked block in the shell start files, and FloServer
// started at login (a systemd user service, or an XDG autostart entry).

#include "floserver/core/autostart.h"
#include "floserver/core/user_path.h"
#include "test_util.h"

#include <doctest/doctest.h>

#include <cstdio>
#include <cstdlib>
#include <optional>

using namespace floserver::core;
namespace fs = std::filesystem;

namespace {

#ifndef _WIN32
// An environment variable set for one test, as it was afterwards.
class ScopedEnv {
public:
    ScopedEnv(const char* name, const std::string& value) : name_(name) {
        if (const char* old = std::getenv(name)) {  // NOLINT(concurrency-mt-unsafe): tests run one at a time
            old_ = old;
        }
        setenv(name, value.c_str(), 1);  // NOLINT(concurrency-mt-unsafe): as above
    }
    ~ScopedEnv() {
        if (old_) {
            setenv(name_, old_->c_str(), 1);  // NOLINT(concurrency-mt-unsafe): as above
        } else {
            unsetenv(name_);  // NOLINT(concurrency-mt-unsafe): as above
        }
    }
    ScopedEnv(const ScopedEnv&) = delete;
    ScopedEnv& operator=(const ScopedEnv&) = delete;
    ScopedEnv(ScopedEnv&&) = delete;
    ScopedEnv& operator=(ScopedEnv&&) = delete;

private:
    const char* name_;
    std::optional<std::string> old_;
};

std::string sh_output(const std::string& script) {
    std::string out;
    // The script is the test's own, with its own temporary paths.
    if (FILE* p = popen(("/bin/sh -c " + std::string("\"") + script + "\"").c_str(), "r")) {  // NOLINT(cert-env33-c)
        char buf[4096];
        while (const std::size_t n = fread(buf, 1, sizeof buf, p)) {
            out.append(buf, n);
        }
        pclose(p);
    }
    return out;
}
#endif

std::size_t count(const std::string& text, const std::string& what) {
    std::size_t n = 0;
    for (std::size_t at = 0; (at = text.find(what, at)) != std::string::npos; at += what.size()) {
        ++n;
    }
    return n;
}

}  // namespace

TEST_CASE("shell start files: the shims folder first on PATH, added once and taken out exactly") {
    const test_util::TempDir tmp;
    const fs::path home = tmp.path() / "home";
    fs::create_directories(home);
    const fs::path dir = home / ".local" / "share" / "FloServer" / "bin";
    test_util::write_file(home / ".bashrc", "# mine\nalias ll='ls -l'");  // no newline at the end
    test_util::write_file(home / ".zshrc", "export EDITOR=vim\n");
    std::error_code ec;
    fs::permissions(home / ".bashrc", fs::perms::owner_read | fs::perms::owner_write, fs::perm_options::replace, ec);

    std::string error;
    REQUIRE(add_to_shell_files(home, dir, false, error) == PathChange::Done);
    const std::string bashrc = test_util::read_file(home / ".bashrc");
    CHECK(bashrc.starts_with("# mine\nalias ll='ls -l'\n\n# >>> FloServer"));
    CHECK(count(bashrc, "# >>> FloServer") == 1);
    CHECK(test_util::read_file(home / ".profile").find(shell_block(dir, false)) != std::string::npos);
    CHECK(test_util::read_file(home / ".zshrc").find(shell_block(dir, false)) != std::string::npos);
    CHECK(in_shell_files(home));
    // Twice: nothing more.
    CHECK(add_to_shell_files(home, dir, false, error) == PathChange::AlreadyDone);
    CHECK(count(test_util::read_file(home / ".bashrc"), "# >>> FloServer") == 1);

#ifndef _WIN32
    // The line works in sh: the folder first, and once only when run again.
    const std::string profile = (home / ".profile").string();
    const std::string out = sh_output("PATH=/usr/bin:/bin; . '" + profile + "'; . '" + profile + "'; echo \\$PATH");
    CHECK(out.rfind(dir.string() + ":/usr/bin:/bin", 0) == 0);
    CHECK(count(out, dir.string()) == 1);
#endif

    // Another folder (the data folder moved): its block replaces the old one.
    const fs::path other = home / "Fl o'S" / "bin";
    CHECK(add_to_shell_files(home, other, false, error) == PathChange::Done);
    const std::string moved = test_util::read_file(home / ".bashrc");
    CHECK(count(moved, "# >>> FloServer") == 1);
    CHECK(moved.find(shell_block(other, false)) != std::string::npos);
    CHECK(moved.find("Fl o'\\''S/bin'") != std::string::npos);
    CHECK((fs::status(home / ".bashrc").permissions() & fs::perms::all) == (fs::perms::owner_read | fs::perms::owner_write));

    // Removed: exactly what was added, the user's lines kept.
    CHECK(remove_from_shell_files(home, error) == PathChange::Done);
    CHECK(test_util::read_file(home / ".bashrc") == "# mine\nalias ll='ls -l'\n");
    CHECK(test_util::read_file(home / ".zshrc") == "export EDITOR=vim\n");
    CHECK(test_util::read_file(home / ".profile").empty());
    CHECK_FALSE(in_shell_files(home));
    CHECK(remove_from_shell_files(home, error) == PathChange::AlreadyDone);
}

TEST_CASE("shell start files: fish gets its own file, and macOS zsh") {
    const test_util::TempDir tmp;
    const fs::path& home = tmp.path();
    fs::create_directories(home / ".config" / "fish");
    const auto files = shell_files(home, true);
    bool fish = false;
    bool zsh = false;
    for (const ShellFile& f : files) {
        fish = fish || (f.fish && f.file == home / ".config" / "fish" / "conf.d" / "floserver.fish");
        zsh = zsh || f.file == home / ".zshrc";
        CHECK(f.file != home / ".bashrc");  // macOS: only when it exists
    }
    CHECK(fish);
    CHECK(zsh);
    CHECK(shell_block(home / "b", true).find("set -gx PATH") != std::string::npos);
    std::string error;
    REQUIRE(add_to_shell_files(home, home / "bin", true, error) == PathChange::Done);
    CHECK(fs::exists(home / ".config" / "fish" / "conf.d" / "floserver.fish"));
    CHECK(remove_from_shell_files(home, error) == PathChange::Done);
    CHECK_FALSE(fs::exists(home / ".config" / "fish" / "conf.d" / "floserver.fish"));  // FloServer's own file
}

TEST_CASE("autostart: the systemd unit and the desktop entry") {
    const std::string unit = systemd_unit_text("/home/u/.local/share/floserver/app/floserverd");
    CHECK(unit.find("ExecStart=\"/home/u/.local/share/floserver/app/floserverd\" --spawned\n") != std::string::npos);
    CHECK(unit.find("Restart=on-failure\n") != std::string::npos);
    CHECK(unit.find("WantedBy=default.target\n") != std::string::npos);
    // Quotes, backslashes and % (a unit specifier) in the path.
    CHECK(systemd_unit_text("/a \"b\"\\c 100%/floserverd").find("ExecStart=\"/a \\\"b\\\"\\\\c 100%%/floserverd\"") !=
          std::string::npos);
    const std::string desktop = desktop_entry_text("/home/u/a b$/floserverd");
    CHECK(desktop.find("Exec=\"/home/u/a b\\\\$/floserverd\" --spawned\n") != std::string::npos);
    CHECK(desktop.find("NoDisplay=true\n") != std::string::npos);
}

#ifndef _WIN32
TEST_CASE("autostart: on and off with no systemd user manager writes and removes the desktop entry") {
    const test_util::TempDir tmp;
    const ScopedEnv config("XDG_CONFIG_HOME", tmp.path().string());
    const ScopedEnv path("PATH", (tmp.path() / "nothing").string());  // no systemctl
    CHECK(config_home() == tmp.path());
    std::string error;
    CHECK_FALSE(autostart_enabled());
#ifdef __APPLE__
    CHECK(enable_autostart("/x/floserverd", error) == AutostartChange::Unsupported);
#else
    REQUIRE(enable_autostart("/x/floserverd", error) == AutostartChange::Done);
    CHECK(test_util::read_file(tmp.path() / "autostart" / "floserver.desktop") == desktop_entry_text("/x/floserverd"));
    CHECK(autostart_enabled());
    CHECK(enable_autostart("/x/floserverd", error) == AutostartChange::AlreadyDone);
    CHECK(disable_autostart(error) == AutostartChange::Done);
    CHECK_FALSE(fs::exists(tmp.path() / "autostart" / "floserver.desktop"));
    CHECK_FALSE(autostart_enabled());
    CHECK(disable_autostart(error) == AutostartChange::AlreadyDone);
#endif
}
#endif
