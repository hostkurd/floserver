#include "floserver/core/trust_store.h"

#include "floserver/core/encoding.h"
#include "floserver/core/sha256.h"

#ifdef _WIN32
#include <windows.h>

#include <wincrypt.h>

#include <string_view>
#include <vector>
#elif !defined(__APPLE__)
#include "floserver/core/paths.h"
#include "floserver/core/process.h"
#include "floserver/core/user_path.h"

#include <fcntl.h>
#include <poll.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdlib>  // mkdtemp
#include <mutex>
#include <optional>
#include <string_view>

extern char** environ;  // NOLINT(readability-redundant-declaration): not every libc's unistd.h declares it
#endif

namespace floserver::core {

#ifdef _WIN32

namespace {

class Store {
public:
    explicit Store(bool read_only) {
        DWORD flags = CERT_SYSTEM_STORE_CURRENT_USER;
        if (read_only) {
            flags |= CERT_STORE_READONLY_FLAG | CERT_STORE_OPEN_EXISTING_FLAG;
        }
        handle_ = CertOpenStore(CERT_STORE_PROV_SYSTEM_W, 0, 0, flags, L"Root");
    }
    ~Store() {
        if (handle_ != nullptr) {
            CertCloseStore(handle_, 0);
        }
    }
    Store(const Store&) = delete;
    Store& operator=(const Store&) = delete;
    Store(Store&&) = delete;
    Store& operator=(Store&&) = delete;
    [[nodiscard]] HCERTSTORE get() const { return handle_; }

private:
    HCERTSTORE handle_ = nullptr;
};

class Context {
public:
    explicit Context(std::span<const std::uint8_t> der)
        : ctx_(CertCreateCertificateContext(X509_ASN_ENCODING, der.data(), static_cast<DWORD>(der.size()))) {}
    explicit Context(PCCERT_CONTEXT owned) : ctx_(owned) {}
    ~Context() {
        if (ctx_ != nullptr) {
            CertFreeCertificateContext(ctx_);
        }
    }
    Context(const Context&) = delete;
    Context& operator=(const Context&) = delete;
    Context(Context&&) = delete;
    Context& operator=(Context&&) = delete;
    [[nodiscard]] PCCERT_CONTEXT get() const { return ctx_; }
    PCCERT_CONTEXT release() {
        PCCERT_CONTEXT c = ctx_;
        ctx_ = nullptr;
        return c;
    }

private:
    PCCERT_CONTEXT ctx_ = nullptr;
};

std::string last_error_text(const char* what) { return std::string(what) + " failed (" + std::to_string(GetLastError()) + ")"; }

// Only a FloServer-made CA is ever added: one with critical Name Constraints
// and a server-only key purpose. A tampered ca.pem is refused, not trusted.
bool is_limited_ca(PCCERT_CONTEXT cert) {
    const CERT_INFO* info = cert->pCertInfo;
    const PCERT_EXTENSION nc = CertFindExtension(szOID_NAME_CONSTRAINTS, info->cExtension, info->rgExtension);
    if (nc == nullptr || nc->fCritical == FALSE) {
        return false;
    }
    DWORD size = 0;
    if (CertGetEnhancedKeyUsage(cert, CERT_FIND_EXT_ONLY_ENHKEY_USAGE_FLAG, nullptr, &size) == FALSE || size == 0) {
        return false;
    }
    std::vector<std::uint8_t> buf(size);
    auto* usage = reinterpret_cast<CERT_ENHKEY_USAGE*>(buf.data());
    if (CertGetEnhancedKeyUsage(cert, CERT_FIND_EXT_ONLY_ENHKEY_USAGE_FLAG, usage, &size) == FALSE) {
        return false;
    }
    return usage->cUsageIdentifier == 1 && std::string_view(usage->rgpszUsageIdentifier[0]) == szOID_PKIX_KP_SERVER_AUTH;
}

bool was_cancelled() {
    const DWORD e = GetLastError();
    return e == ERROR_CANCELLED || static_cast<HRESULT>(e) == HRESULT_FROM_WIN32(ERROR_CANCELLED);
}

}  // namespace

TrustState ca_trust_state(std::span<const std::uint8_t> certificate_der) {
    const Context cert(certificate_der);
    const Store store(true);
    if (cert.get() == nullptr || store.get() == nullptr) {
        return TrustState::NotTrusted;
    }
    const Context found(CertFindCertificateInStore(store.get(), X509_ASN_ENCODING, 0, CERT_FIND_EXISTING, cert.get(), nullptr));
    return found.get() != nullptr ? TrustState::Trusted : TrustState::NotTrusted;
}

bool trust_ca(std::span<const std::uint8_t> certificate_der, bool& cancelled, std::string& error) {
    cancelled = false;
    const Context cert(certificate_der);
    if (cert.get() == nullptr || !is_limited_ca(cert.get())) {
        error = "this isn't a FloServer certificate authority limited to localhost, so it won't be added";
        return false;
    }
    const Store store(false);
    if (store.get() == nullptr) {
        error = last_error_text("opening your certificate store");
        return false;
    }
    // Windows shows its security prompt here and waits for the answer.
    if (CertAddEncodedCertificateToStore(store.get(), X509_ASN_ENCODING, certificate_der.data(),
                                         static_cast<DWORD>(certificate_der.size()), CERT_STORE_ADD_USE_EXISTING,
                                         nullptr) == FALSE) {
        cancelled = was_cancelled();
        error = cancelled ? "you said no to Windows' prompt" : last_error_text("adding the certificate");
        return false;
    }
    return true;
}

bool untrust_ca(std::span<const std::uint8_t> certificate_der, bool& cancelled, std::string& error) {
    cancelled = false;
    const Context cert(certificate_der);
    const Store store(false);
    if (cert.get() == nullptr || store.get() == nullptr) {
        error = last_error_text("opening your certificate store");
        return false;
    }
    Context found(CertFindCertificateInStore(store.get(), X509_ASN_ENCODING, 0, CERT_FIND_EXISTING, cert.get(), nullptr));
    if (found.get() == nullptr) {
        return true;
    }
    // CertDeleteCertificateFromStore frees the context, also on failure.
    if (CertDeleteCertificateFromStore(found.release()) == FALSE) {
        cancelled = was_cancelled();
        error = cancelled ? "you said no to Windows' prompt" : last_error_text("removing the certificate");
        return false;
    }
    return true;
}

#elif defined(__APPLE__)

TrustState ca_trust_state(std::span<const std::uint8_t> /*certificate_der*/) { return TrustState::Unsupported; }

bool trust_ca(std::span<const std::uint8_t> /*certificate_der*/, bool& cancelled, std::string& error) {
    cancelled = false;
    error = "adding the certificate authority isn't automatic on this system yet; add ca.pem to your browser or system trust store by hand";
    return false;
}

bool untrust_ca(std::span<const std::uint8_t> /*certificate_der*/, bool& cancelled, std::string& /*error*/) {
    cancelled = false;
    return true;
}

#else  // Linux and the other Unix systems (D36.7)

namespace {

namespace fs = std::filesystem;
using namespace std::chrono_literals;

// The system stores FloServer knows: where its file goes and the command
// that rebuilds the store from it.
struct SystemStore {
    fs::path file;
    std::vector<std::string> rebuild;  // the program's absolute path first
};

// The programs run as root are taken from their system folders, never from
// the user's PATH (a folder earlier on it would run as root).
std::optional<fs::path> system_program(std::initializer_list<const char*> candidates) {
    for (const char* c : candidates) {
        std::error_code ec;
        if (fs::is_regular_file(c, ec)) {
            return fs::path(c);
        }
    }
    return std::nullopt;
}

std::optional<SystemStore> system_store() {
    std::error_code ec;
    if (fs::is_directory("/usr/local/share/ca-certificates", ec)) {  // Debian, Ubuntu
        if (const auto p = system_program({"/usr/sbin/update-ca-certificates", "/usr/bin/update-ca-certificates"})) {
            return SystemStore{"/usr/local/share/ca-certificates/floserver-local-ca.crt", {p->string()}};
        }
        return std::nullopt;
    }
    if (fs::is_directory("/etc/pki/ca-trust/source/anchors", ec)) {  // Fedora, RHEL
        if (const auto p = system_program({"/usr/bin/update-ca-trust", "/usr/sbin/update-ca-trust"})) {
            return SystemStore{"/etc/pki/ca-trust/source/anchors/floserver-local-ca.pem", {p->string(), "extract"}};
        }
        return std::nullopt;
    }
    if (fs::is_directory("/etc/ca-certificates/trust-source/anchors", ec)) {  // Arch
        if (const auto p = system_program({"/usr/bin/update-ca-trust", "/usr/sbin/update-ca-trust"})) {
            return SystemStore{"/etc/ca-certificates/trust-source/anchors/floserver-local-ca.crt", {p->string(), "extract"}};
        }
        return std::nullopt;
    }
    return std::nullopt;
}

std::string pem_of(std::span<const std::uint8_t> der) {
    const std::string b64 = to_base64(der);
    std::string out = "-----BEGIN CERTIFICATE-----\n";
    for (std::size_t i = 0; i < b64.size(); i += 64) {
        out += b64.substr(i, 64) + "\n";
    }
    return out + "-----END CERTIFICATE-----\n";
}

std::optional<fs::path> home_dir() {
    const auto home = get_env("HOME");
    if (!home || home->empty()) {
        return std::nullopt;
    }
    return path_from_utf8(*home);
}

// A folder only this user can read, for the certificate certutil reads;
// removed with it.
class PrivateTemp {
public:
    PrivateTemp() {
        std::string templ = (fs::temp_directory_path() / "floserver-trust-XXXXXX").string();
        if (mkdtemp(templ.data()) != nullptr) {
            dir_ = templ;
        }
    }
    ~PrivateTemp() {
        std::error_code ec;
        if (!dir_.empty()) {
            fs::remove_all(dir_, ec);
        }
    }
    PrivateTemp(const PrivateTemp&) = delete;
    PrivateTemp& operator=(const PrivateTemp&) = delete;
    PrivateTemp(PrivateTemp&&) = delete;
    PrivateTemp& operator=(PrivateTemp&&) = delete;
    [[nodiscard]] const fs::path& dir() const { return dir_; }

private:
    fs::path dir_;
};

// certutil with `args`: its exit code and what it printed (standard output
// only; nothing on standard input). Nothing when it couldn't run or took
// more than 30 s (then it's ended).
struct Run {
    int code = -1;
    std::string out;
};
std::optional<Run> certutil(const std::vector<std::string>& args) {
    const auto program = first_on_path("certutil");
    if (!program) {
        return std::nullopt;
    }
    std::array<int, 2> pipe_fds{};
    // Close-on-exec: a program started meanwhile by another thread doesn't
    // keep its write end open (certutil gets it through dup2).
    if (pipe2(pipe_fds.data(), O_CLOEXEC) != 0) {
        return std::nullopt;
    }
    posix_spawn_file_actions_t actions{};
    posix_spawn_file_actions_init(&actions);
    posix_spawn_file_actions_addopen(&actions, 0, "/dev/null", O_RDONLY, 0);
    posix_spawn_file_actions_adddup2(&actions, pipe_fds[1], 1);
    posix_spawn_file_actions_addopen(&actions, 2, "/dev/null", O_WRONLY, 0);
    posix_spawn_file_actions_addclose(&actions, pipe_fds[0]);
    posix_spawn_file_actions_addclose(&actions, pipe_fds[1]);
    std::vector<std::string> all = {program->string()};
    all.insert(all.end(), args.begin(), args.end());
    std::vector<char*> argv;
    argv.reserve(all.size() + 1);
    for (std::string& a : all) {
        argv.push_back(a.data());
    }
    argv.push_back(nullptr);
    pid_t pid = 0;
    const int rc = posix_spawn(&pid, program->c_str(), &actions, nullptr, argv.data(), environ);
    posix_spawn_file_actions_destroy(&actions);
    close(pipe_fds[1]);
    if (rc != 0) {
        close(pipe_fds[0]);
        return std::nullopt;
    }
    Run run;
    const auto deadline = std::chrono::steady_clock::now() + 30s;
    std::array<char, 4096> buf{};
    bool timed_out = false;
    for (;;) {
        const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now());
        if (left.count() <= 0) {
            timed_out = true;
            break;
        }
        pollfd p{pipe_fds[0], POLLIN, 0};
        const int ready = poll(&p, 1, static_cast<int>(left.count()));
        if (ready < 0 && errno == EINTR) {
            continue;
        }
        if (ready <= 0) {
            timed_out = ready == 0;
            break;
        }
        const ssize_t n = read(pipe_fds[0], buf.data(), buf.size());
        if (n < 0 && errno == EINTR) {
            continue;
        }
        if (n <= 0) {
            break;
        }
        if (run.out.size() < std::size_t{4} * 1024 * 1024) {
            run.out.append(buf.data(), static_cast<std::size_t>(n));
        }
    }
    close(pipe_fds[0]);
    if (timed_out) {
        kill(pid, SIGKILL);
    }
    int status = 0;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
    }
    if (timed_out) {
        return std::nullopt;
    }
    run.code = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
    return run;
}

std::string missing_certutil() {
    return "NSS's certutil isn't installed, so browsers' certificates can't be changed. Install it with: " +
           certutil_install_hint(read_small_file("/etc/os-release", std::size_t{64} * 1024).value_or("")) +
           " (then run flo trust again)";
}

std::string db_arg(const fs::path& db) { return "sql:" + db.string(); }

// An entry of a store: its name and its trust ("C,," ...).
struct NssEntry {
    std::string nickname;
    std::string trust;
};

// The store's entries (certutil -L's table), or nothing when it can't be read.
std::optional<std::vector<NssEntry>> nss_entries(const fs::path& db) {
    const auto run = certutil({"-d", db_arg(db), "-L"});
    if (!run || run->code != 0) {
        return std::nullopt;
    }
    std::vector<NssEntry> out;
    std::size_t start = 0;
    while (start < run->out.size()) {
        const auto end = run->out.find('\n', start);
        std::string line = run->out.substr(start, end == std::string::npos ? std::string::npos : end - start);
        start = end == std::string::npos ? run->out.size() : end + 1;
        while (!line.empty() && (line.back() == ' ' || line.back() == '\r')) {
            line.pop_back();
        }
        const auto gap = line.find_last_of(' ');
        if (gap == std::string::npos) {
            continue;
        }
        const std::string trust = line.substr(gap + 1);
        std::string nick = line.substr(0, gap);
        while (!nick.empty() && nick.back() == ' ') {
            nick.pop_back();
        }
        // The header lines have no "x,y,z" trust column.
        if (nick.empty() || std::count(trust.begin(), trust.end(), ',') != 2 || nick == "Certificate Nickname") {
            continue;
        }
        out.push_back({nick, trust});
    }
    return out;
}

// FloServer's CA in the store under whatever name it has there (a copy
// imported by hand counts), found by its bytes.
struct Found {
    bool readable = false;
    std::optional<NssEntry> entry;
};
Found nss_find(const fs::path& db, std::span<const std::uint8_t> der) {
    Found f;
    const auto entries = nss_entries(db);
    if (!entries) {
        return f;
    }
    f.readable = true;
    const std::string want(reinterpret_cast<const char*>(der.data()), der.size());
    for (const NssEntry& e : *entries) {
        const auto raw = certutil({"-d", db_arg(db), "-L", "-n", e.nickname, "-r"});
        if (raw && raw->code == 0 && raw->out == want) {
            f.entry = e;
            return f;
        }
    }
    return f;
}

// Trusted to issue server certificates: a C in the trust's first (SSL) part.
bool ssl_trusted(const std::string& trust) {
    const std::string ssl = trust.substr(0, trust.find(','));
    return ssl.find('C') != std::string::npos;
}

// Chromium's store as its browsers use it: the old folder while it's
// there, else the one Chromium uses since M146.
fs::path chromium_db(const fs::path& home) {
    std::error_code ec;
    return fs::exists(home / ".pki" / "nssdb", ec) ? home / ".pki" / "nssdb" : home / ".local" / "share" / "pki" / "nssdb";
}

}  // namespace

std::vector<NssDatabase> nss_databases(const fs::path& home) {
    std::vector<NssDatabase> out;
    std::error_code ec;
    out.push_back({chromium_db(home), true});
    // Chromium as a snap (Ubuntu's), with its own store once it has run.
    if (fs::is_regular_file(home / "snap" / "chromium" / "current" / ".pki" / "nssdb" / "cert9.db", ec)) {
        out.push_back({home / "snap" / "chromium" / "current" / ".pki" / "nssdb", false});
    }
    // Firefox: each profile with a cert9.db (packaged, the XDG folder since
    // Firefox 147, snap, flatpak).
    for (const fs::path& root : {home / ".mozilla" / "firefox", home / ".config" / "mozilla" / "firefox",
                                 home / "snap" / "firefox" / "common" / ".mozilla" / "firefox",
                                 home / ".var" / "app" / "org.mozilla.firefox" / ".mozilla" / "firefox"}) {
        for (fs::directory_iterator it(root, ec), end; !ec && it != end; it.increment(ec)) {
            std::error_code e;
            if (it->is_directory(e) && fs::is_regular_file(it->path() / "cert9.db", e)) {
                out.push_back({it->path(), false});
            }
        }
        ec.clear();
    }
    return out;
}

bool ca_in_system_store(std::span<const std::uint8_t> der) {
    const auto store = system_store();
    return store && read_small_file(store->file, std::size_t{64} * 1024) == pem_of(der);
}

TrustState ca_trust_state(std::span<const std::uint8_t> der) {
    // Trusted when Chromium's store trusts it (browsers are what HTTPS is
    // for), or the system's store has it. The service asks every few
    // seconds: the answer is kept while Chromium's store file is unchanged,
    // and a store that can't be read just now keeps the last answer.
    if (ca_in_system_store(der)) {
        return TrustState::Trusted;
    }
    const auto home = home_dir();
    if (!home || !first_on_path("certutil")) {
        return TrustState::NotTrusted;
    }
    const fs::path db = chromium_db(*home);
    std::error_code ec;
    const auto stamp = fs::last_write_time(db / "cert9.db", ec);
    if (ec) {
        return TrustState::NotTrusted;  // no store yet
    }
    static std::mutex m;
    static std::string last_key;
    static std::optional<TrustState> last;
    const std::string key = nss_nickname(der) + "|" + db.string() + "|" +
                            std::to_string(stamp.time_since_epoch().count());
    {
        const std::lock_guard lock(m);
        if (last && last_key == key) {
            return *last;
        }
    }
    const Found found = nss_find(db, der);
    const std::lock_guard lock(m);
    if (!found.readable) {
        return last.value_or(TrustState::NotTrusted);
    }
    const TrustState state = found.entry && ssl_trusted(found.entry->trust) ? TrustState::Trusted : TrustState::NotTrusted;
    last = state;
    last_key = key;
    return state;
}

bool trust_ca(std::span<const std::uint8_t> der, bool& cancelled, std::string& error) {
    cancelled = false;
    error.clear();
    const auto home = home_dir();
    if (!home) {
        error = "HOME isn't set";
        return false;
    }
    if (!first_on_path("certutil")) {
        error = missing_certutil();
        return false;
    }
    const PrivateTemp temp;
    if (temp.dir().empty()) {
        error = "can't make a private temporary folder";
        return false;
    }
    const fs::path pem = temp.dir() / "ca.pem";
    if (!write_private_file_atomically(pem, pem_of(der), error)) {
        return false;
    }
    const std::string nick = nss_nickname(der);
    bool chromium_ok = false;
    std::string notes;
    const auto note = [&notes](const fs::path& db, const std::string& why) {
        notes += (notes.empty() ? "" : "; ") + db.string() + ": " + why;
    };
    // Each store on its own: one that fails (a Firefox profile with a
    // Primary Password) doesn't stop the others.
    for (const NssDatabase& db : nss_databases(*home)) {
        std::error_code ec;
        if (db.chromium && !fs::exists(db.dir / "cert9.db", ec)) {
            // Chromium's store isn't made yet: made as Chromium would, owner-only.
            fs::create_directories(db.dir, ec);
            fs::permissions(db.dir, fs::perms::owner_all, fs::perm_options::replace, ec);
            const auto made = certutil({"-d", db_arg(db.dir), "-N", "--empty-password"});
            if (!made || made->code != 0) {
                note(db.dir, "the store couldn't be made");
                continue;
            }
        }
        const Found found = nss_find(db.dir, der);
        if (!found.readable) {
            note(db.dir, "it can't be read");
            continue;
        }
        if (found.entry && ssl_trusted(found.entry->trust)) {
            chromium_ok = chromium_ok || db.chromium;
            continue;
        }
        // There but not trusted (turned off, or left by a failed add): its
        // trust set again. Not there: added. C,,: trusted to issue server
        // certificates (its own name constraints keep that to localhost).
        const auto run = found.entry ? certutil({"-d", db_arg(db.dir), "-M", "-n", found.entry->nickname, "-t", "C,,"})
                                     : certutil({"-d", db_arg(db.dir), "-A", "-t", "C,,", "-n", nick, "-i", pem.string()});
        const Found after = nss_find(db.dir, der);
        if (!run || run->code != 0 || !after.entry || !ssl_trusted(after.entry->trust)) {
            if (!found.entry && after.entry) {
                (void)certutil({"-d", db_arg(db.dir), "-D", "-n", after.entry->nickname});  // no half-added copy
            }
            note(db.dir, db.chromium ? "certutil couldn't add it" : "certutil couldn't add it (a Firefox Primary Password?)");
            continue;
        }
        chromium_ok = chromium_ok || db.chromium;
    }
    error = notes;
    if (!chromium_ok) {
        error = "it couldn't be added to Chromium's store (" + notes + ")";
    }
    return chromium_ok;
}

bool trust_ca_system(std::span<const std::uint8_t> der, bool& cancelled, std::string& error) {
    cancelled = false;
    const auto store = system_store();
    if (!store) {
        error = "FloServer doesn't know this system's certificate store";
        return false;
    }
    if (ca_in_system_store(der)) {
        return true;
    }
    const auto pkexec = system_program({"/usr/bin/pkexec"});
    if (!pkexec) {
        error = "pkexec (polkit) isn't installed";
        return false;
    }
    // One prompt: a shell, run as root, that writes the certificate (in the
    // script itself: a file of this user's could be swapped first) and
    // rebuilds the store. The PEM is base64 lines; the paths are fixed.
    // rm first: a link planted at the file's place isn't followed.
    std::string script = "umask 022 && /bin/rm -f '" + store->file.string() + "' && printf '%s' '" + pem_of(der) +
                         "' > '" + store->file.string() + "' && '" + store->rebuild.front() + "'";
    for (std::size_t i = 1; i < store->rebuild.size(); ++i) {
        script += " " + store->rebuild[i];
    }
    const auto code = run_and_wait(*pkexec, {"/bin/sh", "-c", script}, 300s, error);
    if (!code) {
        return false;
    }
    if (*code == 126 || *code == 127) {  // pkexec: dismissed, or not authorised
        cancelled = *code == 126;
        error = cancelled ? "you said no to the password prompt" : "the system didn't allow it";
        return false;
    }
    if (*code != 0 || !ca_in_system_store(der)) {
        error = "adding it to the system's store failed (exit " + std::to_string(*code) + ")";
        return false;
    }
    return true;
}

bool untrust_ca(std::span<const std::uint8_t> der, bool& cancelled, std::string& error) {
    cancelled = false;
    if (const auto home = home_dir()) {
        std::vector<NssDatabase> dbs = nss_databases(*home);
        // Both of Chromium's folders: it may have been added to the other one.
        dbs.push_back({home->string() + "/.local/share/pki/nssdb", false});
        dbs.push_back({home->string() + "/.pki/nssdb", false});
        bool any = false;
        for (const NssDatabase& db : dbs) {
            std::error_code ec;
            if (!fs::exists(db.dir / "cert9.db", ec)) {
                continue;
            }
            any = true;
            if (!first_on_path("certutil")) {
                error = missing_certutil();
                return false;
            }
            // Every copy, whatever its name (8 at most).
            for (int i = 0; i < 8; ++i) {
                const Found found = nss_find(db.dir, der);
                if (!found.entry) {
                    break;
                }
                (void)certutil({"-d", db_arg(db.dir), "-D", "-n", found.entry->nickname});
            }
            if (nss_find(db.dir, der).entry) {
                error = "certutil couldn't remove it from " + db.dir.string();
                return false;
            }
        }
        (void)any;
    }
    const auto store = system_store();
    std::error_code ec;
    if (store && fs::exists(store->file, ec)) {
        const SystemStore& st = *store;
        const fs::path pkexec = system_program({"/usr/bin/pkexec"}).value_or(fs::path());
        if (pkexec.empty()) {
            error = "remove " + st.file.string() + " as root, then run " + st.rebuild.front();
            return false;
        }
        std::string script = "/bin/rm -f '" + st.file.string() + "' && '" + st.rebuild.front() + "'";
        for (std::size_t i = 1; i < st.rebuild.size(); ++i) {
            script += " " + st.rebuild[i];
        }
        const auto code = run_and_wait(pkexec, {"/bin/sh", "-c", script}, 300s, error);
        if (!code || *code != 0) {
            cancelled = code && *code == 126;
            error = cancelled ? "you said no to the password prompt" : "removing it from the system's store failed";
            return false;
        }
    }
    return true;
}

#endif

#if defined(_WIN32) || defined(__APPLE__)
bool trust_ca_system(std::span<const std::uint8_t> /*certificate_der*/, bool& cancelled, std::string& error) {
    cancelled = false;
    error = "the system's store is only for Linux";
    return false;
}
bool ca_in_system_store(std::span<const std::uint8_t> /*certificate_der*/) { return false; }
std::vector<NssDatabase> nss_databases(const std::filesystem::path& /*home*/) { return {}; }
#endif

std::string nss_nickname(std::span<const std::uint8_t> der) {
    const auto digest = sha256(std::string_view(reinterpret_cast<const char*>(der.data()), der.size()));
    return "FloServer local CA " + to_hex(digest).substr(0, 16);
}

std::string certutil_install_hint(const std::string& os_release) {
    std::string ids;
    std::size_t start = 0;
    while (start < os_release.size()) {
        const auto end = os_release.find('\n', start);
        const std::string line = os_release.substr(start, end == std::string::npos ? std::string::npos : end - start);
        if (line.starts_with("ID=") || line.starts_with("ID_LIKE=")) {
            ids += " " + line.substr(line.find('=') + 1) + " ";
        }
        start = end == std::string::npos ? os_release.size() : end + 1;
    }
    const auto is = [&ids](const char* id) {
        return ids.find(std::string(" ") + id) != std::string::npos || ids.find(std::string("\"") + id) != std::string::npos;
    };
    if (is("fedora") || is("rhel") || is("centos")) {
        return "sudo dnf install nss-tools";
    }
    if (is("arch")) {
        return "sudo pacman -S nss";
    }
    if (is("suse") || is("opensuse")) {
        return "sudo zypper install mozilla-nss-tools";
    }
    return "sudo apt install libnss3-tools";
}

}  // namespace floserver::core
