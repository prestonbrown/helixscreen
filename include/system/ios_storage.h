// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <string>

namespace helix {

/// Where the iOS app reads and writes. The bundle is read-only and signed, so the
/// packaged ui_xml/ and assets/ are read where they ship, and only the user's
/// config lives in the app's writable Application Support directory, which an
/// app update leaves in place. Cache and state need no entry: iOS sets $HOME to
/// the app's own container, and their $HOME fallbacks land there.
struct IosStorageLayout {
    /// The bundle's resource directory (HELIX_DATA_DIR): ui_xml/, assets/.
    std::string data_dir;
    /// The live config directory (HELIX_CONFIG_DIR): settings.json and the user layer.
    std::string config_dir;
};

/// The layout for a bundle at @p bundle_dir and a writable app directory at
/// @p pref_dir, as SDL_GetBasePath() and SDL_GetPrefPath() report them. Pure.
IosStorageLayout ios_storage_layout(const std::string& bundle_dir, const std::string& pref_dir);

#ifdef HELIX_PLATFORM_IOS
/// Points HELIX_DATA_DIR at the bundle and HELIX_CONFIG_DIR at the writable config
/// directory, creating it. A variable already set (a launch with SIMCTL_CHILD_*
/// variables, say) is kept. Must run before the data root and Config are resolved.
void ios_configure_storage();
#endif

} // namespace helix
