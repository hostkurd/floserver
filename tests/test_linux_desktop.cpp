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

#ifndef _WIN32
#include <unistd.h>
#endif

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
    CHECK(in_shell_files(home, dir));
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
#ifndef _WIN32
    CHECK(moved.find("Fl o'\\''S/bin'") != std::string::npos);
    CHECK((fs::status(home / ".bashrc").permissions() & fs::perms::all) == (fs::perms::owner_read | fs::perms::owner_write));
#endif

    // Removed: exactly what was added, the user's lines kept.
    CHECK(remove_from_shell_files(home, error) == PathChange::Done);
    CHECK(test_util::read_file(home / ".bashrc") == "# mine\nalias ll='ls -l'\n");
    CHECK(test_util::read_file(home / ".zshrc") == "export EDITOR=vim\n");
    CHECK(test_util::read_file(home / ".profile").empty());
    CHECK_FALSE(in_shell_files(home, other));
    CHECK(remove_from_shell_files(home, error) == PathChange::AlreadyDone);
}

TEST_CASE("shell start files: a half-deleted block and the user's lines after it are never taken out") {
    const test_util::TempDir tmp;
    const fs::path& home = tmp.path();
    const fs::path dir = home / "bin";
    std::string error;
    REQUIRE(add_to_shell_files(home, dir, false, error) == PathChange::Done);
    // The user deletes the block's last two lines and adds their own.
    std::string bashrc = test_util::read_file(home / ".bashrc");
    bashrc = bashrc.substr(0, bashrc.find('\n') + 1) + "export IMPORTANT=1\nalias x=y\n";
    test_util::write_file(home / ".bashrc", bashrc);
    REQUIRE(add_to_shell_files(home, dir, false, error) == PathChange::Done);
    REQUIRE(remove_from_shell_files(home, error) == PathChange::Done);
    const std::string left = test_util::read_file(home / ".bashrc");
    CHECK(left.find("export IMPORTANT=1\nalias x=y\n") != std::string::npos);
    CHECK(left.find("case ") == std::string::npos);  // the whole block it added is gone
}

TEST_CASE("shell start files: login bash's file") {
    const test_util::TempDir tmp;
    const fs::path& home = tmp.path();
    const auto has = [&](const char* name) {
        for (const ShellFile& f : shell_files(home, false)) {
            if (f.file == home / name) {
                return true;
            }
        }
        return false;
    };
    CHECK(has(".profile"));
    CHECK_FALSE(has(".bash_login"));
    test_util::write_file(home / ".bash_login", "");
    CHECK(has(".bash_login"));
    test_util::write_file(home / ".bash_profile", "");
    CHECK(has(".bash_profile"));
    CHECK_FALSE(has(".bash_login"));  // bash reads only the first
}

#ifndef _WIN32
TEST_CASE("shell start files: first on PATH even after another tool puts its folder in front") {
    const test_util::TempDir tmp;
    const fs::path& home = tmp.path();
    const fs::path dir = home / "bin";
    std::string error;
    REQUIRE(add_to_shell_files(home, dir, false, error) == PathChange::Done);
    const std::string profile = (home / ".profile").string();
    const std::string bashrc = (home / ".bashrc").string();
    // ~/.profile at login, then nvm's line, then ~/.bashrc in the terminal.
    const std::string out =
        sh_output("PATH=/usr/bin; . '" + profile + "'; PATH=/opt/nvm/bin:\\$PATH; . '" + bashrc + "'; echo \\$PATH");
    CHECK(out.rfind(dir.string() + ":/opt/nvm/bin:", 0) == 0);
}

TEST_CASE("shell start files: a file that can't be written is left, the others done") {
    if (geteuid() == 0) {
        MESSAGE("running as root: permissions don't stop writes; skipped");
        return;
    }
    const test_util::TempDir tmp;
    const fs::path& home = tmp.path();
    test_util::write_file(home / ".bashrc", "# read-only\n");
    fs::permissions(home / ".bashrc", fs::perms::owner_read, fs::perm_options::replace);
    std::string error;
    CHECK(add_to_shell_files(home, home / "bin", false, error) == PathChange::Done);
    CHECK(error.find(".bashrc was left as it is") != std::string::npos);
    CHECK(test_util::read_file(home / ".profile").find("# >>> FloServer") != std::string::npos);
    CHECK(test_util::read_file(home / ".bashrc") == "# read-only\n");
    // Again: the others have it already, the note stays.
    CHECK(add_to_shell_files(home, home / "bin", false, error) == PathChange::AlreadyDone);
    CHECK(error.find(".bashrc was left as it is") != std::string::npos);
    fs::permissions(home / ".bashrc", fs::perms::owner_read | fs::perms::owner_write, fs::perm_options::replace);
}
#endif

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
    // A backslash: \\ for the quoting, each doubled again for the file's strings.
    CHECK(desktop_entry_text("/tmp/a\\b/floserverd").find("Exec=\"/tmp/a\\\\\\\\b/floserverd\"") != std::string::npos);
    // The user's settings for the service, and no endless restarts.
    const std::string with_env =
        systemd_unit_text("/x/floserverd", {{"FLOSERVER_DATA_DIR", "/d 100%"}, {"PATH", "/a:/b"}});
    CHECK(with_env.find("Environment=\"FLOSERVER_DATA_DIR=/d 100%%\"\n") != std::string::npos);
    CHECK(with_env.find("Environment=\"PATH=/a:/b\"\n") != std::string::npos);
    CHECK(with_env.find("StartLimitBurst=3\n") != std::string::npos);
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

#ifndef __APPLE__
TEST_CASE("autostart: on and off through systemd's user manager") {
    const test_util::TempDir tmp;
    const fs::path bin = tmp.path() / "bin";
    const fs::path calls = tmp.path() / "calls";
    // A systemctl that notes each call; "is-enabled" says yes once enabled.
    test_util::write_file(bin / "systemctl", "#!/bin/sh\nPATH=/usr/bin:/bin\necho \"$*\" >> '" + calls.string() +
                                                 "'\ncase \"$2\" in is-enabled) grep -q '^--user enable' '" +
                                                 calls.string() + "' && exit 0; exit 1 ;; esac\nexit 0\n");
    fs::permissions(bin / "systemctl", fs::perms::owner_all);
    const ScopedEnv config("XDG_CONFIG_HOME", (tmp.path() / "config").string());
    const ScopedEnv path("PATH", bin.string());
    std::string error;
    REQUIRE(enable_autostart("/x/floserverd", error) == AutostartChange::Done);
    const std::string unit = test_util::read_file(tmp.path() / "config" / "systemd" / "user" / "floserver.service");
    CHECK(unit.find("ExecStart=\"/x/floserverd\" --spawned") != std::string::npos);
    CHECK(unit.find("Environment=\"PATH=" + bin.string() + "\"") != std::string::npos);
    CHECK(test_util::read_file(calls).find("--user daemon-reload\n--user enable floserver.service\n") != std::string::npos);
    CHECK(autostart_enabled());
    CHECK(enable_autostart("/x/floserverd", error) == AutostartChange::AlreadyDone);
    CHECK(enable_autostart("/x/a\"b/floserverd", error) == AutostartChange::Failed);  // systemd can't start it
    CHECK(disable_autostart(error) == AutostartChange::Done);
    CHECK(test_util::read_file(calls).find("--user disable floserver.service") != std::string::npos);
    CHECK_FALSE(fs::exists(tmp.path() / "config" / "systemd" / "user" / "floserver.service"));
}
#endif
#endif

#if !defined(_WIN32) && !defined(__APPLE__)
#include "floserver/core/certificates.h"
#include "floserver/core/trust_store.h"

TEST_CASE("flo trust on Linux: the browsers' NSS stores, with NSS's certutil when it's here") {
    CHECK(certutil_install_hint("ID=ubuntu\nID_LIKE=debian\n") == "sudo apt install libnss3-tools");
    CHECK(certutil_install_hint("ID=fedora\n") == "sudo dnf install nss-tools");
    CHECK(certutil_install_hint("ID=\"rocky\"\nID_LIKE=\"rhel centos fedora\"\n") == "sudo dnf install nss-tools");
    CHECK(certutil_install_hint("ID=arch\n") == "sudo pacman -S nss");
    CHECK(certutil_install_hint("ID=opensuse-tumbleweed\nID_LIKE=\"opensuse suse\"\n") ==
          "sudo zypper install mozilla-nss-tools");

    const test_util::TempDir tmp;
    const fs::path home = tmp.path() / "home";
    fs::create_directories(home);
    CertStore store(tmp.path() / "data");
    std::string error;
    const auto ca = store.ensure_ca(error);
    REQUIRE(ca);
    CHECK(nss_nickname(ca->der).starts_with("FloServer local CA "));
    CHECK(nss_nickname(ca->der).size() == std::string("FloServer local CA ").size() + 16);

    // Chromium's: the new folder when there's no old one; the old one when it's there.
    CHECK(nss_databases(home).front().dir == home / ".local" / "share" / "pki" / "nssdb");
    fs::create_directories(home / ".pki" / "nssdb");
    CHECK(nss_databases(home).front().dir == home / ".pki" / "nssdb");
    fs::remove_all(home / ".pki");

    const ScopedEnv h("HOME", home.string());
    if (!first_on_path("certutil")) {
        bool cancelled = false;
        CHECK_FALSE(trust_ca(ca->der, cancelled, error));
        CHECK(error.find("certutil isn't installed") != std::string::npos);
        CHECK(ca_trust_state(ca->der) == TrustState::NotTrusted);
        MESSAGE("certutil isn't here; the stores themselves aren't checked");
        return;
    }
    // A Firefox profile with its store (made as Firefox does).
    const fs::path profile = home / ".mozilla" / "firefox" / "abcd.default-release";
    fs::create_directories(profile);
    REQUIRE(std::system(("certutil -d sql:'" + profile.string() + "' -N --empty-password").c_str()) == 0);  // NOLINT
    REQUIRE(nss_databases(home).size() == 2);

    CHECK(ca_trust_state(ca->der) == TrustState::NotTrusted);
    bool cancelled = false;
    REQUIRE_MESSAGE(trust_ca(ca->der, cancelled, error), error);
    CHECK(ca_trust_state(ca->der) == TrustState::Trusted);
    const fs::path chromium = home / ".local" / "share" / "pki" / "nssdb";
    CHECK(fs::is_regular_file(chromium / "cert9.db"));
    CHECK((fs::status(chromium).permissions() & (fs::perms::group_all | fs::perms::others_all)) == fs::perms::none);
    const auto listed = [&](const fs::path& db) {
        return std::system(("certutil -d sql:'" + db.string() + "' -L -n '" + nss_nickname(ca->der) + "' >/dev/null 2>&1")  // NOLINT
                               .c_str()) == 0;
    };
    CHECK(listed(chromium));
    CHECK(listed(profile));
    // Twice: no second copy, still fine.
    REQUIRE(trust_ca(ca->der, cancelled, error));

    // A Firefox profile made since: the next flo trust adds it there too.
    const fs::path later = home / ".config" / "mozilla" / "firefox" / "new.default";
    fs::create_directories(later);
    REQUIRE(std::system(("certutil -d sql:'" + later.string() + "' -N --empty-password").c_str()) == 0);  // NOLINT
    REQUIRE(trust_ca(ca->der, cancelled, error));
    CHECK(listed(later));

    REQUIRE_MESSAGE(untrust_ca(ca->der, cancelled, error), error);
    CHECK_FALSE(listed(chromium));
    CHECK_FALSE(listed(profile));
    CHECK_FALSE(listed(later));
    CHECK(ca_trust_state(ca->der) == TrustState::NotTrusted);
    CHECK(untrust_ca(ca->der, cancelled, error));  // nothing left: fine

    // Imported by hand under another name: recognised by its bytes (no
    // second copy), and removed by untrust.
    const auto run = [](const std::string& cmd) { return std::system(cmd.c_str()); };  // NOLINT
    REQUIRE(run("certutil -d sql:'" + chromium.string() + "' -A -t 'C,,' -n 'Hand Imported' -i '" + ca->certificate.string() +
                "'") == 0);
    CHECK(ca_trust_state(ca->der) == TrustState::Trusted);
    REQUIRE(trust_ca(ca->der, cancelled, error));
    CHECK_FALSE(listed(chromium));  // not added again under FloServer's name
    REQUIRE(untrust_ca(ca->der, cancelled, error));
    CHECK(run("certutil -d sql:'" + chromium.string() + "' -L -n 'Hand Imported' >/dev/null 2>&1") != 0);

    // There but not trusted (turned off in the browser, or left by a failed
    // add): not trusted, and flo trust trusts it again.
    REQUIRE(run("certutil -d sql:'" + chromium.string() + "' -A -t ',,' -n '" + nss_nickname(ca->der) + "' -i '" +
                ca->certificate.string() + "'") == 0);
    CHECK(ca_trust_state(ca->der) == TrustState::NotTrusted);
    REQUIRE(trust_ca(ca->der, cancelled, error));
    CHECK(ca_trust_state(ca->der) == TrustState::Trusted);
    REQUIRE(untrust_ca(ca->der, cancelled, error));
}
#endif
