// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../../include/moonraker_api.h"
#include "../../include/moonraker_client_mock.h"
#include "../../include/printer_state.h"
#include "../../lvgl/lvgl.h"
#include "../lvgl_test_fixture.h"
#include "../test_helpers/printer_state_test_access.h"
#include "../ui_test_utils.h"
#include "core/update_queue.h"
#include "printer_discovery.h"

#include <atomic>

#include "../catch_amalgamated.hpp"

using namespace helix;

class PIDCalibrateTestFixture : public LVGLTestFixture {
  public:
    PIDCalibrateTestFixture() : mock_client_(MoonrakerClientMock::PrinterType::VORON_24) {
        state_.init_subjects(false);
        // execute_gcode() halted gate would otherwise reject every command.
        state_.set_klippy_state_sync(helix::KlippyState::READY);
        api_ = std::make_unique<MoonrakerAPI>(mock_client_, state_);
    }
    ~PIDCalibrateTestFixture() {
        // Run what the collectors queued while this fixture's PrinterState is
        // still alive: the idle-fallback callbacks close over state_, so leaving
        // them for the next fixture's drain reaches a dead object.
        helix::ui::UpdateQueue::instance().drain_until_empty();

        api_.reset();
    }

    MoonrakerClientMock mock_client_;
    PrinterState state_;
    std::unique_ptr<MoonrakerAPI> api_;

    std::atomic<bool> result_received_{false};
    std::atomic<bool> error_received_{false};
    float captured_kp_ = 0, captured_ki_ = 0, captured_kd_ = 0;
    std::string captured_error_;

    std::vector<int> progress_samples_;
    std::vector<float> progress_tolerances_;

    /// Start a calibration that records its result, error and progress on the fixture.
    void start(const char* heater, int target, bool with_progress = false) {
        std::function<void(int, float)> progress;
        if (with_progress) {
            progress = [this](int sample, float tolerance) {
                progress_samples_.push_back(sample);
                progress_tolerances_.push_back(tolerance);
            };
        }
        api_->advanced().start_pid_calibrate(
            heater, target,
            [this](float kp, float ki, float kd) {
                captured_kp_ = kp;
                captured_ki_ = ki;
                captured_kd_ = kd;
                result_received_.store(true);
            },
            [this](const MoonrakerError& err) {
                captured_error_ = err.message;
                error_received_.store(true);
            },
            progress);
    }

    /// Klipper's result line for the mock hotend.
    void send_result() {
        mock_client_.dispatch_gcode_response(
            "PID parameters: pid_Kp=22.865 pid_Ki=1.292 pid_Kd=101.178");
    }

    void require_result() {
        REQUIRE(result_received_.load());
        REQUIRE_FALSE(error_received_.load());
        REQUIRE(captured_kp_ == Catch::Approx(22.865f).margin(0.001f));
        REQUIRE(captured_ki_ == Catch::Approx(1.292f).margin(0.001f));
        REQUIRE(captured_kd_ == Catch::Approx(101.178f).margin(0.001f));
    }
};

TEST_CASE_METHOD(PIDCalibrateTestFixture, "PID calibrate collector reports progress then result",
                 "[pid_calibrate]") {
    start("extruder", 200, true);
    mock_client_.dispatch_gcode_response("sample:1 pwm:0.5 asymmetry:0.2 tolerance:n/a");
    mock_client_.dispatch_gcode_response("sample:2 pwm:0.48 asymmetry:0.15 tolerance:0.045");
    // A heater that loses heat faster than it gains it reports a negative asymmetry.
    mock_client_.dispatch_gcode_response("sample:3 pwm:0.578 asymmetry:-0.1169 tolerance:0.0086");
    send_result();
    mock_client_.dispatch_gcode_response("sample:4 pwm:0.5 asymmetry:0.2 tolerance:0.01");

    require_result();
    REQUIRE(progress_samples_ == std::vector<int>{1, 2, 3});
    REQUIRE(progress_tolerances_[0] == -1.0f);
    REQUIRE(progress_tolerances_[1] == Catch::Approx(0.045f));
    REQUIRE(progress_tolerances_[2] == Catch::Approx(0.0086f));
}

TEST_CASE_METHOD(PIDCalibrateTestFixture, "PID calibrate works with no progress callback",
                 "[pid_calibrate]") {
    start("extruder", 200);
    mock_client_.dispatch_gcode_response("sample:1 pwm:0.5 asymmetry:0.2 tolerance:n/a");
    send_result();
    require_result();
}

TEST_CASE_METHOD(PIDCalibrateTestFixture, "PID calibrate collector reports a failure line",
                 "[pid_calibrate]") {
    const char* line = GENERATE("!! Error: heater extruder not heating at expected rate",
                                "Unknown command: \"PID_CALIBRATE\"");
    CAPTURE(line);
    start("extruder", 200);
    mock_client_.dispatch_gcode_response(line);

    REQUIRE(error_received_.load());
    REQUIRE_FALSE(result_received_.load());
    REQUIRE_FALSE(captured_error_.empty());
}

TEST_CASE_METHOD(PIDCalibrateTestFixture,
                 "PID calibrate survives RPC timeout and still delivers result",
                 "[pid_calibrate]") {
    // #988: a slow-cooling bed outlasts the RPC timeout while Klipper is still calibrating.
    mock_client_.force_next_gcode_error(MoonrakerErrorType::TIMEOUT,
                                        "Request timed out after 20 min", "PID_CALIBRATE");
    start("extruder", 200);
    REQUIRE_FALSE(error_received_.load());
    REQUIRE_FALSE(result_received_.load());

    send_result();
    require_result();
}

TEST_CASE_METHOD(PIDCalibrateTestFixture, "PID calibrate non-timeout RPC error still fails fast",
                 "[pid_calibrate]") {
    // A genuine RPC error (not a timeout) must still tear down the collector and report
    // failure — only TIMEOUT is treated as "keep listening".
    mock_client_.force_next_gcode_error(MoonrakerErrorType::JSON_RPC_ERROR,
                                        "Heater extruder not configured", "PID_CALIBRATE");

    api_->advanced().start_pid_calibrate(
        "extruder", 200, [this](float, float, float) { result_received_.store(true); },
        [this](const MoonrakerError& err) {
            captured_error_ = err.message;
            error_received_.store(true);
        });

    REQUIRE(error_received_.load());
    REQUIRE_FALSE(result_received_.load());

    // After a hard error the collector is unregistered: a stray result line is ignored.
    result_received_.store(false);
    mock_client_.dispatch_gcode_response(
        "PID parameters: pid_Kp=22.865 pid_Ki=1.292 pid_Kd=101.178");
    REQUIRE_FALSE(result_received_.load());
}

TEST_CASE_METHOD(PIDCalibrateTestFixture, "get_heater_pid_values returns each heater's values",
                 "[pid_calibrate]") {
    struct Row {
        const char* heater;
        float kp, ki, kd;
    };
    const Row rows[] = {{"extruder", 22.865f, 1.292f, 101.178f},
                        {"heater_bed", 73.517f, 1.132f, 1194.093f}};
    for (const auto& row : rows) {
        CAPTURE(row.heater);
        std::atomic<bool> fired{false};
        float kp = 0, ki = 0, kd = 0;
        api_->advanced().get_heater_pid_values(
            row.heater,
            [&](float p, float i, float d) {
                kp = p;
                ki = i;
                kd = d;
                fired.store(true);
            },
            [&](const MoonrakerError&) { fired.store(true); });
        REQUIRE(fired.load());
        CHECK(kp == Catch::Approx(row.kp).margin(0.001f));
        CHECK(ki == Catch::Approx(row.ki).margin(0.001f));
        CHECK(kd == Catch::Approx(row.kd).margin(0.001f));
    }
}

TEST_CASE_METHOD(PIDCalibrateTestFixture,
                 "PID calibrate asks Kalico for a looser tolerance on the bed only",
                 "[pid_calibrate]") {
    auto start = [this](const char* heater, int target) {
        mock_client_.clear_gcode_script_history();
        api_->advanced().start_pid_calibrate(
            heater, target, [](float, float, float) {}, [](const MoonrakerError&) {});
        REQUIRE_FALSE(mock_client_.gcode_script_history().empty());
        const std::string sent = mock_client_.gcode_script_history().front();
        mock_client_.dispatch_gcode_response(
            "PID parameters: pid_Kp=22.865 pid_Ki=1.292 pid_Kd=101.178");
        return sent;
    };

    SECTION("mainline Klipper takes no TOLERANCE") {
        CHECK(start("heater_bed", 60) == "PID_CALIBRATE HEATER=heater_bed TARGET=60");
    }
    SECTION("Kalico: the bed settles at 0.15, a hotend at Kalico's own 0.02") {
        helix::writable_hardware(*api_).apply_printer_info(
            json{{"app", "Kalico"}, {"software_version", "v2025.1"}});
        CHECK(start("heater_bed", 60) ==
              "PID_CALIBRATE HEATER=heater_bed TARGET=60 TOLERANCE=0.15");
        CHECK(start("extruder", 210) == "PID_CALIBRATE HEATER=extruder TARGET=210 TOLERANCE=0.02");
    }
}
