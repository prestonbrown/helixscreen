// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_belt_tension_calibrator.cpp
 * @brief BeltTensionCalibrator over the mock client: one path's sweep and the settling laps
 */

#include "../../include/belt_settle.h"
#include "../../include/belt_tension_calibrator.h"
#include "../../include/belt_tension_types.h"
#include "../../include/mock_persona.h"
#include "../../include/moonraker_api.h"
#include "../../include/moonraker_client_mock.h"
#include "../../include/printer_state.h"
#include "../../lvgl/lvgl.h"
#include "../lvgl_test_fixture.h"
#include "../test_helpers/printer_state_test_access.h"
#include "../test_helpers/script_lines.h"
#include "../ui_test_utils.h"
#include "app_globals.h"
#include "core/update_queue.h"
#include "mock/moonraker_client_mock_impl.h"
#include "printer_motion_state.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix;
using namespace helix::calibration;

/**
 * @brief Calibrator over the mock client, with the printer already homed
 *
 * Same shape as BeltApiFixture (test_moonraker_api_belt_resonance.cpp): the
 * mock answers TEST_RESONANCES by playing console lines on an lv_timer, so
 * every wait is a lv_tick_inc/lv_timer_handler_safe pump. measure_path()
 * homes through ensure_homed_then(), which reads the GLOBAL PrinterState's
 * homed_axes subject, so that one is seeded "xyz" and the sweep starts
 * without a G28.
 */
class BeltCalibratorFixture : public LVGLTestFixture {
  public:
    BeltCalibratorFixture() : mock_client_(MoonrakerClientMock::PrinterType::VORON_24) {
        state_.init_subjects(false); // Don't register XML bindings in tests
        // execute_gcode() halted gate would otherwise reject every command.
        state_.set_klippy_state_sync(helix::KlippyState::READY);
        api_ = std::make_unique<MoonrakerAPI>(mock_client_, state_);
        mock_client_.impl().set_belt_line_interval_ms(1);

        PrinterStateTestAccess::reset(get_printer_state());
        get_printer_state().init_subjects(false);
        lv_subject_set_string(get_printer_state().motion_state().get_homed_axes_subject(), "xyz");

        calibrator_ = std::make_unique<BeltTensionCalibrator>(api_.get());
    }

    ~BeltCalibratorFixture() {
        // Cancel and invalidate the guard before the test-local callback
        // targets die, then run whatever is still queued.
        calibrator_.reset();
        helix::ui::UpdateQueue::instance().drain_until_empty();
        api_.reset();
        MoonrakerClientMock::remove_belt_csvs();
    }

    /// Pump LVGL until @p flag is set; false when the bound ran out instead.
    static bool pump_until(std::atomic<bool>& flag) {
        for (int i = 0; i < 2000 && !flag.load(); ++i) {
            lv_tick_inc(100);
            lv_timer_handler_safe();
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        return flag.load();
    }

  protected:
    MoonrakerClientMock mock_client_;
    PrinterState state_;
    std::unique_ptr<MoonrakerAPI> api_;
    std::unique_ptr<BeltTensionCalibrator> calibrator_;
};

namespace {

/// Settle inputs for the fixture's VORON_24 persona, probe point at the bed centre.
BeltSettleInputs voron_settle_inputs() {
    const auto axis_max =
        helix::mock::descriptor(MoonrakerClientMock::PrinterType::VORON_24).axis_max;
    BeltSettleInputs in;
    in.x_max = static_cast<float>(axis_max.x);
    in.y_max = static_cast<float>(axis_max.y);
    in.has_xy_limits = true;
    in.probe_point = std::array<float, 3>{in.x_max / 2.0f, in.y_max / 2.0f, 20.0f};
    in.max_velocity_mm_s = 500.0f;
    return in;
}

} // namespace

TEST_CASE_METHOD(BeltCalibratorFixture, "measure_path reports both curves",
                 "[belt_tension][calibrator]") {
    std::atomic<bool> done{false};
    BeltResponse got;
    int last_percent = -1;
    calibrator_->measure_path(
        BeltPath::PATH_B, [&](int percent, float) { last_percent = percent; },
        [&](BeltResponse response) {
            got = std::move(response);
            done = true;
        },
        [&](const std::string& msg) { FAIL(msg); });
    REQUIRE(pump_until(done));
    CHECK(last_percent == 100);
    REQUIRE_FALSE(got.xyz.empty());
    auto peak = find_peak_frequency(got.xyz, 20.0f, got.xyz.back().first);
    REQUIRE(peak.found);
    CHECK(peak.frequency == Catch::Approx(mock_client_.impl().belt_peak_hz('B')).margin(1.0f));
    REQUIRE(got.in_plane.size() == got.xyz.size());
    for (size_t i = 0; i < got.xyz.size(); ++i) {
        CHECK(got.in_plane[i].first == got.xyz[i].first);
    }
    CHECK(calibrator_->get_state() == BeltTensionCalibrator::State::IDLE);
}

TEST_CASE_METHOD(BeltCalibratorFixture,
                 "a cancelled sweep or settle counts as motion until the printer answers it",
                 "[belt_tension][calibrator][motion][settle]") {
    const bool sweep = GENERATE(true, false);
    CAPTURE(sweep);
    std::atomic<int> settled{0};
    std::atomic<bool> answered{false};
    calibrator_->set_on_motion_settled([&]() {
        ++settled;
        answered = true;
    });
    mock_client_.defer_next("printer.gcode.script");
    bool called = false;
    if (sweep) {
        calibrator_->measure_path(
            BeltPath::PATH_A, [&](int, float) { called = true; },
            [&](BeltResponse) { called = true; }, [&](const std::string&) { called = true; });
    } else {
        calibrator_->settle(
            voron_settle_inputs(), [&]() { called = true; },
            [&](BeltSettleRefusal) { called = true; }, [&](const std::string&) { called = true; });
    }
    CHECK(calibrator_->motion_in_flight());
    calibrator_->cancel();
    // Cancel stops listening; the printer still runs what was sent.
    CHECK(calibrator_->motion_in_flight());
    mock_client_.fire_deferred("printer.gcode.script");
    REQUIRE(pump_until(answered));
    CHECK_FALSE(calibrator_->motion_in_flight());
    CHECK(settled == 1);
    CHECK_FALSE(called);
}

TEST_CASE_METHOD(BeltCalibratorFixture, "a sweep's homing is motion even after a cancel",
                 "[belt_tension][calibrator][motion]") {
    lv_subject_set_string(get_printer_state().motion_state().get_homed_axes_subject(), "");
    std::atomic<bool> answered{false};
    calibrator_->set_on_motion_settled([&]() { answered = true; });
    mock_client_.defer_next("printer.gcode.script");
    mock_client_.clear_gcode_script_history();
    calibrator_->measure_path(
        BeltPath::PATH_A, nullptr, [&](BeltResponse) { FAIL("swept"); },
        [&](const std::string&) {});
    calibrator_->cancel();
    CHECK(calibrator_->motion_in_flight());
    mock_client_.fire_deferred("printer.gcode.script");
    REQUIRE(pump_until(answered));
    CHECK_FALSE(calibrator_->motion_in_flight());
}

TEST_CASE_METHOD(BeltCalibratorFixture, "cancel while homing never starts the sweep",
                 "[belt_tension][calibrator]") {
    lv_subject_set_string(get_printer_state().motion_state().get_homed_axes_subject(), "");
    mock_client_.clear_gcode_script_history();
    bool called = false;
    calibrator_->measure_path(
        BeltPath::PATH_A, [&](int, float) { called = true; }, [&](BeltResponse) { called = true; },
        [&](const std::string&) { called = true; });
    calibrator_->cancel();
    for (int i = 0; i < 500; ++i) {
        helix::ui::UpdateQueue::instance().drain_until_empty();
        lv_tick_inc(10);
        lv_timer_handler_safe();
    }
    const auto history = mock_client_.gcode_script_history();
    const bool homed = std::any_of(history.begin(), history.end(), [](const std::string& g) {
        return g.find("G28") != std::string::npos;
    });
    const bool swept = std::any_of(history.begin(), history.end(), [](const std::string& g) {
        return g.find("TEST_RESONANCES") != std::string::npos;
    });
    CHECK(homed); // the homing path really ran
    CHECK_FALSE(swept);
    CHECK_FALSE(called);
}

TEST_CASE_METHOD(BeltCalibratorFixture,
                 "settle sends the planned laps, homing first if needed, and reports on the ack",
                 "[belt_tension][calibrator][settle]") {
    const bool homed = GENERATE(true, false);
    CAPTURE(homed);
    if (!homed) {
        lv_subject_set_string(get_printer_state().motion_state().get_homed_axes_subject(), "");
    }
    const auto inputs = voron_settle_inputs();
    const auto plan = plan_belt_settle(inputs);
    REQUIRE(plan.refusal == BeltSettleRefusal::NONE);
    mock_client_.clear_gcode_script_history();

    std::atomic<bool> done{false};
    calibrator_->settle(
        inputs, [&]() { done = true; },
        [&](BeltSettleRefusal r) { FAIL("refused: " << static_cast<int>(r)); },
        [&](const std::string& msg) { FAIL(msg); });
    REQUIRE(pump_until(done));
    auto expected = helix::test::script_lines(plan.gcode);
    if (!homed) {
        expected.insert(expected.begin(), "G28");
    }
    CHECK(mock_client_.gcode_script_history() == expected);
    CHECK(calibrator_->get_state() == BeltTensionCalibrator::State::IDLE);
}

TEST_CASE_METHOD(BeltCalibratorFixture, "settle sends the laps with the plan's timeout",
                 "[belt_tension][calibrator][settle]") {
    // 10 mm/s max velocity laps at 6 mm/s: the plan's timeout is far past the
    // default a G-code request gets.
    auto inputs = voron_settle_inputs();
    inputs.max_velocity_mm_s = 10.0f;
    const auto plan = plan_belt_settle(inputs);
    REQUIRE(plan.refusal == BeltSettleRefusal::NONE);
    REQUIRE(plan.timeout_ms > belt_settle::kMinTimeoutMs);

    std::atomic<bool> done{false};
    calibrator_->settle(
        inputs, [&]() { done = true; },
        [&](BeltSettleRefusal r) { FAIL("refused: " << static_cast<int>(r)); },
        [&](const std::string& msg) { FAIL(msg); });
    REQUIRE(pump_until(done));
    CHECK(mock_client_.last_send_timeout_ms() == plan.timeout_ms);
}

TEST_CASE_METHOD(BeltCalibratorFixture, "a refused settle sends nothing",
                 "[belt_tension][calibrator][settle]") {
    // Unhomed too: a refusal known before homing must not home either.
    lv_subject_set_string(get_printer_state().motion_state().get_homed_axes_subject(), "");
    auto inputs = voron_settle_inputs();
    inputs.probe_point.reset();
    mock_client_.clear_gcode_script_history();

    std::optional<BeltSettleRefusal> refusal;
    bool other = false;
    calibrator_->settle(
        inputs, [&]() { other = true; }, [&](BeltSettleRefusal r) { refusal = r; },
        [&](const std::string&) { other = true; });
    for (int i = 0; i < 50; ++i) {
        helix::ui::UpdateQueue::instance().drain_until_empty();
        lv_tick_inc(10);
        lv_timer_handler_safe();
    }
    REQUIRE(refusal.has_value());
    CHECK(*refusal == BeltSettleRefusal::NO_PROBE_POINT);
    CHECK_FALSE(other);
    CHECK(mock_client_.gcode_script_history().empty());
    CHECK(calibrator_->get_state() == BeltTensionCalibrator::State::IDLE);
}

TEST_CASE_METHOD(BeltCalibratorFixture, "a lap the printer rejects is a settle error",
                 "[belt_tension][calibrator][settle]") {
    mock_client_.fail_next("printer.gcode.script", MoonrakerError::unknown("Move out of range"));
    std::atomic<bool> failed{false};
    std::string message;
    calibrator_->settle(
        voron_settle_inputs(), [&]() { FAIL("settle reported done"); },
        [&](BeltSettleRefusal r) { FAIL("refused: " << static_cast<int>(r)); },
        [&](const std::string& msg) {
            message = msg;
            failed = true;
        });
    REQUIRE(pump_until(failed));
    CHECK(message.find("Move out of range") != std::string::npos);
    CHECK(calibrator_->get_state() == BeltTensionCalibrator::State::ERROR);
}

TEST_CASE_METHOD(BeltCalibratorFixture, "a failed homing ends the settle's motion",
                 "[belt_tension][calibrator][settle]") {
    lv_subject_set_string(get_printer_state().motion_state().get_homed_axes_subject(), "");
    mock_client_.fail_next("printer.gcode.script", MoonrakerError::unknown("Homing failed"));
    std::atomic<bool> failed{false};
    calibrator_->settle(
        voron_settle_inputs(), [&]() { FAIL("settle reported done"); },
        [&](BeltSettleRefusal r) { FAIL("refused: " << static_cast<int>(r)); },
        [&](const std::string&) { failed = true; });
    REQUIRE(pump_until(failed));
    CHECK_FALSE(calibrator_->motion_in_flight());
}
