// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

namespace helix::ios {

/// The HelixScreen listing in the App Store. The iOS app never runs the tarball updater:
/// an update arrives through the App Store (or TestFlight, which opens the same listing),
/// so every install intent opens this page.
inline constexpr const char* kAppStoreListingUrl = "https://apps.apple.com/app/helixscreen";

} // namespace helix::ios
