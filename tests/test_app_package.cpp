// The Linux package (D36.13): where the installed copy lives, and unpacking
// a downloaded package for flo update.

#include "floserver/core/app_package.h"
#include "floserver/core/downloader.h"
#include "floserver/core/process.h"

#include "test_util.h"

#include <doctest/doctest.h>

#include <cstdlib>

using namespace floserver::core;
using namespace test_util;

#ifndef _WIN32

namespace {

// <app>/<version>/bin with the three programs, and <app>/current -> `current`.
void lay_out(const fs::path& app, const std::string& version, const std::string& current) {
    for (const char* p : {"flo", "floserverd", "floserver-shim"}) {
        write_file(app / version / "bin" / p, "#!/bin/sh\n");
    }
    std::error_code ec;
    fs::remove(app / "current", ec);
    if (!current.empty()) {
        fs::create_directory_symlink(current, app / "current");
    }
}

// floserver-<version>/... as make-tarball.sh lays it out, made with tar.
fs::path make_package(const fs::path& dir, const std::string& version, const std::string& version_file,
                      bool with_shim = true) {
    const fs::path top = dir / ("floserver-" + version);
    write_file(top / "VERSION", version_file + "\n");
    write_file(top / "install.sh", "#!/bin/sh\necho installed\n");
    write_file(top / "bin" / "flo", "flo");
    write_file(top / "bin" / "floserverd", "floserverd");
    if (with_shim) {
        write_file(top / "bin" / "floserver-shim", "shim");
    }
    const fs::path out = dir / ("FloServer-" + version + "-linux-x64.tar.gz");
    const std::string command = "tar -C '" + dir.string() + "' -czf '" + out.string() + "' 'floserver-" + version + "'";
    REQUIRE(std::system(command.c_str()) == 0);  // NOLINT(cert-env33-c,concurrency-mt-unsafe): the test's own fixed command
    fs::remove_all(top);
    return out;
}

Sha256Digest digest_of(const fs::path& file) {
    const auto d = digest_file(file);
    REQUIRE(d.has_value());
    return d->sha256;
}

}  // namespace

TEST_CASE("package: a program in <app>/<version>/bin is named through <app>/current") {
    const TempDir tmp;
    const fs::path app = tmp.path() / "app";
    lay_out(app, "1.2.0", "1.2.0");
    lay_out(app, "1.1.0", "1.2.0");
    CHECK(stable_folder(app / "1.2.0" / "bin") == app / "current" / "bin");
    // An older version, still running during an update: its own folder.
    CHECK(stable_folder(app / "1.1.0" / "bin") == app / "1.1.0" / "bin");
    CHECK(stable_folder(app / "current" / "bin") == app / "current" / "bin");
    // No current link, a build folder, another folder: as they are.
    lay_out(app, "1.2.0", "");
    CHECK(stable_folder(app / "1.2.0" / "bin") == app / "1.2.0" / "bin");
    CHECK(stable_folder(tmp.path() / "build" / "bin") == tmp.path() / "build" / "bin");
    CHECK(stable_folder(app / "1.2.0") == app / "1.2.0");
    // current as a real folder, not a link: not the package.
    fs::create_directories(app / "current");
    CHECK(stable_folder(app / "1.2.0" / "bin") == app / "1.2.0" / "bin");
}

TEST_CASE("package: flo knows the <app> folder it's installed in") {
    const TempDir tmp;
    const fs::path app = tmp.path() / "app";
    lay_out(app, "1.2.0", "1.2.0");
    REQUIRE(package_app_folder(app / "current" / "bin" / "flo").has_value());
    CHECK(*package_app_folder(app / "current" / "bin" / "flo") == app);
    CHECK_FALSE(package_app_folder(app / "1.2.0" / "bin" / "flo").has_value());
    CHECK_FALSE(package_app_folder(tmp.path() / "build" / "bin" / "flo").has_value());
}

TEST_CASE("package: a downloaded package is unpacked only as the list has it") {
    const TempDir tmp;
    const fs::path app = tmp.path() / "app";
    fs::create_directories(app);
    const fs::path work = tmp.path() / "work";
    fs::create_directories(work);
    std::string error;

    SUBCASE("unpacked beside the versions, its top folder dropped") {
        const fs::path package = make_package(work, "1.3.0", "1.3.0");
        const auto out = unpack_package(package, digest_of(package), "1.3.0", app, error);
        INFO(error);
        REQUIRE(out.has_value());
        CHECK(out->parent_path() == app);
        CHECK(out->filename().string().starts_with(".unpacked-1.3.0-"));
        CHECK(read_file(*out / "bin" / "floserverd") == "floserverd");
        CHECK(fs::exists(*out / "install.sh"));
        // A second one at the same time gets a folder of its own.
        const auto second = unpack_package(package, digest_of(package), "1.3.0", app, error);
        REQUIRE(second.has_value());
        CHECK(*second != *out);
        CHECK(fs::exists(*out / "install.sh"));
    }
    SUBCASE("other bytes than the list's are refused") {
        const fs::path package = make_package(work, "1.3.0", "1.3.0");
        Sha256Digest wrong = digest_of(package);
        wrong[0] ^= 1;
        CHECK_FALSE(unpack_package(package, wrong, "1.3.0", app, error).has_value());
        CHECK_FALSE(error.empty());
        CHECK(fs::is_empty(app));
    }
    SUBCASE("a package of another version is refused") {
        const fs::path package = make_package(work, "1.3.0", "1.2.9");
        CHECK_FALSE(unpack_package(package, digest_of(package), "1.3.0", app, error).has_value());
        CHECK(error.find("1.2.9") != std::string::npos);
        CHECK(fs::is_empty(app));
    }
    SUBCASE("a package without one of its programs is refused") {
        const fs::path package = make_package(work, "1.3.0", "1.3.0", false);
        CHECK_FALSE(unpack_package(package, digest_of(package), "1.3.0", app, error).has_value());
        CHECK(error.find("floserver-shim") != std::string::npos);
        CHECK(fs::is_empty(app));
    }
    SUBCASE("a version that isn't x.y.z names no folder") {
        const fs::path package = make_package(work, "1.3.0", "1.3.0");
        for (const char* bad : {"../1.3.0", "1.3", "1.3.0.1", ""}) {
            CAPTURE(bad);
            CHECK_FALSE(unpack_package(package, digest_of(package), bad, app, error).has_value());
        }
    }
}

#endif
