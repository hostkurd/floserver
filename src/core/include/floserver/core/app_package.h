#pragma once

// The Linux package (D36.13): FloServer-<version>-linux-x64.tar.gz, which
// install.sh puts in <data>/app/<version>, with <data>/app/current a link
// to the version in use (packaging/linux/install.sh).
//
// `flo update` installs the package the service downloaded (update_service.h):
// unpack_package() unpacks it beside the installed versions, checked again
// against the signed list's SHA-256, and the unpacked install.sh --update
// does the rest, as a first install does.

#include "floserver/core/sha256.h"

#include <filesystem>
#include <optional>
#include <string>

namespace floserver::core {

// The package's <data>/app folder when `program` runs from it (named through
// <app>/current/bin, as sibling_program() names it); nothing for any other
// copy (a build folder, a hand-copied one).
[[nodiscard]] std::optional<std::filesystem::path> package_app_folder(const std::filesystem::path& program);

// The package `archive` unpacked to <app>/.unpacked-<version> (anything left
// there from before goes first): every byte checked against `sha256`, and
// only when it holds that version's VERSION, install.sh and bin/flo,
// bin/floserverd and bin/floserver-shim. The folder, or nothing with `error`.
[[nodiscard]] std::optional<std::filesystem::path> unpack_package(const std::filesystem::path& archive,
                                                                  const Sha256Digest& sha256,
                                                                  const std::string& version,
                                                                  const std::filesystem::path& app,
                                                                  std::string& error);

}  // namespace floserver::core
