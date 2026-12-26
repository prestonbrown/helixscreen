// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// Helpers shared by the update_checker_*.cpp files.

#include "system/update_checker.h"

#include <string>
#include <vector>

// Compile-time installer filename from Makefile (-DINSTALLER_FILENAME=...)
#ifndef INSTALLER_FILENAME
#define INSTALLER_FILENAME "install.sh"
#endif

namespace helix::update_checker_detail {

// The release the scheduler last installed successfully. It survives the restart the install
// causes, so a build that reports a version other than its release's is not reinstalled.
inline constexpr const char* kAutoInstalledVersionKey = "/update/auto_installed_version";

/// A signed manifest and its two signature files, as fetched.
struct SignedManifestFetch {
    HttpGetResult manifest;
    FetchedSignatures sigs; ///< statuses 0 also when the signatures were never asked for
};

SignedManifestFetch fetch_signed_manifest(const std::string& manifest_url, const HttpGet& get);

std::string describe_asset_keys(const std::vector<std::string>& asset_keys);
std::vector<std::string> this_build_release_asset_keys();
std::string this_board_display_name();
std::string resolve_tool(const std::string& name);
bool path_is_zip(const std::string& path);

} // namespace helix::update_checker_detail

namespace helix {
using update_checker_detail::fetch_signed_manifest;
} // namespace helix
