// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

namespace helix::ios {

/// The App Store listing. The iOS app never runs the tarball updater; a store install updates
/// through the App Store, so every install intent opens this page. A TestFlight build updates in
/// the TestFlight app instead.
inline constexpr const char* kAppStoreListingUrl = "https://apps.apple.com/app/id6847574498";

} // namespace helix::ios
