// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_touch_calibration_panel.cpp
 * @brief Unit tests for TouchCalibrationPanel state machine
 *
 * Tests the 3-point touch calibration state machine:
 *
 * States:
 *   IDLE -> POINT_1 -> POINT_2 -> POINT_3 -> VERIFY -> COMPLETE
 *            |          |          |          |
 *            v          v          v          v
 *        (capture)  (capture)  (capture)  (accept/retry)
 */

#include "touch_calibration.h"
#include "touch_calibration_panel.h"

#include <cstdint>
#include <memory>
#include <string>

#include "../catch_amalgamated.hpp"

using namespace helix;

using State = TouchCalibrationPanel::State;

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
