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

#include "../test_helpers/touch_calibration_panel_test_access.h"
#include "touch_calibration.h"
#include "touch_calibration_panel.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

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
                 "TouchCalibrationPanel: start() from non-IDLE resets to POINT_1",
                 "[touch-calibration][state][start]") {
    drive_to(State::POINT_2);
    panel_->start();
    REQUIRE(panel_->get_state() == State::POINT_1);
}

TEST_CASE_METHOD(TouchCalibrationPanelTestFixture,
                 "TouchCalibrationPanel: a call made in the wrong state is ignored",
                 "[touch-calibration][state][invalid][accept][retry]") {
    enum class Call { ACCEPT, RETRY, CAPTURE };
    struct Row {
        const char* name;
        State state;
        Call call;
    };
    const Row rows[] = {
        {"accept at point 1", State::POINT_1, Call::ACCEPT},
        {"retry at point 2", State::POINT_2, Call::RETRY},
        {"capture while idle", State::IDLE, Call::CAPTURE},
        {"capture while verifying", State::VERIFY, Call::CAPTURE},
        {"capture once complete", State::COMPLETE, Call::CAPTURE},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        panel_->cancel();
        drive_to(row.state);
        callback_called_ = false;
        switch (row.call) {
        case Call::ACCEPT:
            panel_->accept();
            break;
        case Call::RETRY:
            panel_->retry();
            break;
        case Call::CAPTURE:
            panel_->capture_point(Point{500, 500});
            break;
        }
        CHECK(panel_->get_state() == row.state);
        CHECK_FALSE(callback_called_);
    }
}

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
                 "TouchCalibrationPanel: retry() clears previous calibration data",
                 "[touch-calibration][state][retry]") {
    panel_->start();
    complete_all_points();
    const TouchCalibration* cal = panel_->get_calibration();
    REQUIRE(cal != nullptr);
    REQUIRE(cal->valid);

    panel_->retry();
    REQUIRE(panel_->get_calibration() == nullptr);
}

TEST_CASE_METHOD(TouchCalibrationPanelTestFixture,
                 "TouchCalibrationPanel: targets are inset from the current screen size",
                 "[touch-calibration][targets][config][state][resize]") {
    auto check_targets = [this](Point p0, Point p1, Point p2) {
        const Point expected[] = {p0, p1, p2};
        for (int step = 0; step < 3; step++) {
            CAPTURE(step);
            const Point t = panel_->get_target_position(step);
            CHECK(t.x == expected[step].x);
            CHECK(t.y == expected[step].y);
        }
    };

    // 15% / 50% / 85% across, 20% / 78% / 20% down.
    check_targets({120, 96}, {400, 374}, {680, 96});

    // A size change in VERIFY is picked up by the retry.
    panel_->start();
    complete_all_points();
    panel_->set_screen_size(1024, 600);
    panel_->retry();
    REQUIRE(panel_->get_state() == State::POINT_1);
    check_targets({153, 120}, {512, 467}, {870, 120});
}

TEST_CASE_METHOD(TouchCalibrationPanelTestFixture,
                 "TouchCalibrationPanel: complete workflow IDLE -> COMPLETE",
                 "[touch-calibration][workflow]") {
    REQUIRE(panel_->get_state() == State::IDLE);
    panel_->start();
    REQUIRE(panel_->get_state() == State::POINT_1);
    panel_->capture_point(Point{100, 120});
    REQUIRE(panel_->get_state() == State::POINT_2);
    panel_->capture_point(Point{380, 390});
    REQUIRE(panel_->get_state() == State::POINT_3);
    panel_->capture_point(Point{660, 60});
    REQUIRE(panel_->get_state() == State::VERIFY);
    panel_->accept();
    REQUIRE(panel_->get_state() == State::COMPLETE);
    REQUIRE(callback_called_);
    REQUIRE(callback_received_valid_);
}

TEST_CASE_METHOD(TouchCalibrationPanelTestFixture,
                 "TouchCalibrationPanel: retry workflow loops back correctly",
                 "[touch-calibration][workflow]") {
    panel_->start();
    complete_all_points();
    REQUIRE(panel_->get_state() == State::VERIFY);
    panel_->retry();
    REQUIRE(panel_->get_state() == State::POINT_1);
    complete_all_points();
    REQUIRE(panel_->get_state() == State::VERIFY);
    panel_->accept();
    REQUIRE(panel_->get_state() == State::COMPLETE);
    REQUIRE(callback_received_valid_);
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

// The overlay restores the original calibration the instant the panel enters
// VERIFY, so Accept/Retry dispatch at their true screen locations. The callback
// must follow the state transition on every commit path (#943, #986).
TEST_CASE_METHOD(TouchCalibrationPanelTestFixture,
                 "TouchCalibrationPanel: verify-entry callback fires once on every commit path",
                 "[touch-calibration][debounce]") {
    enum class Path { RELEASE, STALL, NO_DEBOUNCE };
    struct Row {
        const char* name;
        Path path;
    };
    const Row rows[] = {{"release commits", Path::RELEASE},
                        {"last sample commits on stall", Path::STALL},
                        {"debounce off", Path::NO_DEBOUNCE}};
    TouchCalibrationPanelTestAccess::set_now_fn(*panel_, [this]() { return now_ms_; });
    for (const Row& row : rows) {
        INFO(row.name);
        TouchCalibrationPanelTestAccess::set_debounce_enabled(*panel_,
                                                              row.path != Path::NO_DEBOUNCE);
        int verify_entries = 0;
        panel_->set_verify_entry_callback([&verify_entries]() { ++verify_entries; });
        panel_->cancel();
        panel_->start();

        const Point taps[3] = {{100, 120}, {380, 390}, {660, 60}};
        for (int point = 0; point < 3; ++point) {
            for (int s = 0; s < 3; ++s) {
                REQUIRE(verify_entries == 0);
                now_ms_ += TouchCalibrationPanelTestAccess::refractory_ms() + 1;
                panel_->on_press(taps[point]);
                if (row.path == Path::STALL && point == 2 && s == 2) {
                    TouchCalibrationPanelTestAccess::commit_pending_if_stale(
                        *panel_, now_ms_ + TouchCalibrationPanelTestAccess::stall_commit_ms());
                } else if (row.path != Path::NO_DEBOUNCE) {
                    panel_->on_release();
                }
            }
        }
        CHECK(panel_->get_state() == State::VERIFY);
        CHECK(verify_entries == 1);
    }
}
