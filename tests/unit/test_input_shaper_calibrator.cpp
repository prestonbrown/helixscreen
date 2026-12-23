// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_input_shaper_calibrator.cpp
 * @brief Unit tests for InputShaperCalibrator's calibration state machine
 *
 * The calibrator is driven through a real MoonrakerAPI backed by
 * MoonrakerClientMock, so every case exercises the state machine. A
 * default-constructed calibrator has no API and returns early from each call.
 *
 * ensure_homed_then() reads the GLOBAL PrinterState's homed_axes subject, so the
 * fixture seeds it with "xyz": the continuation then runs synchronously and the
 * calibrator reaches the API on the caller's thread. Cases that need to observe a state the
 * calibrator only holds while a command is outstanding (CHECKING_ADXL) call unhome() first — the
 * G28 ensure_homed_then() then sends is held by HomingGateAPI until the test releases or fails it.
 */

#include "../../include/calibration_types.h"
#include "../../include/core/update_queue.h"
#include "../../include/input_shaper_calibrator.h"
#include "../../include/moonraker_api.h"
#include "../../include/moonraker_client_mock.h"
#include "../../include/moonraker_error.h"
#include "../../include/printer_state.h"
#include "../../include/resonance_console.h"
#include "../../lvgl/lvgl.h"
#include "../lvgl_test_fixture.h"
#include "../test_helpers/printer_state_test_access.h"
#include "../ui_test_utils.h"
#include "app_globals.h"
#include "printer_motion_state.h"

#include <atomic>
#include <cstdio>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix;
using namespace helix::calibration;

namespace {

/**
 * @brief MoonrakerAPI over the mock client that HOLDS the G28 ensure_homed_then() sends
 *
 * Everything except "G28" passes straight through to the real implementation,
 * so the mock's SHAPER_CALIBRATE / MEASURE_AXES_NOISE / SET_INPUT_SHAPER
 * transcripts still drive the calibrator. Holding G28 gives a test a window in
 * which the calibrator has committed to a state but the command has not yet
 * come back — the only way to observe CHECKING_ADXL from outside — and a
 * first-class way to fail a run without inventing a fake error path.
 */
class HomingGateAPI : public MoonrakerAPI {
  public:
    using MoonrakerAPI::MoonrakerAPI;

    void execute_gcode(const std::string& gcode, IMoonrakerAPI::SuccessCallback on_success,
                       IMoonrakerAPI::ErrorCallback on_error, uint32_t timeout_ms = 0,
                       bool silent = false, IMoonrakerAPI::SuccessCallback on_queued = nullptr,
                       bool caller_surfaces_errors = true, bool bypass_busy_gate = false) override {
        if (gcode == "G28") {
            g28_success_ = std::move(on_success);
            g28_error_ = std::move(on_error);
            return; // held: the test decides when homing finishes
        }
        MoonrakerAPI::execute_gcode(gcode, std::move(on_success), std::move(on_error), timeout_ms,
                                    silent, std::move(on_queued), caller_surfaces_errors);
    }

    [[nodiscard]] bool g28_pending() const {
        return static_cast<bool>(g28_success_);
    }

    /// Answer the held G28 with success, letting the calibrator proceed.
    void finish_homing() {
        auto cb = std::move(g28_success_);
        g28_success_ = nullptr;
        g28_error_ = nullptr;
        if (cb) {
            cb();
        }
    }

    /// Fail the held G28 the way Klipper does when homing aborts.
    void fail_homing(const std::string& message) {
        auto cb = std::move(g28_error_);
        g28_success_ = nullptr;
        g28_error_ = nullptr;
        if (cb) {
            MoonrakerError err;
            err.type = MoonrakerErrorType::JSON_RPC_ERROR;
            err.message = message;
            cb(err);
        }
    }

  private:
    IMoonrakerAPI::SuccessCallback g28_success_;
    IMoonrakerAPI::ErrorCallback g28_error_;
};

} // namespace

// Test Fixture

/**
 * @brief Test fixture for InputShaperCalibrator testing
 *
 * Owns the mock client, the API the calibrator talks through, and the callback
 * capture the assertions read.
 */
class InputShaperCalibratorTestFixture : public LVGLTestFixture {
  public:
    InputShaperCalibratorTestFixture() : mock_client_(MoonrakerClientMock::PrinterType::VORON_24) {
        // A previous mock run in THIS process may have left the calibration
        // CSVs behind; the collector keys its "chart available" decision off
        // them. Scoped to our own PID so the removal cannot reach a concurrent
        // shard's fixture (see MoonrakerClientMock::shaper_csv_path).
        MoonrakerClientMock::remove_shaper_csvs();

        printer_state_.init_subjects(false);
        // execute_gcode()'s halted gate would otherwise reject every command.
        printer_state_.set_klippy_state_sync(KlippyState::READY);
        api_ = std::make_unique<HomingGateAPI>(mock_client_, printer_state_);

        // ensure_homed_then() reads the GLOBAL PrinterState, not the one the
        // API was built with, so seed that one too. "xyz" = fully homed, which
        // makes the continuation run synchronously.
        PrinterStateTestAccess::reset(get_printer_state());
        get_printer_state().init_subjects(false);
        lv_subject_set_string(get_printer_state().motion_state().get_homed_axes_subject(), "xyz");

        calibrator_ = InputShaperCalibrator(api_.get());
        // Nothing the fixture itself did should show up in the transcript the
        // apply/save cases assert on.
        mock_client_.clear_gcode_script_history();
        reset_callbacks();
    }

    ~InputShaperCalibratorTestFixture() override {
        helix::ui::UpdateQueue::instance().drain();
        MoonrakerClientMock::remove_shaper_csvs();
    }

    void reset_callbacks() {
        accel_check_complete_ = false;
        progress_updates_.clear();
        result_received_ = false;
        success_called_ = false;
        error_received_ = false;
        captured_noise_level_ = 0.0f;
        captured_result_ = InputShaperResult{};
        captured_error_.clear();
    }

    // Callback handlers for capturing results
    void on_accel_check(float noise_level) {
        accel_check_complete_ = true;
        captured_noise_level_ = noise_level;
    }

    /// One report from the calibrator's progress callback. The phase is kept
    /// because the percentage alone cannot distinguish "still sweeping" from
    /// "Klipper is fitting shapers" — the reason ProgressCallback carries it
    ///.
    struct ProgressEvent {
        int percent;
        ShaperCalibrationPhase phase;
        float freq_hz;
    };

    void on_progress(int percent, ShaperCalibrationPhase phase, float freq_hz = 0.0f) {
        progress_updates_.push_back({percent, phase, freq_hz});
    }

    void on_result(const InputShaperResult& result) {
        result_received_ = true;
        captured_result_ = result;
    }

    void on_success() {
        success_called_ = true;
    }

    void on_error(const std::string& message) {
        error_received_ = true;
        captured_error_ = message;
    }

    /**
     * @brief Report the toolhead as un-homed so ensure_homed_then() sends a G28
     *
     * HomingGateAPI holds that G28, so the calibrator stays in the state it
     * committed to until release_homing() / fail_homing() is called.
     */
    static void unhome() {
        lv_subject_set_string(get_printer_state().motion_state().get_homed_axes_subject(), "");
    }

    void release_homing() {
        api_->finish_homing();
        // ensure_homed_then() wraps its callbacks in AsyncLifetimeGuard::bg_cb(),
        // which routes through the UpdateQueue rather than running inline.
        helix::ui::UpdateQueue::instance().drain();
    }

    void fail_homing(const std::string& message) {
        api_->fail_homing(message);
        helix::ui::UpdateQueue::instance().drain();
    }

    /**
     * @brief Pump the mock's transcript timers and the UpdateQueue until @p pred holds
     *
     * The mock replays SHAPER_CALIBRATE as ~43 gcode_response lines on a 100ms
     * repeating timer, so a resonance run needs the tick advanced, not slept on.
     */
    bool pump_until(const std::function<bool()>& pred, int max_ticks = 400) {
        for (int i = 0; i < max_ticks && !pred(); ++i) {
            lv_tick_inc(100);
            lv_timer_handler_safe();
            helix::ui::UpdateQueue::instance().drain();
        }
        return pred();
    }

    /// Run one full resonance calibration on @p axis and wait for the result.
    bool calibrate(char axis) {
        calibrator_.run_calibration(
            axis,
            [this](int pct, ShaperCalibrationPhase ph, float hz) { on_progress(pct, ph, hz); },
            [this](const InputShaperResult& r) { on_result(r); },
            [this](const std::string& err) { on_error(err); });
        return pump_until([this] { return result_received_.load() || error_received_.load(); });
    }

  protected:
    MoonrakerClientMock mock_client_;
    PrinterState printer_state_;
    std::unique_ptr<HomingGateAPI> api_;
    InputShaperCalibrator calibrator_;

    // Callback state tracking
    std::atomic<bool> accel_check_complete_{false};
    std::vector<ProgressEvent> progress_updates_;
    std::atomic<bool> result_received_{false};
    std::atomic<bool> success_called_{false};
    std::atomic<bool> error_received_{false};

    // Captured values
    float captured_noise_level_ = 0.0f;
    InputShaperResult captured_result_;
    std::string captured_error_;
};

TEST_CASE_METHOD(InputShaperCalibratorTestFixture, "cancel() returns an in-progress run to IDLE",
                 "[calibrator][input_shaper][state]") {
    calibrator_.run_calibration('X', nullptr, nullptr,
                                [this](const std::string& err) { on_error(err); });
    REQUIRE(calibrator_.get_state() == InputShaperCalibrator::State::TESTING_X);
    REQUIRE(calibrator_.is_active());

    calibrator_.cancel();

    REQUIRE(calibrator_.get_state() == InputShaperCalibrator::State::IDLE);
    REQUIRE_FALSE(calibrator_.is_active());
}

TEST_CASE_METHOD(InputShaperCalibratorTestFixture,
                 "check_accelerometer changes state to CHECKING_ADXL",
                 "[calibrator][input_shaper][accel]") {
    // Un-homed, so ensure_homed_then() has to send a G28 the fixture holds.
    // That is the window in which CHECKING_ADXL is observable from outside.
    unhome();

    calibrator_.check_accelerometer([this](float noise) { on_accel_check(noise); },
                                    [this](const std::string& err) { on_error(err); });

    REQUIRE(api_->g28_pending());
    REQUIRE(calibrator_.get_state() == InputShaperCalibrator::State::CHECKING_ADXL);
    REQUIRE(calibrator_.is_active());
    REQUIRE_FALSE(accel_check_complete_);

    // Homing lands, the noise measurement runs, and the calibrator releases.
    release_homing();
    // The measurement answers on the WebSocket thread; its outcome lands through the queue.
    helix::ui::UpdateQueue::instance().drain();

    REQUIRE(accel_check_complete_);
    REQUIRE_FALSE(error_received_);
    REQUIRE(calibrator_.get_state() == InputShaperCalibrator::State::IDLE);
}

TEST_CASE_METHOD(InputShaperCalibratorTestFixture,
                 "a failed accelerometer check keeps the firmware's cause until the next check",
                 "[calibrator][input_shaper][accel][error]") {
    unhome();
    calibrator_.check_accelerometer([this](float noise) { on_accel_check(noise); },
                                    [this](const std::string& err) { on_error(err); });
    REQUIRE(api_->g28_pending());
    fail_homing("Move out of range: 300.000 > 250.00");
    REQUIRE(error_received_);
    CHECK(calibrator_.last_error_cause() == "Move out of range: 300.000 > 250.00");

    unhome();
    calibrator_.check_accelerometer(nullptr, nullptr);
    CHECK(calibrator_.last_error_cause().empty());
}

TEST_CASE_METHOD(InputShaperCalibratorTestFixture,
                 "a calibrator with no callbacks still checks, runs and applies",
                 "[calibrator][input_shaper][accel][calibration][apply][edge_case]") {
    calibrator_.check_accelerometer(nullptr, nullptr);
    // The measurement answers on the WebSocket thread; its outcome lands through the queue.
    helix::ui::UpdateQueue::instance().drain();
    REQUIRE(calibrator_.get_state() == InputShaperCalibrator::State::IDLE);
    REQUIRE(calibrator_.get_results().noise_level > 0.0f);

    calibrator_.run_calibration('X', nullptr, nullptr, nullptr);
    REQUIRE(calibrator_.get_state() == InputShaperCalibrator::State::TESTING_X);
    REQUIRE(pump_until([this] { return calibrator_.get_results().has_x(); }));
    CHECK(calibrator_.get_results().x_result.axis == 'X');

    mock_client_.clear_gcode_script_history();
    ApplyConfig config;
    config.shaper_type = "mzv";
    config.frequency = 36.7f;
    calibrator_.apply_settings(config, nullptr, nullptr);
    CHECK(mock_client_.gcode_script_history().size() == 1);
}

TEST_CASE_METHOD(InputShaperCalibratorTestFixture,
                 "check_accelerometer stores noise level in results",
                 "[calibrator][input_shaper][accel]") {
    calibrator_.check_accelerometer([this](float noise) { on_accel_check(noise); },
                                    [this](const std::string& err) { on_error(err); });
    // The measurement answers on the WebSocket thread; its outcome lands through the queue.
    helix::ui::UpdateQueue::instance().drain();

    REQUIRE(accel_check_complete_);
    REQUIRE_FALSE(error_received_);

    // The mock reports 12.345678 (x), 15.678901 (y); NoiseCheckCollector reports
    // max(x, y) as the overall level.
    CHECK(captured_noise_level_ == Catch::Approx(15.678901f).margin(0.001f));
    // ...and the calibrator stores exactly what it reported.
    CHECK(calibrator_.get_results().noise_level == Catch::Approx(captured_noise_level_));
}

TEST_CASE_METHOD(InputShaperCalibratorTestFixture,
                 "check_accelerometer surfaces a missing accelerometer as an error",
                 "[calibrator][input_shaper][accel][error]") {
    mock_client_.set_accelerometer_available(false);

    calibrator_.check_accelerometer([this](float noise) { on_accel_check(noise); },
                                    [this](const std::string& err) { on_error(err); });
    // The measurement answers on the WebSocket thread; its outcome lands through the queue.
    helix::ui::UpdateQueue::instance().drain();

    REQUIRE(error_received_);
    REQUIRE_FALSE(accel_check_complete_);
    CHECK(captured_error_.find("adxl345") != std::string::npos);
    // Error unwinds the state machine.
    CHECK(calibrator_.get_state() == InputShaperCalibrator::State::IDLE);
}

TEST_CASE_METHOD(InputShaperCalibratorTestFixture, "run_calibration rejects an axis other than X/Y",
                 "[calibrator][input_shaper][calibration][validation]") {
    const char axis = GENERATE('Z', 'A', '\0');
    INFO("axis: " << static_cast<int>(axis));

    calibrator_.run_calibration(
        axis, nullptr, [this](const InputShaperResult& r) { on_result(r); },
        [this](const std::string& err) { on_error(err); });

    REQUIRE(error_received_);
    CHECK(captured_error_.find("Invalid axis") != std::string::npos);
    CHECK(captured_error_.find("must be X or Y") != std::string::npos);
    CHECK_FALSE(result_received_);
    CHECK(calibrator_.get_state() == InputShaperCalibrator::State::IDLE);
}

TEST_CASE_METHOD(InputShaperCalibratorTestFixture,
                 "run_calibration Y result is stored separately from X",
                 "[calibrator][input_shaper][calibration]") {
    REQUIRE(calibrate('X'));
    REQUIRE(result_received_);
    reset_callbacks();

    REQUIRE(calibrate('Y'));
    REQUIRE(result_received_);
    REQUIRE_FALSE(error_received_);

    const auto& results = calibrator_.get_results();
    CHECK(results.has_x());
    CHECK(results.has_y());
    CHECK(results.x_result.axis == 'X');
    CHECK(results.y_result.axis == 'Y');
    CHECK(results.is_complete());
    // Both axes present promotes the machine to READY.
    CHECK(calibrator_.get_state() == InputShaperCalibrator::State::READY);
}

TEST_CASE_METHOD(InputShaperCalibratorTestFixture,
                 "a calibrator destroyed mid-run never delivers that run's result",
                 "[calibrator][input_shaper][calibration][lifetime]") {
    // The input shaper overlay rebuilds its calibrator when it is reopened, while
    // the printer is still sweeping for the one it had before.
    auto doomed = std::make_unique<InputShaperCalibrator>(api_.get());
    doomed->run_calibration(
        'X', [this](int pct, ShaperCalibrationPhase ph, float hz) { on_progress(pct, ph, hz); },
        [this](const InputShaperResult& r) { on_result(r); },
        [this](const std::string& err) { on_error(err); });
    REQUIRE(pump_until([this] { return !progress_updates_.empty(); }));
    REQUIRE_FALSE(result_received_);

    doomed.reset();
    pump_until([this] { return result_received_.load() || error_received_.load(); });

    CHECK_FALSE(result_received_);
    CHECK_FALSE(error_received_);
}

TEST_CASE_METHOD(InputShaperCalibratorTestFixture, "cannot start calibration while already running",
                 "[calibrator][input_shaper][calibration][guard]") {
    calibrator_.run_calibration('X', nullptr, nullptr, nullptr);
    REQUIRE(calibrator_.get_state() == InputShaperCalibrator::State::TESTING_X);

    bool second_error = false;
    std::string second_message;
    calibrator_.run_calibration(
        'Y', nullptr, [this](const InputShaperResult& r) { on_result(r); },
        [&](const std::string& err) {
            second_error = true;
            second_message = err;
        });

    // The concurrency guard rejects the second run.
    REQUIRE(second_error);
    CHECK(second_message.find("already in progress") != std::string::npos);
    // ...and does not disturb the run already going.
    CHECK(calibrator_.get_state() == InputShaperCalibrator::State::TESTING_X);
    CHECK_FALSE(result_received_);
}

TEST_CASE_METHOD(InputShaperCalibratorTestFixture, "progress callback is called during calibration",
                 "[calibrator][input_shaper][progress]") {
    REQUIRE(calibrate('X'));
    REQUIRE(result_received_);
    REQUIRE_FALSE(error_received_);

    // The calibrator forwards the API's progress verbatim.
    REQUIRE(progress_updates_.size() > 1);

    // The run ends on a Complete/100 report, emitted just before the result.
    CHECK(progress_updates_.back().percent == 100);
    CHECK(progress_updates_.back().phase == ShaperCalibrationPhase::Complete);

    bool saw_sweeping = false;
    bool saw_analyzing = false;
    int last_sweep_percent = -1;
    for (size_t i = 0; i < progress_updates_.size(); ++i) {
        const auto& ev = progress_updates_[i];
        INFO("progress[" << i << "] = " << ev.percent << " phase=" << static_cast<int>(ev.phase));
        CHECK(ev.percent >= 0);
        CHECK(ev.percent <= 100);
        if (ev.phase == ShaperCalibrationPhase::Sweeping) {
            saw_sweeping = true;
            // The sweep percentage tracks frequency, so it never goes backwards.
            CHECK(ev.percent >= last_sweep_percent);
            last_sweep_percent = ev.percent;
        } else if (ev.phase == ShaperCalibrationPhase::Analyzing) {
            saw_analyzing = true;
        }
    }

    // Both phases are reported: the UI switches from a bar to a spinner on the
    // Analyzing report, which carries no meaningful percentage of its own.
    CHECK(saw_sweeping);
    CHECK(saw_analyzing);
}

TEST_CASE_METHOD(InputShaperCalibratorTestFixture, "apply_settings sends SET_INPUT_SHAPER",
                 "[calibrator][input_shaper][apply]") {
    const struct {
        char axis;
        const char* type;
        float frequency;
        const char* sent_type;
        const char* sent_freq;
        const char* other_axis;
    } rows[] = {
        {'X', "mzv", 36.7f, "SHAPER_TYPE_X=mzv", "SHAPER_FREQ_X=36.7", "SHAPER_TYPE_Y"},
        {'Y', "ei", 47.6f, "SHAPER_TYPE_Y=ei", "SHAPER_FREQ_Y=47.6", "SHAPER_TYPE_X"},
    };
    for (const auto& row : rows) {
        INFO("axis " << row.axis);
        reset_callbacks();
        mock_client_.clear_gcode_script_history();
        ApplyConfig config;
        config.axis = row.axis;
        config.shaper_type = row.type;
        config.frequency = row.frequency;

        calibrator_.apply_settings(
            config, [this]() { on_success(); }, [this](const std::string& err) { on_error(err); });

        REQUIRE(success_called_);
        CHECK_FALSE(error_received_);
        REQUIRE(mock_client_.gcode_script_history().size() == 1);
        const std::string& sent = mock_client_.gcode_script_history()[0];
        INFO("sent: " << sent);
        CHECK(sent.find("SET_INPUT_SHAPER") != std::string::npos);
        CHECK(sent.find(row.sent_type) != std::string::npos);
        CHECK(sent.find(row.sent_freq) != std::string::npos);
        CHECK(sent.find(row.other_axis) == std::string::npos);
    }
}

TEST_CASE_METHOD(InputShaperCalibratorTestFixture,
                 "apply_settings refuses a missing type or frequency and sends nothing",
                 "[calibrator][input_shaper][apply][validation]") {
    const struct {
        const char* type;
        float frequency;
        const char* names;
    } rows[] = {
        {"", 36.7f, "shaper_type"},
        {"mzv", 0.0f, "frequency"},
        {"mzv", -10.0f, "frequency"},
    };
    for (const auto& row : rows) {
        INFO("type '" << row.type << "' at " << row.frequency);
        reset_callbacks();
        ApplyConfig config;
        config.shaper_type = row.type;
        config.frequency = row.frequency;

        calibrator_.apply_settings(
            config, [this]() { on_success(); }, [this](const std::string& err) { on_error(err); });

        REQUIRE(error_received_);
        CHECK_FALSE(success_called_);
        CHECK(captured_error_.find(row.names) != std::string::npos);
        CHECK(mock_client_.gcode_script_history().empty());
    }
}

TEST_CASE_METHOD(InputShaperCalibratorTestFixture, "state returns to IDLE on error",
                 "[calibrator][input_shaper][error][state]") {
    // Reach a live TESTING_X first — asserting IDLE from IDLE proves nothing.
    unhome();
    calibrator_.run_calibration(
        'X', nullptr, [this](const InputShaperResult& r) { on_result(r); },
        [this](const std::string& err) { on_error(err); });

    REQUIRE(api_->g28_pending());
    REQUIRE(calibrator_.get_state() == InputShaperCalibrator::State::TESTING_X);

    // Klipper aborts the homing move that SHAPER_CALIBRATE needs.
    fail_homing("Move out of range: 300.000 > 250.00");

    REQUIRE(error_received_);
    CHECK(captured_error_.find("Homing failed") != std::string::npos);
    CHECK_FALSE(result_received_);
    // The homing error path unwinds the machine.
    CHECK(calibrator_.get_state() == InputShaperCalibrator::State::IDLE);
    CHECK_FALSE(calibrator_.is_active());
    // The firmware's own words are kept for the outcome's failure class...
    CHECK(calibrator_.last_error_cause() == "Move out of range: 300.000 > 250.00");
    // ...until the next run starts.
    calibrator_.run_calibration('X', nullptr, nullptr, nullptr);
    CHECK(calibrator_.last_error_cause().empty());
}

TEST_CASE_METHOD(InputShaperCalibratorTestFixture,
                 "a firmware halt during homing is reported as a firmware fault",
                 "[calibrator][input_shaper][error][1021]") {
    unhome();
    calibrator_.check_accelerometer([this](float noise) { on_accel_check(noise); },
                                    [this](const std::string& err) { on_error(err); });
    REQUIRE(api_->g28_pending());

    fail_homing(R"({"code":"key60", "msg":"Internal error on command:G1 Z-10 F600"})");

    REQUIRE(error_received_);
    // homing_error_message() gives firmware-halt classification priority over
    // the generic "Homing failed" wording.
    CHECK(captured_error_.find("firmware") != std::string::npos);
    CHECK(captured_error_.find("key60") == std::string::npos);
    CHECK(calibrator_.get_state() == InputShaperCalibrator::State::IDLE);
}

// A calibration command (G28, MEASURE_AXES_NOISE, SHAPER_CALIBRATE) can trip a Klipper
// internal error or shutdown, which halts the printer. The message says to restart the
// firmware; an ordinary failure keeps the wizard's own wording (#1021).
TEST_CASE("firmware_halt_message recognizes a halted printer",
          "[calibrator][input_shaper][error_handling][1021]") {
    const struct {
        MoonrakerErrorType type;
        const char* message;
        bool halted;
    } rows[] = {
        {MoonrakerErrorType::NOT_READY, "Klipper is halted — restart firmware to continue", true},
        {MoonrakerErrorType::JSON_RPC_ERROR,
         R"({"code":"key60", "msg":"Internal error on command:G1 Z-10 F600", "values": ["G1 Z-10 F600"]})",
         true},
        {MoonrakerErrorType::JSON_RPC_ERROR, "Lost communication with MCU 'mcu' — Klipper shutdown",
         true},
        {MoonrakerErrorType::JSON_RPC_ERROR,
         "MEASURE_AXES_NOISE requires [adxl345] accelerometer in printer.cfg", false},
        {MoonrakerErrorType::TIMEOUT, "Request timed out after 30s", false},
    };
    for (const auto& row : rows) {
        INFO(row.message);
        MoonrakerError err;
        err.type = row.type;
        err.message = row.message;

        const std::string msg = InputShaperCalibrator::firmware_halt_message(err);
        CHECK(msg.empty() != row.halted);
        if (row.halted) {
            CHECK(msg.find("firmware") != std::string::npos);
            // No raw JSON envelope reaches the user.
            CHECK(msg.find("\"code\"") == std::string::npos);
            CHECK(msg.find("key60") == std::string::npos);
        }
    }
}
