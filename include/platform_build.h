// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Compile-time platform classes, for code that must not even compile a backend on
// some builds. The runtime question is helix::is_sandboxed_app_platform()
// (platform_info.h); these are its preprocessor counterparts.

/// The Android or iOS app: the OS owns the network, power and storage, there is no
/// shell, and the app cannot spawn processes.
#if defined(__ANDROID__) || defined(HELIX_PLATFORM_IOS)
#define HELIX_SANDBOXED_APP_BUILD 1
#endif

/// The macOS desktop build. __APPLE__ alone also covers iOS, where AppKit,
/// CoreWLAN and IOKit do not exist.
#if defined(__APPLE__) && !defined(HELIX_PLATFORM_IOS)
#define HELIX_MACOS_BUILD 1
#endif
