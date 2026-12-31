// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2025-2026 356C LLC

/**
 * @file test_touch_calibration_controller.cpp
 * @brief The calibration logic both entry points share
 *
 * The wizard step and the Settings overlay drive the same controller, so what it
 * decides - which target is live, where it sits, which sink every phase drives -
 * is decided once for both. These cases pin those decisions on the controller
 * itself, where neither view can shadow them.
 */

#include "ui_update_queue.h"

#include "../lvgl_test_fixture.h"
#include "touch_calibration_controller.h"

#include "../catch_amalgamated.hpp"

using namespace helix;
using namespace helix::ui;

namespace {

/// Minimal sink: enough to prove the controller drives one, and which one.
struct RecordingSink : ICalibrationSink {
    TouchCalibration stored{};
    int capture_active_calls = 0;
    bool capture_active = false;

    TouchCalibration current_calibration() const override {
        return stored;
    }
    bool apply_calibration(const TouchCalibration& cal) override {
        stored = cal;
        return true;
    }
    void disable_affine() override {}
    void enable_affine() override {}
    void clear_calibration() override {
        stored = TouchCalibration{};
    }
    void set_capture_active(bool active) override {
        capture_active = active;
        ++capture_active_calls;
    }
};

/// Counts what the controller asks a view to draw.
struct CountingView : ITouchCalibrationView {
    int progress = 0;
    lv_obj_t* exit = nullptr;

    lv_obj_t* exit_button() override {
        return exit;
    }
    void on_progress() override {
        ++progress;
    }
    void on_capture_feedback(Point) override {}
};

} // namespace

TEST_CASE("controller: the live target advances with the capture sequence",
          "[touch-calibration][controller]") {
    TouchCalibrationController controller;
    TouchCalibrationPanel* panel = controller.panel();
    REQUIRE(panel != nullptr);
    panel->set_screen_size(800, 480);

    // No live target: no stale position either.
    CHECK(controller.active_target_index() == -1);
    CHECK(controller.active_target_position().x == 0);
    CHECK(controller.active_target_position().y == 0);

    panel->start();
    const Point taps[3] = {{10, 10}, {20, 20}, {30, 400}};
    for (int step = 0; step < 3; ++step) {
        INFO("step " << step);
        REQUIRE(controller.active_target_index() == step);
        const Point expected = panel->get_target_position(step);
        CHECK(controller.active_target_position().x == expected.x);
        CHECK(controller.active_target_position().y == expected.y);
        panel->capture_point(taps[step]);
    }
    // The third capture solves and leaves the point sequence.
    CHECK(controller.active_target_index() == -1);
}

TEST_CASE_METHOD(LVGLTestFixture, "controller: every phase drives the injected sink",
                 "[touch-calibration][controller]") {
    TouchCalibrationController controller;
    RecordingSink sink;
    sink.stored = TouchCalibration{true, 1.66f, 0, 0, 0, 1.76f, 0};
    controller.set_sink_override(&sink);
    REQUIRE(controller.sink() == &sink);

    CountingView view;
    controller.attach(view);
    int exits = 0;
    view.exit = lv_obj_create(lv_screen_active());
    lv_obj_set_pos(view.exit, 12, 420);
    lv_obj_set_size(view.exit, 110, 48);
    lv_obj_add_event_cb(
        view.exit, [](lv_event_t* e) { ++*static_cast<int*>(lv_event_get_user_data(e)); },
        LV_EVENT_CLICKED, &exits);

    // begin() suppresses the global debug ripple through the sink rather than
    // reaching for DisplayManager, which is what lets a test run this at all.
    controller.begin();
    REQUIRE(sink.capture_active == true);
    controller.panel()->start();
    const auto tap = [&](Point raw) {
        lv_obj_update_layout(view.exit);
        controller.press_at(raw);
        controller.on_release();
        UpdateQueue::instance().drain();
        return controller.panel()->get_progress().current_sample;
    };
    // Raw (36, 256) is on the button only through the stored calibration.
    CHECK(tap({36, 256}) == 0);
    CHECK(exits == 1);
    // A press on the target is a sample although that calibration maps it onto the button.
    lv_obj_set_pos(view.exit, 150, 140);
    CHECK(tap(controller.active_target_position()) == 1);
    CHECK(exits == 1);

    // The try after such an exit has no lookup: a wrong calibration cannot end every one.
    controller.end();
    controller.begin();
    controller.panel()->start();
    lv_obj_set_pos(view.exit, 12, 420);
    CHECK(tap({36, 256}) == 1);
    CHECK(exits == 1);

    controller.end();
    REQUIRE(sink.capture_active == false);
    REQUIRE(sink.capture_active_calls == 4);
}

TEST_CASE("controller: an unsolved session commits nothing", "[touch-calibration][controller]") {
    TouchCalibrationController controller;
    RecordingSink sink;
    controller.set_sink_override(&sink);
    controller.panel()->set_screen_size(800, 480);

    // No calibration has been solved, so there is nothing to persist and the
    // device must be left alone rather than handed an invalid matrix.
    REQUIRE(controller.commit() == CommitOutcome::NoCalibration);
    REQUIRE(sink.stored.valid == false);

    // A controller with no attached view keeps working.
    controller.panel()->start();
    REQUIRE_NOTHROW(controller.on_release());
    REQUIRE(controller.active_target_index() == 0);
}
