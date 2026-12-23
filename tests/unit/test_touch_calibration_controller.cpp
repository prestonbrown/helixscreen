// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "touch_calibration_controller.h"
#include "touch_calibration_session.h"

#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix;
using namespace helix::ui;
using Catch::Approx;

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

// Records the sequence of operations the session drives, and models the
// device's stored calibration + affine-enabled state the way the real backend
// does (disable_affine() leaves the stored calibration intact; enable_affine()
// re-activates it).
struct FakeSink : ICalibrationSink {
    TouchCalibration stored{};
    bool affine_enabled = true;
    std::vector<std::string> ops;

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
            ops.push_back("apply:rejected");
            return false;
        }
        stored = cal;
        affine_enabled = true;
        ops.push_back("apply");
        return true;
    }
    void disable_affine() override {
        affine_enabled = false;
        ops.push_back("disable");
    }
    void enable_affine() override {
        affine_enabled = true;
        ops.push_back("enable");
    }
    void clear_calibration() override {
        stored = TouchCalibration{};
        ops.push_back("clear");
    }

    /// What calibrated_read_cb would actually apply to an incoming touch: the
    /// stored matrix while the affine is enabled, nothing while it is disabled.
    TouchCalibration live() const {
        TouchCalibration l = stored;
        if (!affine_enabled) {
            l.valid = false;
        }
        return l;
    }
};

} // namespace

// The calibration logic both entry points share
//
// The wizard step and the Settings overlay drive the same controller, so what it
// decides - which target is live, where it sits, which sink every phase drives -
// is decided once for both. These cases pin those decisions on the controller
// itself, where neither view can shadow them.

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

TEST_CASE("TouchCalibrationSession: aborting an uncalibrated device does not leave the "
          "candidate matrix live",
          "[touch-calibration][session][943]") {
    // Never-calibrated device: nothing is stored on entry. VERIFY installs the
    // freshly captured matrix on the device so the user can test it, so an abort
    // DOES have something to undo even though there is no backup to re-apply.
    // Leaving it in place would reproduce the original #943 symptom through a
    // different door: a recalibration the user abandoned still changes touch for
    // the rest of the session.
    FakeSink sink;
    sink.stored = FakeSink::make(1.0f, /*valid=*/false);

    TouchCalibrationSession session;
    session.begin_capture(sink);

    const TouchCalibration candidate = FakeSink::make(1.67f);
    REQUIRE(sink.apply_calibration(candidate));
    REQUIRE(sink.stored.a == Approx(candidate.a));

    // Timeout budget spent / held to cancel / navigated away.
    session.restore(sink);

    INFO("stored a=" << sink.stored.a << " valid=" << sink.stored.valid
                     << " affine_enabled=" << sink.affine_enabled);
    REQUIRE(sink.affine_enabled == true); // #943 invariant: touch stays usable
    REQUIRE(sink.live().valid == false);  // ...and uncalibrated, as it started
    REQUIRE(sink.stored.valid == false);  // the candidate is gone, not hidden
}
