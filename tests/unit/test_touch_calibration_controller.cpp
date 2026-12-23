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
    int capture_feedback = 0;
    Point last_landed{};

    void on_progress() override {
        ++progress;
    }
    void on_capture_feedback(Point landed) override {
        ++capture_feedback;
        last_landed = landed;
    }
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

TEST_CASE("controller: a finger lift tells the view to redraw", "[touch-calibration][controller]") {
    TouchCalibrationController controller;
    CountingView view;
    controller.attach(view);
    controller.on_release();
    CHECK(view.progress == 1);
}

TEST_CASE("controller: every phase drives the injected sink", "[touch-calibration][controller]") {
    TouchCalibrationController controller;
    RecordingSink sink;
    controller.set_sink_override(&sink);

    REQUIRE(controller.sink() == &sink);

    CountingView view;
    controller.attach(view);
    controller.panel()->set_screen_size(800, 480);

    // begin() suppresses the global debug ripple through the sink rather than
    // reaching for DisplayManager, which is what lets a test run this at all.
    controller.begin();
    REQUIRE(sink.capture_active == true);

    controller.end();
    REQUIRE(sink.capture_active == false);
    REQUIRE(sink.capture_active_calls == 2);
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
}
