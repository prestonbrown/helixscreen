// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_touch_calibration_debounce.cpp
 * @brief Capture-on-press / commit-on-release debounce suite (issue #943)
 *
 * Capacitive panels (Goodix/Q2) emit multiple press/release cycles per single
 * physical contact. Sampling on every LV_EVENT_PRESSED inflated one tap into
 * several samples, auto-completing a point and cascading the state machine —
 * "one tap jumps to the next screen" with a garbage matrix.
 *
 * The panel captures the press point on on_press(), commits it on on_release() (or
 * a stall-timeout fallback), gated by a release-IMMUNE time refractory. A second
 * commit within kRefractoryMs of the last committed sample is bounce and is
 * dropped. The behavior is ON by default; HELIX_TOUCH_CAL_DEBOUNCE=0 opts out to
 * the legacy sample-on-press path for A/B testing on real hardware.
 *
 * These tests drive the panel directly via on_press / on_release /
 * commit_pending_if_stale with an injected monotonic clock so the refractory and
 * stall windows advance synchronously without spinning a real LVGL timer.
 *
 * The unit tests can only APPROXIMATE real-hardware bounce: they model a contact
 * as discrete press/release pairs at chosen timestamps. On glass, the controller
 * may interleave edges differently, drop a release entirely (covered by the
 * stall-timeout case), or report jittered coordinates. Final validation is on
 * physical Goodix/Q2 panels.
 */

#include "../test_helpers/touch_calibration_panel_test_access.h"
#include "touch_calibration.h"
#include "touch_calibration_panel.h"

#include <cstdint>
#include <memory>

#include "../catch_amalgamated.hpp"

using namespace helix;

namespace {

/**
 * @brief Debounce fixture with a deterministic injected clock.
 *
 * The debounce gate is forced ON per-instance via the test-access seam (the
 * process-global RuntimeConfig cache is order-dependent across a test binary).
 * `set_now_fn` injects `fake_now_ms_` so refractory/stall windows are advanced
 * by assignment rather than wall-clock.
 */
class DebounceFixture {
  public:
    DebounceFixture() {
        panel_ = std::make_unique<TouchCalibrationPanel>();
        panel_->set_screen_size(800, 480);
        TouchCalibrationPanelTestAccess::set_now_fn(*panel_, [this]() { return fake_now_ms_; });
        TouchCalibrationPanelTestAccess::set_debounce_enabled(*panel_, true);
    }

  protected:
    std::unique_ptr<TouchCalibrationPanel> panel_;
    uint32_t fake_now_ms_ = 0;

    int sample_count() const {
        return panel_->get_progress().current_sample;
    }

    /// Advance the injected clock.
    void advance_to(uint32_t ms) {
        fake_now_ms_ = ms;
    }
};

} // namespace

// Case 4: Flaky-release stall-timeout — a press that never gets a clean release
// still commits via the stall fallback, so a panel that drops releases is not
// uncalibratable.
TEST_CASE_METHOD(DebounceFixture, "Debounce: stall-timeout commits a press with no release",
                 "[touch][calibration][debounce]") {
    panel_->start();

    advance_to(0);
    panel_->on_press(Point{100, 120}); // captured, NO release ever arrives
    REQUIRE(sample_count() == 0);
    REQUIRE(TouchCalibrationPanelTestAccess::press_pending(*panel_) == true);

    // Inside the stall window the press stays pending.
    TouchCalibrationPanelTestAccess::commit_pending_if_stale(
        *panel_, TouchCalibrationPanelTestAccess::stall_commit_ms() - 1);
    REQUIRE(sample_count() == 0);

    // The stall fallback (driven here as the timer would) commits once the press
    // has been outstanding past kStallCommitMs.
    TouchCalibrationPanelTestAccess::commit_pending_if_stale(*panel_, 650);

    REQUIRE(sample_count() == 1);
    REQUIRE(TouchCalibrationPanelTestAccess::press_pending(*panel_) == false);
}
