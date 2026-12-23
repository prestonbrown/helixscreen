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
#include "../ui_test_utils.h"
#include "app_globals.h"
#include "core/update_queue.h"
#include "mock/moonraker_client_mock_impl.h"
#include "printer_motion_state.h"

#include <array>
#include <atomic>
#include <chrono>
#include <memory>
#include <optional>
#include <string>
#include <thread>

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
