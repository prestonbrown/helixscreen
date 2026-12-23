// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "ams_backend_mock.h"

/**
 * @file ams_backend_mock_timing_test_access.h
 * @brief Reach the mock's two simulated-time conversions directly.
 *
 * Both are private, and the realistic-mode tests only reach them by sleeping
 * against the delays they produce — which proves a delay is short, not which
 * direction the speed factor was applied in. These expose them as values.
 */
namespace helix {

class AmsBackendMockTimingTestAccess {
  public:
    /// Re-run the lane-observation publish, so a test can force a slot status
    /// and observe what the next simulated frame files for it.
    static void publish_lane_observations(AmsBackendMock& b) {
        b.publish_lane_observations();
    }
};

} // namespace helix
