// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../lvgl_test_fixture.h"
#include "../test_helpers/touch_calibration_panel_test_access.h"
#include "config.h"
#include "touch_calibration.h"
#include "touch_calibration_controller.h"
#include "touch_calibration_panel.h"
#include "touch_calibration_session.h"
#include "touch_calibration_wrapper.h"

#include <cstdint>
#include <memory>
#include <string>

#include "../catch_amalgamated.hpp"

using namespace helix;
using helix::ui::TouchCalibrationController;
using State = TouchCalibrationPanel::State;
using helix::TouchCalibrationPanel;
using helix::TouchCalibrationPanelTestAccess;

namespace {

/// A panel on an 800x480 screen, recording what its callbacks report.
class TouchCalibrationPanelTestFixture {
  public:
    TouchCalibrationPanelTestFixture() {
        panel_ = std::make_unique<TouchCalibrationPanel>();
        panel_->set_screen_size(800, 480);
        panel_->set_completion_callback([this](const TouchCalibration* cal) {
            callback_called_ = true;
            callback_received_valid_ = cal != nullptr && cal->valid;
        });
        panel_->set_failure_callback([this](const char* reason) {
            failure_called_ = true;
            failure_reason_ = reason ? reason : "";
        });
    }

  protected:
    std::unique_ptr<TouchCalibrationPanel> panel_;
    bool callback_called_ = false;
    bool callback_received_valid_ = false;
    bool failure_called_ = false;
    std::string failure_reason_;
    uint32_t now_ms_ = 0; ///< injected monotonic clock for the debounce gate

    /// Three points forming a triangle, so the solve succeeds.
    void complete_all_points() {
        panel_->capture_point(Point{100, 120});
        panel_->capture_point(Point{380, 390});
        panel_->capture_point(Point{660, 60});
    }

    void drive_to(State state) {
        const Point points[] = {{100, 120}, {380, 390}};
        if (state != State::IDLE) {
            panel_->start();
        }
        if (state == State::POINT_2 || state == State::POINT_3) {
            panel_->capture_point(points[0]);
        }
        if (state == State::POINT_3) {
            panel_->capture_point(points[1]);
        }
        if (state == State::VERIFY || state == State::COMPLETE) {
            complete_all_points();
        }
        if (state == State::COMPLETE) {
            panel_->accept();
        }
        REQUIRE(panel_->get_state() == state);
    }
};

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

/**
 * @brief Fixture providing a panel with a deterministic injected clock and a
 *        controllable debounce gate (so we exercise the stale-gate path).
 */
class TouchCalibrationResetFixture {
  public:
    TouchCalibrationResetFixture() {
        panel_ = std::make_unique<TouchCalibrationPanel>();
        panel_->set_screen_size(800, 480);
        TouchCalibrationPanelTestAccess::set_now_fn(*panel_, [this]() { return fake_now_ms_; });
        TouchCalibrationPanelTestAccess::set_debounce_enabled(*panel_, true);
    }

  protected:
    std::unique_ptr<TouchCalibrationPanel> panel_;
    uint32_t fake_now_ms_ = 0;

    int current_sample_count() const {
        return panel_->get_progress().current_sample;
    }
    bool press_pending() const {
        return TouchCalibrationPanelTestAccess::press_pending(*panel_);
    }

    /// Advance the clock past the refractory window so the next commit lands.
    void clear_refractory() {
        fake_now_ms_ += TouchCalibrationPanelTestAccess::refractory_ms() + 1;
    }
};

/// Timers currently registered with LVGL, whoever owns them.
int live_timer_count() {
    int n = 0;
    for (lv_timer_t* t = lv_timer_get_next(nullptr); t != nullptr; t = lv_timer_get_next(t)) {
        ++n;
    }
    return n;
}

struct RangeFakeSink : ICalibrationSink {
    TouchCalibration stored{};
    bool range_known = true; ///< the device reports the range it runs now
    TouchRangeSource live_source = TouchRangeSource::Declared;
    int live_capture_rotation = -1;
    bool range_accepted = true;
    bool range_called = false;
    bool cleared = false;
    int applied_count = 0;
    bool last_swap = false;
    int last_min_x = 0, last_max_x = 0, last_min_y = 0, last_max_y = 0;

    TouchCalibration current_calibration() const override {
        return stored;
    }
    bool apply_calibration(const TouchCalibration& cal) override {
        if (!cal.valid) {
            return false;
        }
        stored = cal;
        applied_count++;
        return true;
    }
    void disable_affine() override {}
    void enable_affine() override {}
    void clear_calibration() override {
        stored = TouchCalibration{};
        cleared = true;
    }
    LiveTouchRange current_touch_range() const override {
        LiveTouchRange live;
        live.range.valid = range_known;
        live.range.max_x = 479;
        live.range.max_y = 799;
        live.range.capture_rotation = live_capture_rotation;
        live.source = live_source;
        live.uncalibrated = {true, false, 0, 4095, 0, 4095};
        return live;
    }
    bool apply_touch_range(bool swap, int min_x, int min_y, int max_x, int max_y,
                           TouchRangeSource) override {
        range_called = true;
        last_swap = swap;
        last_min_x = min_x;
        last_min_y = min_y;
        last_max_x = max_x;
        last_max_y = max_y;
        return range_accepted;
    }
};

TouchCalibration some_affine() {
    TouchCalibration c{};
    c.valid = true;
    c.a = 1.7f;
    c.b = 0.0f;
    c.c = -3.0f;
    c.d = 0.0f;
    c.e = 1.6f;
    c.f = -2.0f;
    return c;
}

/// Leave the shared Config singleton the way a fresh one looks for these keys.
void reset_stored_calibration_keys() {
    Config* cfg = Config::get_instance();
    cfg->set<bool>("/input/calibration/valid", false);
    cfg->set<bool>("/input/touch_range/valid", false);
    cfg->get_json("/input/touch_range").erase("rotation");
    cfg->get_json("/input/calibration").erase("scale");
}

} // namespace

TEST_CASE_METHOD(TouchCalibrationPanelTestFixture,
                 "TouchCalibrationPanel: cancel() ends IDLE with no calibration from any state",
                 "[touch-calibration][state][cancel][callback]") {
    for (State state :
         {State::IDLE, State::POINT_1, State::POINT_2, State::POINT_3, State::VERIFY}) {
        CAPTURE(static_cast<int>(state));
        panel_->cancel();
        drive_to(state);
        callback_called_ = false;
        panel_->cancel();
        CHECK(panel_->get_state() == State::IDLE);
        CHECK_FALSE(callback_received_valid_);
        CHECK(callback_called_);
    }
}

TEST_CASE_METHOD(TouchCalibrationPanelTestFixture,
                 "TouchCalibrationPanel: collinear points fail and a second try completes",
                 "[touch-calibration][degenerate][failure][recovery]") {
    panel_->start();
    panel_->capture_point(Point{100, 100});
    panel_->capture_point(Point{200, 200});
    panel_->capture_point(Point{300, 300});

    REQUIRE(panel_->get_state() == State::POINT_1);
    REQUIRE(failure_called_);
    REQUIRE(failure_reason_.find("close together") != std::string::npos);
    REQUIRE_FALSE(callback_called_);

    failure_called_ = false;
    complete_all_points();
    REQUIRE(panel_->get_state() == State::VERIFY);
    REQUIRE_FALSE(failure_called_);
    panel_->accept();
    REQUIRE(callback_received_valid_);
}

TEST_CASE_METHOD(TouchCalibrationPanelTestFixture,
                 "TouchCalibrationPanel: swapped axes produce clean calibration via capture_point",
                 "[touch-calibration][axis-swap][panel]") {
    panel_->start();
    // Targets (120,96), (400,374), (680,96) reported with X and Y swapped.
    panel_->capture_point(Point{96, 120});
    panel_->capture_point(Point{374, 400});
    panel_->capture_point(Point{96, 680});

    REQUIRE(panel_->get_state() == State::VERIFY);
    REQUIRE_FALSE(failure_called_);
    const TouchCalibration* cal = panel_->get_calibration();
    REQUIRE(cal != nullptr);
    REQUIRE(cal->valid);
    REQUIRE(cal->axes_swapped);
    // The cross terms carry the transposition, so the matrix consumes what the
    // read callback delivers.
    REQUIRE((std::abs(cal->b) + std::abs(cal->d)) > 0.0f);
}

// Capture-on-press / commit-on-release debounce suite (issue #943)
//
// Capacitive panels (Goodix/Q2) emit multiple press/release cycles per single
// physical contact. Sampling on every LV_EVENT_PRESSED inflated one tap into
// several samples, auto-completing a point and cascading the state machine —
// "one tap jumps to the next screen" with a garbage matrix.
//
// The panel captures the press point on on_press(), commits it on on_release() (or
// a stall-timeout fallback), gated by a release-IMMUNE time refractory. A second
// commit within kRefractoryMs of the last committed sample is bounce and is
// dropped. The behavior is ON by default; HELIX_TOUCH_CAL_DEBOUNCE=0 opts out to
// the legacy sample-on-press path for A/B testing on real hardware.
//
// These tests drive the panel directly via on_press / on_release /
// commit_pending_if_stale with an injected monotonic clock so the refractory and
// stall windows advance synchronously without spinning a real LVGL timer.
//
// The unit tests can only APPROXIMATE real-hardware bounce: they model a contact
// as discrete press/release pairs at chosen timestamps. On glass, the controller
// may interleave edges differently, drop a release entirely (covered by the
// stall-timeout case), or report jittered coordinates. Final validation is on
// physical Goodix/Q2 panels.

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

// Per-session reset of TouchCalibrationPanel (#943)
//
// The Settings-launched overlay reuses one TouchCalibrationPanel, so show() calls reset() to
// return all per-session state (debounce gate, sample buffer, state machine) to what a fresh
// panel has.

// reset() from a half-captured point with the debounce gate armed
TEST_CASE_METHOD(TouchCalibrationResetFixture,
                 "TouchCalibrationPanel::reset clears mid-point session state",
                 "[touch][calibration][reset]") {
    // Unlike cancel(), reset() reports nothing: show() has no completion to give.
    bool callback_fired = false;
    panel_->set_completion_callback([&](const TouchCalibration*) { callback_fired = true; });

    // Drive the panel into a genuine mid-session state: POINT_1 with one sample
    // committed and a press captured-but-not-yet-committed.
    panel_->start();
    REQUIRE(panel_->get_state() == TouchCalibrationPanel::State::POINT_1);

    // One press/release commits sample 1 for POINT_1.
    panel_->on_press(Point{100, 120});
    panel_->on_release();
    REQUIRE(current_sample_count() == 1);

    // A second press is captured but left uncommitted (no release yet) — exactly
    // the stale pending-press state that would carry into the next Settings show.
    clear_refractory();
    panel_->on_press(Point{100, 120});
    REQUIRE(press_pending());
    REQUIRE(current_sample_count() == 1);

    // Sanity: we are genuinely mid-session.
    REQUIRE(panel_->get_state() == TouchCalibrationPanel::State::POINT_1);

    panel_->reset();

    // Back to a clean start: IDLE, no buffered samples, no pending press.
    REQUIRE(panel_->get_state() == TouchCalibrationPanel::State::IDLE);
    REQUIRE(current_sample_count() == 0);
    REQUIRE_FALSE(press_pending());
    CHECK_FALSE(callback_fired);
}

// reset() from VERIFY (a completed-but-not-accepted session)
TEST_CASE_METHOD(TouchCalibrationResetFixture,
                 "TouchCalibrationPanel::reset returns to clean start from VERIFY",
                 "[touch][calibration][reset]") {
    // Drive a full 3-point calibration to VERIFY via clean press/release taps,
    // spacing them past the refractory window so each commits.
    panel_->start();
    const Point taps[3] = {{100, 120}, {380, 390}, {660, 60}};
    for (const auto& tap : taps) {
        for (int s = 0; s < panel_->get_progress().total_samples; ++s) {
            clear_refractory();
            panel_->on_press(tap);
            panel_->on_release();
        }
    }
    REQUIRE(panel_->get_state() == TouchCalibrationPanel::State::VERIFY);
    REQUIRE(panel_->get_calibration() != nullptr);

    panel_->reset();

    // Fresh start: IDLE, no calibration exposed, no buffered samples, no pending.
    REQUIRE(panel_->get_state() == TouchCalibrationPanel::State::IDLE);
    REQUIRE(panel_->get_calibration() == nullptr);
    REQUIRE(current_sample_count() == 0);
    REQUIRE_FALSE(press_pending());

    // And the panel is fully usable again after reset (the whole point of #943):
    // a brand-new run reaches POINT_1 and accepts a fresh sample.
    panel_->on_press(Point{100, 120}); // IDLE -> POINT_1 auto-start (no sample yet)
    panel_->on_release();
    REQUIRE(panel_->get_state() == TouchCalibrationPanel::State::POINT_1);
    REQUIRE(current_sample_count() == 0);
    clear_refractory();
    panel_->on_press(Point{100, 120});
    panel_->on_release();
    REQUIRE(current_sample_count() == 1);
}

// TouchCalibrationPanel's timer starters cancel before they create. An overwritten handle
// leaves the old lv_timer_t armed with user_data == the panel; it outlives the panel and
// writes through a freed `this` in a later test. Only counting LVGL's timers shows it.

TEST_CASE_METHOD(LVGLTestFixture, "touch cal: destroying the panel leaves no timer behind",
                 "[touch-calibration][timer][crash_hardening]") {
    const int baseline = live_timer_count();
    {
        TouchCalibrationPanel panel;
        TouchCalibrationPanelTestAccess::start_fast_revert_timer(panel);
        TouchCalibrationPanelTestAccess::start_countdown_timer(panel);
        // Restart both, which is what produced the orphans.
        TouchCalibrationPanelTestAccess::start_fast_revert_timer(panel);
        TouchCalibrationPanelTestAccess::start_countdown_timer(panel);
        REQUIRE(live_timer_count() == baseline + 2);
    }
    // Every timer the panel created must die with it. Anything left over holds
    // user_data pointing at the destroyed panel and detonates on the next pump.
    REQUIRE(live_timer_count() == baseline);
}

// Solving the evdev stage from a three-point calibration
// (prestonbrown/helixscreen#1259, #1276).
//
// The touch pipeline has two stages before LVGL sees a coordinate:
//
//   kernel raw -> lv_evdev [swap, scale by the DECLARED ABS range, CLAMP to the
// display] -> helix::calibrated_read_cb [affine a..f, clamp]
//
// The clamp in the first stage is what makes a wrong declared range unfixable
// from the second: coordinates arrive compressed AND flattened at the edges, and
// an affine cannot un-flatten them. compute_range_fit() therefore solves the
// first stage directly, and hands back whatever rotation or shear an axis-aligned
// range cannot express as a residual affine for the second stage to carry.
//
// Every test here models the real evdev arithmetic (integer, clamped) rather than
// asserting only on the recovered numbers, because reproducing the targets
// through the actual pipeline shape is the property that matters.

// Rotation and shear: what the axis-aligned range cannot carry

// Panel plumbing: the raw reading has to survive the capture path
//
// Modelled on the #1276 shape: the driver declares 0..4095 on both axes, the
// glass only emits 900..3200 / 700..3800, so what the panel captures (affine
// disabled, but the evdev stage still running) is the compressed coordinate,
// while the digitizer reading behind it is the honest one.

// Committing: exactly one of the two shapes, never both

TEST_CASE("commit_calibration_result: a solved range is stamped with the solve's rotation",
          "[touch][touch-calibration][range-fit][commit][rotated-stored-range]") {
    RangeFakeSink sink;
    TouchCalibration cal = some_affine();
    cal.capture_rotation = 0;
    TouchRangeFit fit{};
    fit.valid = true;
    fit.max_x = 479;
    fit.max_y = 799;

    CHECK(commit_calibration_result(&sink, cal, fit));
    CHECK(Config::get_instance()->get<int>("/input/touch_range/rotation", -1) == 0);

    reset_stored_calibration_keys();
}

TEST_CASE("commit_calibration_result: no fit keeps a live stored range and its stamp",
          "[touch][touch-calibration][range-fit][commit][rotated-stored-range]") {
    // An affine-only recalibration on a rotated display is solved on top of the
    // stored range that is live there; dropping it would leave the next boot
    // running that affine over the declared range instead.
    Config* cfg = Config::get_instance();
    RangeFakeSink sink;
    sink.live_source = TouchRangeSource::Stored;
    sink.live_capture_rotation = 0;
    TouchCalibration cal = some_affine();
    cal.capture_rotation = 90;
    TouchRangeFit fit{}; // valid == false

    CHECK(commit_calibration_result(&sink, cal, fit));
    CHECK_FALSE(sink.range_called);

    CHECK(cfg->get<bool>("/input/touch_range/valid", false));
    CHECK(cfg->get<int>("/input/touch_range/max_x", 0) == 479);
    CHECK(cfg->get<int>("/input/touch_range/max_y", 0) == 799);
    CHECK(cfg->get<int>("/input/touch_range/rotation", -1) == 0);
    CHECK(cfg->get<int>("/input/calibration/rotation", -1) == 90);
    const TouchRangeSettings reloaded = load_touch_range();
    CHECK(resolve_touch_range_source(false, reloaded, 90) == TouchRangeSource::Stored);

    SECTION("an unsolvable capture leaves the stored range, which boot also refuses") {
        TouchCalibrationController c;
        c.set_sink_override(&sink);
        c.begin();
        c.panel()->start();
        c.panel()->capture_point({});
        c.panel()->capture_point({});
        c.panel()->capture_point({});
        CHECK(sink.last_max_x == 4095);
        const TouchRangeSettings bad{true, false, 707, 19420, -947, -26692};
        CHECK_FALSE(stored_touch_range_usable(bad, {true, false, 0, 4095, 0, 4095}));
    }

    SECTION("a declared live range is still cleared") {
        sink.live_source = TouchRangeSource::Declared;
        CHECK(commit_calibration_result(&sink, cal, fit));
        CHECK_FALSE(cfg->get<bool>("/input/touch_range/valid", true));
    }

    reset_stored_calibration_keys();
    cfg->get_json("/input/calibration").erase("rotation");
}
