// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file ui_user_icons.h
 * @brief The user's icon folder in the UI: `custom:<name>` sources for the <icon> widget,
 *        and the custom section of every icon picker (prestonbrown/helixscreen#939)
 *
 * @threading Main thread only
 */

#pragma once

#include <string>
#include <vector>

namespace helix::ui::user_icons {

/// Brings @p icons_dir (created when missing) into the icon widget and the pickers:
/// installs the image-icon resolver for `custom:` names and the pickers' custom icon
/// list. Converted masks are cached in @p cache_dir.
void init(const std::string& icons_dir, const std::string& cache_dir);

/// Withdraws both hooks.
void shutdown();

/// The `custom:` sources a picker offers now: rereads the folder and converts what is
/// new, keeping only icons that convert.
std::vector<std::string> pickable_sources();

/// The folder changed (an upload or a delete): rereads it, redraws any icon whose file
/// was replaced and withdraws any whose file went.
void refresh();

} // namespace helix::ui::user_icons
