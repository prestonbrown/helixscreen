// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cmath>

namespace helix::lane_pa {

/// The largest linear pressure advance K a lane record may hold, in seconds.
inline constexpr float kMaxK = 2.0f;

/// Whether @p k is a K a lane may carry: finite, 0 (pressure advance off) up to kMaxK.
[[nodiscard]] inline bool valid_k(float k) {
    return std::isfinite(k) && k >= 0.0f && k <= kMaxK;
}

} // namespace helix::lane_pa
