// SPDX-License-Identifier: GPL-3.0-or-later

#include "../lvgl_test_fixture.h"
#include "../test_helpers/printer_state_test_access.h"
#include "core/update_queue.h"
#include "lvgl/lvgl.h"
#include "moonraker_api.h"
#include "moonraker_client_mock.h"
#include "pid_progress_tracker.h"
#include "printer_discovery.h"
#include "printer_state.h"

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

TEST_CASE_METHOD(PIDCalibrateTestFixture, "PID calibrate works with no progress callback",
                 "[pid_calibrate]") {
    start("extruder", 200);
    mock_client_.dispatch_gcode_response("sample:1 pwm:0.5 asymmetry:0.2 tolerance:n/a");
    mock_client_.dispatch_gcode_response( // Kalico's dual loop warns and carries on
        "!! Depending on the thermal mass this might prevent successful calibration.");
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

TEST_CASE("PidProgressTracker: heating, measured ETA, held at 95 until complete",
          "[pid_progress]") {
    PidProgressTracker tracker;
    tracker.start(PidProgressTracker::Heater::EXTRUDER, 200, 25.0f);
    tracker.on_temperature(50.0f, 1000);
    CHECK(tracker.phase() == PidProgressTracker::Phase::HEATING);
    CHECK(tracker.progress_percent() > 0);
    CHECK(tracker.progress_percent() < 95);
    tracker.on_temperature(210.0f, 30000); // overshoot is still heating
    CHECK(tracker.phase() == PidProgressTracker::Phase::HEATING);
    tracker.on_temperature(195.0f, 45000); // back under target
    CHECK(tracker.phase() == PidProgressTracker::Phase::OSCILLATING);

    tracker.on_temperature(205.0f, 60000);
    tracker.on_temperature(195.0f, 75000);
    const auto eta = tracker.eta_seconds(); // 3 cycles left at 30 s each
    REQUIRE(eta.has_value());
    CHECK(*eta >= 80);
    CHECK(*eta <= 100);

    for (uint32_t t = 90000; t < 250000; t += 30000) {
        tracker.on_temperature(205.0f, t);
        tracker.on_temperature(195.0f, t + 15000);
    }
    CHECK(tracker.progress_percent() == 95);
    tracker.mark_complete();
    CHECK(tracker.progress_percent() == 100);
}

TEST_CASE("PidProgressTracker with history provides immediate ETA", "[pid_progress]") {
    PidProgressTracker tracker;
    tracker.set_history(2.0f, 300.0f); // 2 s per degree, 300 s of oscillation
    tracker.start(PidProgressTracker::Heater::BED, 100, 25.0f);

    const auto eta = tracker.eta_seconds(); // 75 * 2 + 300
    REQUIRE(eta.has_value());
    CHECK(*eta >= 440);
    CHECK(*eta <= 460);
}

TEST_CASE("PidProgressTracker measured values for persistence", "[pid_progress]") {
    PidProgressTracker tracker;
    tracker.start(PidProgressTracker::Heater::BED, 100, 25.0f);

    // Simulate heating: establish start tick, then 75 degrees in 150 seconds = 2.0 s/°C
    tracker.on_temperature(25.0f, 1000);    // establishes start_tick_ = 1000
    tracker.on_temperature(100.0f, 151000); // 75°C in 150s → 2.0 s/°C
    REQUIRE(tracker.measured_heat_rate() > 1.9f);
    REQUIRE(tracker.measured_heat_rate() < 2.1f);

    // Enter oscillation phase
    tracker.on_temperature(105.0f, 160000); // overshoot
    tracker.on_temperature(95.0f, 180000);  // first downward crossing

    // 4 more cycles, 60 seconds each
    uint32_t t = 180000;
    for (int i = 0; i < 4; i++) {
        t += 30000;
        tracker.on_temperature(105.0f, t);
        t += 30000;
        tracker.on_temperature(95.0f, t);
    }

    // 5 oscillations total, 4 measured intervals of 60s each = 240s total
    float osc_duration = tracker.measured_oscillation_duration();
    REQUIRE(osc_duration > 230.0f);
    REQUIRE(osc_duration < 250.0f);
}
