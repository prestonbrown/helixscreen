// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <string>

/**
 * @file helix_version.h
 * @brief HelixScreen version information
 *
 * Version follows Semantic Versioning 2.0.0 (https://semver.org/):
 * - MAJOR: Incompatible API/config changes
 * - MINOR: New features, backwards compatible
 * - PATCH: Bug fixes only
 *
 * The version is defined in the VERSION.txt file at the project root
 * and passed via -DHELIX_VERSION during compilation.
 */

// Fallback if not defined (e.g., IDE parsing)
#ifndef HELIX_VERSION
#define HELIX_VERSION "dev"
#endif

#ifndef HELIX_VERSION_MAJOR
#define HELIX_VERSION_MAJOR 0
#endif

#ifndef HELIX_VERSION_MINOR
#define HELIX_VERSION_MINOR 0
#endif

#ifndef HELIX_VERSION_PATCH
#define HELIX_VERSION_PATCH 0
#endif

/// User-Agent for the HTTP requests that name the app: Moonraker, update checks,
/// diagnostics ingest, plugin backends and Android camera snapshots. Requests
/// built elsewhere (REST GETs, range downloads, IPP posts) do not set it.
#define HELIX_USER_AGENT "HelixScreen/" HELIX_VERSION

// Build type
#ifndef HELIX_BUILD_TYPE
#define HELIX_BUILD_TYPE "dev"
#endif

/**
 * @brief Get full version string
 * @return The contents of VERSION.txt, like "1.1.0" or "1.1.0-beta.1". The git
 *         hash is not part of it; helix_version_full() appends it.
 */
inline const char* helix_version() {
    return HELIX_VERSION;
}

/**
 * @brief Get the short git commit hash, or "unknown" outside a git checkout
 *
 * Out of line, and deliberately not a macro: the hash changes on every commit,
 * and a -D on the global compiler flags would put it on every translation
 * unit's command line, where it makes each one miss ccache's direct mode. It
 * reaches exactly one object, src/core/helix_version.cpp, through the generated
 * header. See scripts/gen-git-hash.sh.
 */
const char* helix_git_hash();

/**
 * @brief Get version with git hash
 * @return Version string like "1.1.0 (abc1234)"
 *
 * Out of line for the same reason, and because an inline definition reading the
 * hash would have a different body in TUs that saw the define and TUs that did
 * not, which is an ODR violation the linker resolves arbitrarily.
 */
const char* helix_version_full();

/**
 * @brief Check if version is at least the specified version
 * @param major Required major version
 * @param minor Required minor version (default 0)
 * @param patch Required patch version (default 0)
 * @return true if current version >= required version
 */
inline bool helix_version_at_least(int major, int minor = 0, int patch = 0) {
    if (HELIX_VERSION_MAJOR > major)
        return true;
    if (HELIX_VERSION_MAJOR < major)
        return false;
    if (HELIX_VERSION_MINOR > minor)
        return true;
    if (HELIX_VERSION_MINOR < minor)
        return false;
    return HELIX_VERSION_PATCH >= patch;
}

namespace helix {

/**
 * @brief helixscreen.org docs page for a release line
 * @param page Site path below the version, e.g. "guide/" or "guide/getting-started/"
 * @return URL like "https://helixscreen.org/1.1/guide/"
 *
 * The site serves every release line under its own major.minor and redirects
 * the stable line's prefix to the root, so a screen always opens the docs that
 * match what it runs, before and after its line is promoted.
 */
inline std::string docs_url(int major, int minor, const char* page) {
    return "https://helixscreen.org/" + std::to_string(major) + "." + std::to_string(minor) + "/" +
           page;
}

/// docs_url() for the running build's release line.
inline std::string docs_url(const char* page) {
    return docs_url(HELIX_VERSION_MAJOR, HELIX_VERSION_MINOR, page);
}

/// A docs URL as shown under a QR code: no scheme, no trailing slash.
inline std::string docs_url_text(const std::string& url) {
    std::string text = url.rfind("https://", 0) == 0 ? url.substr(8) : url;
    if (!text.empty() && text.back() == '/')
        text.pop_back();
    return text;
}

} // namespace helix
