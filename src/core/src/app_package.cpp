#include "floserver/core/app_package.h"

#include "floserver/core/encoding.h"
#include "floserver/core/paths.h"
#include "floserver/core/tar_extract.h"
#include "floserver/core/version.h"

#include <array>
#include <random>
#include <string_view>
#include <system_error>

namespace floserver::core {

namespace fs = std::filesystem;

std::optional<fs::path> package_app_folder(const fs::path& program) {
    const fs::path bin = program.parent_path();
    const fs::path current = bin.parent_path();
    if (bin.filename() != "bin" || current.filename() != "current") {
        return std::nullopt;
    }
    std::error_code ec;
    if (!fs::is_symlink(fs::symlink_status(current, ec)) || ec) {
        return std::nullopt;
    }
    return current.parent_path();
}

std::optional<fs::path> unpack_package(const fs::path& archive, const Sha256Digest& sha256, const std::string& version,
                                       const fs::path& app, std::string& error) {
    const auto parsed = Version::parse(version);
    if (!parsed || parsed->parts().size() != 3 || parsed->to_string() != version) {
        error = "\"" + version + "\" isn't a FloServer version";
        return std::nullopt;
    }
    // A name of its own, so two updates at once don't share a folder.
    std::random_device random;
    fs::path target = app / path_from_utf8(".unpacked-" + version + "-" + std::to_string(random()));
    std::error_code ec;
    fs::remove_all(target, ec);
    if (ec) {
        error = "can't clear " + path_to_utf8(target) + ": " + error_text(ec);
        return std::nullopt;
    }
    // A package is a few tens of MB: far below these, which still stop a
    // bad archive from filling the disk.
    ZipLimits limits;
    limits.max_entries = 1000;
    limits.max_total_bytes = std::uint64_t{1} << 30;
    const ZipResult r = extract_tar_gz(archive, target, limits, sha256);
    if (!r.ok) {
        fs::remove_all(target, ec);
        error = "the package can't be unpacked: " + r.message;
        return std::nullopt;
    }
    const auto fail = [&](std::string message) -> std::optional<fs::path> {
        std::error_code ignored;
        fs::remove_all(target, ignored);
        error = std::move(message);
        return std::nullopt;
    };
    std::optional<std::string> read = read_small_file(target / "VERSION", 64);
    if (!read) {
        return fail("the package has no VERSION");
    }
    std::string text = std::move(*read);
    while (!text.empty() && (text.back() == '\n' || text.back() == '\r' || text.back() == ' ')) {
        text.pop_back();
    }
    if (text != version) {
        return fail("the package is FloServer " + text + ", not " + version);
    }
    static constexpr std::array<std::string_view, 4> kFiles = {"install.sh", "bin/flo", "bin/floserverd",
                                                                "bin/floserver-shim"};
    for (const std::string_view f : kFiles) {
        if (!fs::is_regular_file(fs::symlink_status(target / path_from_utf8(std::string(f)), ec))) {
            return fail("the package has no " + std::string(f));
        }
    }
    return target;
}

}  // namespace floserver::core
