// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_wizard.h"
#include "ui_wizard_touch_calibration.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/touch_calibration_panel_test_access.h"
#include "../test_helpers/wizard_touch_calibration_test_access.h"
#include "config.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "touch_calibration.h"
#include "touch_calibration_panel.h"
#include "touch_calibration_session.h"

#include <algorithm>
#include <cstdint>
#include <cstdlib>

#include "../catch_amalgamated.hpp"

using namespace helix;
using Catch::Approx;

namespace {

constexpr int kPanelW = 480;

constexpr int kPanelH = 800;

// The kernel declares Y as 0..640 while the digitizer emits 0..799, so lv_evdev
// scales Y up and clamps everything past raw 640 onto the bottom row.
const TouchRangeSettings kDeclared{true, false, 0, kPanelW - 1, 0, 640};

/// lv_evdev's _evdev_calibrate(): integer scale, unconditional clamp.
int evdev_calibrate(int v, int in_min, int in_max, int out_max) {
    if (in_min != in_max) {
        v = (v - in_min) * out_max / (in_max - in_min);
    }
    return std::max(0, std::min(v, out_max));
}

/// Models the device's two stages: the evdev range (swap, scale, clamp) and the
/// affine on top, each restorable the way the real backend's are.
struct PipelineSink : ICalibrationSink {
    TouchRangeSettings range = kDeclared;
    TouchRangeSource source = TouchRangeSource::Declared;
    TouchCalibration stored{};
    bool affine_enabled = true;

    TouchCalibration current_calibration() const override {
        return stored;
    }
    bool apply_calibration(const TouchCalibration& cal) override {
        if (!cal.valid) {
            return false;
        }
        stored = cal;
        affine_enabled = true;
        return true;
    }
    void disable_affine() override {
        affine_enabled = false;
    }
    void enable_affine() override {
        affine_enabled = true;
    }
    void clear_calibration() override {
        stored = TouchCalibration{};
    }
    LiveTouchRange current_touch_range() const override {
        return LiveTouchRange{range, source};
    }
    bool apply_touch_range(bool swap, int min_x, int min_y, int max_x, int max_y,
                           TouchRangeSource src) override {
        range = TouchRangeSettings{true, swap, min_x, max_x, min_y, max_y};
        source = src;
        return true;
    }

    /// Where a raw digitizer reading lands on screen right now.
    Point map(Point raw) const {
        const int sx = range.swap_axes ? raw.y : raw.x;
        const int sy = range.swap_axes ? raw.x : raw.y;
        Point p{evdev_calibrate(sx, range.min_x, range.max_x, kPanelW - 1),
                evdev_calibrate(sy, range.min_y, range.max_y, kPanelH - 1)};
        if (affine_enabled && stored.valid) {
            p = transform_point(stored, p, kPanelW - 1, kPanelH - 1);
        }
        return p;
    }
};

/// Open a wizard session on `sink`, capture the three targets the way the
/// device would report them, and run the wizard's real on-complete under a
/// stand-in screen root.
void capture_and_preview(WizardTouchCalibrationStep& step, PipelineSink& sink) {
    step.init_subjects();
    WizardTouchCalibrationTestAccess::set_calibration_sink(step, &sink);
    WizardTouchCalibrationTestAccess::session(step).begin_capture(sink);

    TouchCalibrationPanel* panel = WizardTouchCalibrationTestAccess::panel(step);
    panel->set_screen_size(kPanelW, kPanelH);
    panel->start();
    for (int i = 0; i < 3; i++) {
        const Point raw = panel->get_target_position(i);
        const Point touch = sink.map(raw);
        for (int s = 0; s < 3; s++) {
            panel->add_sample(touch, &raw);
        }
    }
    REQUIRE(panel->get_state() == TouchCalibrationPanel::State::COMPLETE);
    const TouchCalibration* cal = panel->get_calibration();
    REQUIRE(cal != nullptr);
    REQUIRE(cal->valid);
    REQUIRE(panel->get_range_fit().valid);

    lv_obj_t* root = lv_obj_create(lv_screen_active());
    WizardTouchCalibrationTestAccess::invoke_calibration_complete(step, cal, root);
    lv_obj_delete(root);
    REQUIRE(sink.range.max_y != kDeclared.max_y);
}

void reset_stored_calibration_keys() {
    Config* cfg = Config::get_instance();
    cfg->set<bool>("/input/calibration/valid", false);
    cfg->set<bool>("/input/touch_range/valid", false);
}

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

// Models the device's stored calibration + affine-enabled state the way the real
// backend does: disable_affine() leaves the stored calibration intact but off;
// apply_calibration()/enable_affine() reactivate it. (Mirrors the FakeSink in
// test_touch_calibration_controller.cpp.)
struct FakeSink : ICalibrationSink {
    TouchCalibration stored{};
    bool affine_enabled = true;

    static TouchCalibration make(float a, bool valid = true) {
        TouchCalibration c{};
        c.a = a;
        c.e = a;
        c.valid = valid;
        return c;
    }

    TouchCalibration current_calibration() const override {
        return stored;
    }
    bool apply_calibration(const TouchCalibration& cal) override {
        if (!cal.valid) {
            return false;
        }
        stored = cal;
        affine_enabled = true;
        return true;
    }
    void clear_calibration() override {
        stored = TouchCalibration{};
    }
    void disable_affine() override {
        affine_enabled = false;
    }
    void enable_affine() override {
        affine_enabled = true;
    }
};

} // namespace

// The wizard previews the mapping 'Next' persists (prestonbrown/helixscreen#1714)
//
// lv_evdev scales by the installed ABS range and clamps to the display before
// the affine runs. On a panel whose declared range under-covers an axis, a full
// affine installed behind that range can never reach the clamped edge, which is
// where 'Next' sits. The preview therefore has to install the solved range plus
// its residual, and the session has to put the declared range back on Back.

TEST_CASE_METHOD(LVGLUITestFixture,
                 "Wizard preview installs the solved range, Back restores the declared one",
                 "[wizard][touch][calibration][range-fit][1714]") {
    WizardTouchCalibrationStep step;
    PipelineSink sink;
    // The digitizer emits screen coordinates; the touch LVGL sees went through the
    // declared range with the affine off. The wizard auto-accepts on reaching VERIFY.
    capture_and_preview(step, sink);
    // The screen's surfaces follow the panel into COMPLETE.
    CHECK(lv_subject_get_int(lv_xml_get_subject(nullptr, "touch_cal_wizard_state")) ==
          static_cast<int>(TouchCalibrationPanel::State::COMPLETE));

    // Before 'Next': the preview already runs the solved range.
    INFO("preview range X(" << sink.range.min_x << ".." << sink.range.max_x << ") Y("
                            << sink.range.min_y << ".." << sink.range.max_y << ")");
    CHECK(std::abs(sink.range.min_x - 0) <= 5);
    CHECK(std::abs(sink.range.max_x - (kPanelW - 1)) <= 5);
    CHECK(std::abs(sink.range.min_y - 0) <= 5);
    CHECK(std::abs(sink.range.max_y - (kPanelH - 1)) <= 5);
    // A touch near the bottom edge, where 'Next' sits, reaches it.
    CHECK(sink.map({240, 790}).y > 750);

    // Back out without committing: the declared range is what the device runs,
    // and the diagnostics still say where it came from.
    WizardTouchCalibrationTestAccess::session(step).restore(sink);
    CHECK(sink.range.max_y == kDeclared.max_y);
    CHECK(sink.range.max_x == kDeclared.max_x);
    CHECK(sink.source == TouchRangeSource::Declared);
}

TEST_CASE_METHOD(LVGLUITestFixture, "Wizard cleanup after a preview restores the declared range",
                 "[wizard][touch][calibration][range-fit][1714]") {
    WizardTouchCalibrationStep step;
    PipelineSink sink;
    sink.stored.valid = false;
    capture_and_preview(step, sink);

    step.cleanup();

    CHECK(sink.range.max_y == kDeclared.max_y);
    CHECK(sink.source == TouchRangeSource::Declared);
    CHECK_FALSE(sink.stored.valid);
    CHECK(sink.affine_enabled);
}

TEST_CASE_METHOD(LVGLUITestFixture, "Wizard Next keeps and persists the previewed range",
                 "[wizard][touch][calibration][range-fit][commit][1714]") {
    WizardTouchCalibrationStep step;
    PipelineSink sink;
    capture_and_preview(step, sink);
    const TouchRangeSettings previewed = sink.range;

    REQUIRE(step.commit_calibration());
    step.cleanup();

    CHECK(sink.range.max_y == previewed.max_y);
    CHECK(sink.source == TouchRangeSource::Stored);
    CHECK(sink.map({240, 790}).y > 750);
    Config* cfg = Config::get_instance();
    CHECK(cfg->get<bool>("/input/touch_range/valid", false));
    CHECK(cfg->get<int>("/input/touch_range/max_y", 0) == previewed.max_y);

    reset_stored_calibration_keys();
}

// The wizard accepts a calibration on every commit path (#1029)
//
// The first-run wizard has no interactive verify step: its auto-accept hangs off the
// panel's verify-entry hook, and without it the page shows "Computing calibration..."
// for good. accept() sets COMPLETE before the screen-guarded completion callback, so
// no LVGL screen is needed.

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

// force_touch_calibration_step(true) beats every reason to skip the step
//
// run_wizard() sets it for HELIX_TOUCH_CALIBRATE=1 / --calibrate-touch, so a pending
// first-run wizard does not swallow that request behind a saved calibration.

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

// Wizard Retry reverts the accepted affine before re-capturing (#943)
//
// The wizard auto-accepts, so without the revert the re-capture reads touches through the
// transform being replaced, and each retry compounds it.

// The LVGLUITestFixture stands up LVGL + the wizard container subjects
// (wizard_subtitle / wizard_show_skip) that handle_retry_clicked() writes to.
TEST_CASE_METHOD(LVGLUITestFixture, "Wizard retry reverts the affine before re-capture (#943)",
                 "[wizard][touch][calibration][retry][943]") {
    WizardTouchCalibrationStep step;
    step.init_subjects(); // registers the step's own current_step_/calibration_valid_

    FakeSink sink;
    TouchCalibration original = FakeSink::make(0.5f);
    sink.stored = original;

    // Route the wizard's session at this sink and open a capture session, exactly
    // as create() does on the real device (snapshot backup + disable affine).
    WizardTouchCalibrationTestAccess::set_calibration_sink(step, &sink);
    WizardTouchCalibrationTestAccess::session(step).begin_capture(sink);
    REQUIRE(sink.affine_enabled == false);

    // A freshly computed (bad) calibration is accepted and becomes active — this
    // is the state the wizard is in when the user taps Retry after auto-accept.
    sink.apply_calibration(FakeSink::make(0.9f));
    REQUIRE(sink.affine_enabled == true);

    // Drive the real Retry handler.
    WizardTouchCalibrationTestAccess::invoke_retry(step);

    // Retry must revert to the pre-session calibration and disable the
    // affine so the re-capture reads raw coords (no feedback loop). Without the
    // revert this fails — the bad affine would still be active for the re-run.
    REQUIRE(sink.affine_enabled == false);
    REQUIRE(sink.stored.a == Approx(original.a));

    // Backup is retained across retry (the user may retry again).
    REQUIRE(WizardTouchCalibrationTestAccess::session(step).has_backup() == true);
}

TEST_CASE_METHOD(LVGLUITestFixture,
                 "A destroyed touch calibration step lets go of the widgets bound to its subjects",
                 "[touch_cal][wizard][lifetime]") {
    lv_obj_t* bound = lv_obj_create(test_screen());
    const uint32_t unbound = lv_obj_get_event_count(bound);
    {
        WizardTouchCalibrationStep step;
        step.init_subjects();
        for (const char* name :
             {"touch_cal_current_step", "touch_cal_valid", "touch_cal_wizard_state"}) {
            lv_subject_t* subject = lv_xml_get_subject(nullptr, name);
            REQUIRE(subject != nullptr);
            lv_obj_bind_flag_if_eq(bound, subject, LV_OBJ_FLAG_HIDDEN, 99);
        }
        REQUIRE(lv_obj_get_event_count(bound) == unbound + 3);
    }
    // Every binding's delete hook went with its subject: the widget's own
    // deletion reaches no freed subject.
    CHECK(lv_obj_get_event_count(bound) == unbound);
    lv_obj_delete(bound);
}
