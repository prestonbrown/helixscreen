// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

namespace helix::ios {

/// A placeholder until the App Store Connect record exists (#2122): a working listing URL has
/// the form https://apps.apple.com/app/id<NNN>, with the numeric app id App Store Connect
/// assigns. The iOS app never runs the tarball updater; a store install updates through the
/// App Store, so every install intent opens this page. A TestFlight build updates in the
/// TestFlight app instead.
inline constexpr const char* kAppStoreListingUrl = "https://apps.apple.com/app/helixscreen";

} // namespace helix::ios
