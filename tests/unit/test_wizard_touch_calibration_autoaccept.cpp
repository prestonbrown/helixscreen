// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_wizard_touch_calibration_autoaccept.cpp
 * @brief The wizard accepts a calibration on every commit path (#1029)
 *
 * The first-run wizard has no interactive verify step: its auto-accept hangs off the
 * panel's verify-entry hook, and without it the page shows "Computing calibration..."
 * for good. accept() sets COMPLETE before the screen-guarded completion callback, so
 * no LVGL screen is needed.
 */

#include "ui_wizard.h"
#include "ui_wizard_touch_calibration.h"

#include "../test_helpers/touch_calibration_panel_test_access.h"
#include "../test_helpers/wizard_touch_calibration_test_access.h"
#include "touch_calibration_panel.h"

#include <cstdint>

#include "../catch_amalgamated.hpp"

using namespace helix;

namespace {

// Non-degenerate triangle that passes compute_calibration + validation at 800x480.
constexpr Point kPoint1{100, 120};
constexpr Point kPoint2{380, 390};
constexpr Point kPoint3{660, 60};

/**
 * @brief Drives the wizard's private panel with a deterministic injected clock.
 *
 * Debounce is forced ON per-instance (the RuntimeConfig cache is process-global
 * and order-dependent across the binary). The clock is advanced past the 150ms
 * release-immune refractory before every tap so each sample commits instead of
 * being dropped as bounce.
 */
class WizardAutoAcceptFixture {
  public:
    WizardAutoAcceptFixture() {
        // The step writes its instructions to the wizard's subtitle subject; idempotent.
        ui_wizard_init_subjects();
        panel_ = WizardTouchCalibrationTestAccess::panel(step_);
        REQUIRE(panel_ != nullptr);
        panel_->set_screen_size(800, 480);
        TouchCalibrationPanelTestAccess::set_now_fn(*panel_, [this]() { return now_ms_; });
        TouchCalibrationPanelTestAccess::set_debounce_enabled(*panel_, true);
        panel_->start(); // IDLE -> POINT_1
    }

  protected:
    WizardTouchCalibrationStep step_;
    TouchCalibrationPanel* panel_ = nullptr;
    uint32_t now_ms_ = 0;

    // One clean contact past the refractory window: press then release.
    void tap(Point p) {
        now_ms_ += 200; // clear the 150ms refractory so the sample commits
        panel_->on_press(p);
        panel_->on_release();
    }

    // kSamplesRequired clean taps to fully capture one calibration point.
    void capture_point_via_release(Point p) {
        for (int i = 0; i < panel_->get_progress().total_samples; ++i) {
            tap(p);
        }
    }

    // Press with no release; commit via the stall-timeout fallback (models a
    // capacitive panel that drops the RELEASED edge entirely).
    void tap_via_stall(Point p) {
        now_ms_ += 200; // clear the refractory
        panel_->on_press(p);
        now_ms_ += TouchCalibrationPanelTestAccess::stall_commit_ms();
        TouchCalibrationPanelTestAccess::commit_pending_if_stale(*panel_, now_ms_);
    }

    TouchCalibrationPanel::State state() const {
        return panel_->get_state();
    }
};

} // namespace

// The last sample arrives on a release, or on the 600ms stall timer of a panel that never
// delivers one. The panel leaves VERIFY for COMPLETE only when the wizard accepts.
TEST_CASE_METHOD(WizardAutoAcceptFixture,
                 "Wizard auto-accept: the third point completes the calibration (#1029)",
                 "[wizard][touch-calibration][autoaccept]") {
    const bool stall = GENERATE(false, true);
    CAPTURE(stall);
    capture_point_via_release(kPoint1);
    capture_point_via_release(kPoint2);
    tap(kPoint3);
    tap(kPoint3);
    REQUIRE(state() == TouchCalibrationPanel::State::POINT_3);

    if (stall) {
        tap_via_stall(kPoint3);
    } else {
        tap(kPoint3);
    }

    REQUIRE(state() == TouchCalibrationPanel::State::COMPLETE);
}
