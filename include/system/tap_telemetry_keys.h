// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

namespace helix::tap_audit {

/// Distance ranges a touch miss is reported under, in dp; "none" when no
/// control is reachable.
inline constexpr const char* kMissBuckets[] = {"0-8", "8-24", "24-48", "48+", "none"};

} // namespace helix::tap_audit
