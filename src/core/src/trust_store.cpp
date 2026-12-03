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

#include <cstdlib>  // mkdtemp

#include <chrono>
#include <optional>
#include <string_view>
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

// A folder only this user can read, for the certificate certutil and
// pkexec read; removed with it.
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

std::optional<int> certutil(const std::vector<std::string>& args, std::string& error) {
    const auto program = first_on_path("certutil");
    if (!program) {
        error = "certutil";
        return std::nullopt;
    }
    return run_and_wait(*program, args, 30s, error);
}

std::string missing_certutil() {
    return "NSS's certutil isn't installed, so browsers' certificates can't be changed. Install it with: " +
           certutil_install_hint(read_small_file("/etc/os-release", std::size_t{64} * 1024).value_or("")) +
           " (then run flo trust again)";
}

bool nss_has(const fs::path& db, const std::string& nick) {
    std::string error;
    const auto code = certutil({"-d", "sql:" + db.string(), "-L", "-n", nick}, error);
    return code && *code == 0;
}

}  // namespace

std::vector<NssDatabase> nss_databases(const fs::path& home) {
    std::vector<NssDatabase> out;
    std::error_code ec;
    // Chromium (and Chrome, Edge, Brave...): its old folder while it's
    // there, else the one it uses since M146.
    if (fs::exists(home / ".pki" / "nssdb", ec)) {
        out.push_back({home / ".pki" / "nssdb", true});
    } else {
        fs::path data = home / ".local" / "share";
        if (const auto xdg = get_env("XDG_DATA_HOME"); xdg && !xdg->empty() && xdg->front() == '/') {
            data = path_from_utf8(*xdg);
        }
        out.push_back({data / "pki" / "nssdb", true});
    }
    // Firefox: each profile with a cert9.db (packaged, snap, flatpak).
    for (const fs::path& root : {home / ".mozilla" / "firefox", home / "snap" / "firefox" / "common" / ".mozilla" / "firefox",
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
    // Trusted when Chromium's store has it (browsers are what HTTPS is for),
    // or the system's does.
    if (ca_in_system_store(der)) {
        return TrustState::Trusted;
    }
    const auto home = home_dir();
    if (!home || !first_on_path("certutil")) {
        return TrustState::NotTrusted;
    }
    const std::string nick = nss_nickname(der);
    for (const NssDatabase& db : nss_databases(*home)) {
        std::error_code ec;
        if (db.chromium && fs::exists(db.dir, ec) && nss_has(db.dir, nick)) {
            return TrustState::Trusted;
        }
    }
    return TrustState::NotTrusted;
}

bool trust_ca(std::span<const std::uint8_t> der, bool& cancelled, std::string& error) {
    cancelled = false;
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
    for (const NssDatabase& db : nss_databases(*home)) {
        std::error_code ec;
        if (db.chromium && !fs::exists(db.dir / "cert9.db", ec)) {
            // Chromium's store isn't made yet: made as Chromium would, owner-only.
            fs::create_directories(db.dir, ec);
            fs::permissions(db.dir, fs::perms::owner_all, fs::perm_options::replace, ec);
            const auto made = certutil({"-d", "sql:" + db.dir.string(), "-N", "--empty-password"}, error);
            if (!made || *made != 0) {
                error = "can't make the browser certificate store " + db.dir.string();
                return false;
            }
        }
        if (nss_has(db.dir, nick)) {
            continue;
        }
        // C,,: trusted to issue server certificates (its own name
        // constraints keep that to localhost names).
        const auto added = certutil({"-d", "sql:" + db.dir.string(), "-A", "-t", "C,,", "-n", nick, "-i", pem.string()}, error);
        if (!added || *added != 0) {
            error = "certutil couldn't add it to " + db.dir.string() + (db.chromium ? "" : " (is Firefox running?)");
            return false;
        }
    }
    return true;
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
    const auto install = system_program({"/usr/bin/install", "/bin/install"});
    const fs::path rebuild = store->rebuild.front();
    if (!pkexec || !install) {
        error = std::string(!pkexec ? "pkexec (polkit)" : "install") + " isn't installed in its system folder";
        return false;
    }
    const PrivateTemp temp;
    const fs::path pem = temp.dir() / "ca.pem";
    if (temp.dir().empty() || !write_private_file_atomically(pem, pem_of(der), error)) {
        error = error.empty() ? "can't make a private temporary folder" : error;
        return false;
    }
    // The temporary folder is this user's alone (0700): nobody can swap the
    // file before root copies it. root reads it anyway.
    // One prompt: a shell that copies it in and rebuilds the store; every
    // path in it is one FloServer chose (no spaces or quotes).
    std::string script = "'" + install->string() + "' -m 0644 '" + pem.string() + "' '" + store->file.string() + "' && '" +
                         rebuild.string() + "'";
    for (std::size_t i = 1; i < store->rebuild.size(); ++i) {
        script += " " + store->rebuild[i];
    }
    for (const std::string& part : {pem.string(), install->string(), rebuild.string()}) {
        if (part.find('\'') != std::string::npos) {
            error = "an unexpected character in " + part;
            return false;
        }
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
    if (*code != 0) {
        error = "adding it to the system's store failed (exit " + std::to_string(*code) + ")";
        return false;
    }
    return true;
}

bool untrust_ca(std::span<const std::uint8_t> der, bool& cancelled, std::string& error) {
    cancelled = false;
    if (const auto home = home_dir(); home && first_on_path("certutil")) {
        const std::string nick = nss_nickname(der);
        for (const NssDatabase& db : nss_databases(*home)) {
            std::error_code ec;
            if (!fs::exists(db.dir, ec)) {
                continue;
            }
            // Every copy under that name (certutil deletes one at a time).
            for (int i = 0; i < 8 && nss_has(db.dir, nick); ++i) {
                std::string ignored;
                (void)certutil({"-d", "sql:" + db.dir.string(), "-D", "-n", nick}, ignored);
            }
            if (nss_has(db.dir, nick)) {
                error = "certutil couldn't remove it from " + db.dir.string() + (db.chromium ? "" : " (is Firefox running?)");
                return false;
            }
        }
    }
    const auto store = system_store();
    std::error_code ec;
    if (store && fs::exists(store->file, ec)) {
        const auto pkexec = system_program({"/usr/bin/pkexec"});
        if (!pkexec) {
            error = "remove " + store->file.string() + " as root, then run " + store->rebuild.front();
            return false;
        }
        std::string script = "/bin/rm -f '" + store->file.string() + "' && '" + store->rebuild.front() + "'";
        for (std::size_t i = 1; i < store->rebuild.size(); ++i) {
            script += " " + store->rebuild[i];
        }
        const auto code = run_and_wait(*pkexec, {"/bin/sh", "-c", script}, 300s, error);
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
