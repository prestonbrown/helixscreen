// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_wizard_touch_calibration_force.cpp
 * @brief force_touch_calibration_step(true) beats every reason to skip the step
 *
 * run_wizard() sets it for HELIX_TOUCH_CALIBRATE=1 / --calibrate-touch, so a pending
 * first-run wizard does not swallow that request behind a saved calibration.
 */

#include "ui_wizard_touch_calibration.h"

#include "../catch_amalgamated.hpp"

class WizardTouchCalForceFixture {
  public:
    WizardTouchCalForceFixture() {
        // Reset to a known state — the force flag is process-static and
        // tests may run in any order.
        force_touch_calibration_step(false);
    }

    ~WizardTouchCalForceFixture() {
        // Always leave the flag off so we don't leak state into peers.
        force_touch_calibration_step(false);
    }
};

TEST_CASE_METHOD(WizardTouchCalForceFixture,
                 "WizardTouchCalibrationStep - force flag overrides auto-skip",
                 "[wizard][touch-calibration][skip]") {
    WizardTouchCalibrationStep step;
    // A test build has no framebuffer display, so the step is skipped unless forced.
    REQUIRE(step.should_skip());
    force_touch_calibration_step(true);
    REQUIRE_FALSE(step.should_skip());
    force_touch_calibration_step(false);
    REQUIRE(step.should_skip());
}
