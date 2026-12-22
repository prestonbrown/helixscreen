// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2025-2026 356C LLC

/**
 * @file test_wizard_touch_calibration_retry.cpp
 * @brief Wizard Retry reverts the accepted affine before re-capturing (#943)
 *
 * The wizard auto-accepts, so without the revert the re-capture reads touches through the
 * transform being replaced, and each retry compounds it.
 */

#include "ui_wizard_touch_calibration.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/wizard_touch_calibration_test_access.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "touch_calibration_session.h"

#include "../catch_amalgamated.hpp"

using Catch::Approx;
using namespace helix;

namespace {

// Models the device's stored calibration + affine-enabled state the way the real
// backend does: disable_affine() leaves the stored calibration intact but off;
// apply_calibration()/enable_affine() reactivate it. (Mirrors the FakeSink in
// test_touch_calibration_session.cpp.)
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
