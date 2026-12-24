// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_moonraker_api_input_shaper.cpp
 * @brief Unit tests for MoonrakerAPI input shaper calibration methods
 *
 * Tests the InputShaperCollector pattern and API methods:
 * - start_resonance_test() - SHAPER_CALIBRATE command execution
 * - set_input_shaper() - SET_INPUT_SHAPER command execution
 * - Response parsing for calibration results
 * - Error handling for missing accelerometer
 *
 * Uses mock client to simulate G-code responses from Klipper.
 */

#include "../../include/calibration_types.h" // For InputShaperResult
#include "../../include/moonraker_api.h"
#include "../../include/moonraker_client_mock.h"
#include "../../include/printer_calibration_state.h"
#include "../../include/printer_state.h"
#include "../../include/resonance_console.h"
#include "../../lvgl/lvgl.h"
#include "../lvgl_test_fixture.h"
#include "../test_helpers/log_capture.h"
#include "../ui_test_utils.h"
#include "app_globals.h"
#include "mock/moonraker_client_mock_impl.h"

#include <algorithm>
#include <atomic>
#include <iterator>
#include <memory>
#include <unistd.h>
#include <utility>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix;

// Test Fixture

/**
 * @brief Test fixture for input shaper API testing with mock client
 */
class InputShaperTestFixture : public LVGLTestFixture {
  public:
    InputShaperTestFixture() : mock_client_(MoonrakerClientMock::PrinterType::VORON_24) {
        state_.init_subjects(false); // Don't register XML bindings in tests
        // execute_gcode() halted gate would otherwise reject every command.
        state_.set_klippy_state_sync(helix::KlippyState::READY);
        api_ = std::make_unique<MoonrakerAPI>(mock_client_, state_);
        reset_callbacks();
    }

    ~InputShaperTestFixture() {
        // Run what the collectors queued while this fixture's PrinterState is
        // still alive: the idle-fallback callbacks close over state_, so leaving
        // them for the next fixture's drain reaches a dead object.
        helix::ui::UpdateQueue::instance().drain_until_empty();

        api_.reset();

        // This fixture drives real SHAPER_CALIBRATE runs, so the mock writes
        // both axes' CSVs. The path carries our PID, so nothing else will ever
        // overwrite them - clean up or every shard strands files in /tmp.
        MoonrakerClientMock::remove_shaper_csvs();
    }

    void reset_callbacks() {
        result_received_ = false;
        error_received_ = false;
        captured_result_ = InputShaperResult{};
        captured_error_.clear();
    }

    void on_result(const InputShaperResult& result) {
        result_received_ = true;
        captured_result_ = result;
    }

  protected:
    MoonrakerClientMock mock_client_;
    PrinterState state_;
    std::unique_ptr<MoonrakerAPI> api_;

    std::atomic<bool> result_received_{false};
    std::atomic<bool> error_received_{false};
    InputShaperResult captured_result_;
    std::string captured_error_;
};

namespace {
std::string last_script_containing(const MoonrakerClientMock& client, const std::string& needle) {
    const auto& history = client.gcode_script_history();
    for (auto it = history.rbegin(); it != history.rend(); ++it) {
        if (it->find(needle) != std::string::npos)
            return *it;
    }
    return {};
}
} // namespace

// start_resonance_test() Tests

TEST_CASE_METHOD(InputShaperTestFixture, "a full resonance run reports its progress and every fit",
                 "[calibration][input_shaper][sweep_preview]") {
    const char axis = GENERATE('X', 'Y');
    CAPTURE(axis);

    std::vector<float> console_hz;
    mock_client_.register_method_callback(
        "notify_gcode_response", "freq_progress_test", [&console_hz](const nlohmann::json& msg) {
            const auto line = msg["params"][0].get<std::string>();
            if (const auto hz = helix::calibration::parse_testing_frequency(line)) {
                console_hz.push_back(*hz);
            }
        });

    std::vector<std::pair<int, ShaperCalibrationPhase>> reports;
    std::vector<float> sweep_hz;
    api_->advanced().start_resonance_test(
        axis,
        [&](int percent, ShaperCalibrationPhase phase, float freq_hz) {
            reports.emplace_back(percent, phase);
            if (phase == ShaperCalibrationPhase::Sweeping) {
                sweep_hz.push_back(freq_hz);
            } else {
                CHECK(freq_hz == 0.0f);
            }
        },
        [&](const InputShaperResult& result) { on_result(result); },
        [&](const MoonrakerError& err) { FAIL("Error: " << err.message); });

    // Mock replies may play on lv_timers: advance the virtual clock until the callback runs
    for (int i = 0; i < 200 && !result_received_; ++i) {
        lv_tick_inc(100);
        lv_timer_handler_safe();
    }
    mock_client_.unregister_method_callback("notify_gcode_response", "freq_progress_test");
    REQUIRE(result_received_);

    CHECK(captured_result_.axis == axis);
    CHECK(captured_result_.is_valid());
    CHECK(captured_result_.shaper_type == "mzv");
    CHECK(captured_result_.shaper_freq == Catch::Approx(53.8f).margin(0.1f));
    CHECK(captured_result_.max_accel == Catch::Approx(4000.0f).margin(1.0f));
    CHECK(captured_result_.has_freq_data());
    CHECK_FALSE(captured_result_.chart_data_unavailable);
    CHECK(captured_result_.csv_path ==
          MoonrakerClientMock::shaper_csv_path(axis == 'X' ? 'x' : 'y'));

    struct Fit {
        const char* type;
        float frequency, vibrations, smoothing, max_accel;
    };
    const Fit fits[] = {{"zv", 59.0f, 5.2f, 0.045f, 13400.0f},
                        {"mzv", 53.8f, 1.6f, 0.130f, 4000.0f},
                        {"ei", 56.2f, 0.7f, 0.120f, 4600.0f},
                        {"2hump_ei", 71.8f, 0.0f, 0.076f, 8800.0f},
                        {"3hump_ei", 89.6f, 0.0f, 0.076f, 8800.0f}};
    REQUIRE(captured_result_.all_shapers.size() == std::size(fits));
    for (size_t i = 0; i < std::size(fits); ++i) {
        const ShaperOption& got = captured_result_.all_shapers[i];
        CAPTURE(fits[i].type);
        CHECK(got.type == fits[i].type);
        CHECK(got.frequency == Catch::Approx(fits[i].frequency).margin(0.1f));
        CHECK(got.vibrations == Catch::Approx(fits[i].vibrations).margin(0.1f));
        CHECK(got.smoothing == Catch::Approx(fits[i].smoothing).margin(0.01f));
        CHECK(got.max_accel == Catch::Approx(fits[i].max_accel).margin(1.0f));
    }

    // The sweep owns the whole bar: it rises from the bottom to 100.
    std::vector<int> sweep_percent;
    bool saw_analyzing = false;
    for (const auto& [percent, phase] : reports) {
        if (phase == ShaperCalibrationPhase::Sweeping) {
            sweep_percent.push_back(percent);
        }
        saw_analyzing = saw_analyzing || phase == ShaperCalibrationPhase::Analyzing;
    }
    CHECK(saw_analyzing);
    REQUIRE(sweep_percent.size() >= 20);
    CHECK(std::is_sorted(sweep_percent.begin(), sweep_percent.end()));
    CHECK(sweep_percent.front() < 10);
    CHECK(sweep_percent.back() == 100);
    CHECK(reports.back() == std::make_pair(100, ShaperCalibrationPhase::Complete));

    REQUIRE(console_hz.size() == 20);
    CHECK(console_hz.front() == 5.0f);
    CHECK(console_hz.back() == 135.0f);
    CHECK(sweep_hz == console_hz);
}

// set_input_shaper() Tests

TEST_CASE_METHOD(InputShaperTestFixture, "set_input_shaper sends the type and frequency per axis",
                 "[calibration][input_shaper]") {
    struct Row {
        char axis;
        const char* type;
        double freq;
        const char* sent;
    };
    // The frequency prints as %g.
    const Row rows[] = {
        {'X', "zv", 35.0, "SET_INPUT_SHAPER SHAPER_FREQ_X=35 SHAPER_TYPE_X=zv"},
        {'X', "mzv", 36.7, "SET_INPUT_SHAPER SHAPER_FREQ_X=36.7 SHAPER_TYPE_X=mzv"},
        {'X', "zvd", 35.0, "SET_INPUT_SHAPER SHAPER_FREQ_X=35 SHAPER_TYPE_X=zvd"},
        {'Y', "ei", 47.6, "SET_INPUT_SHAPER SHAPER_FREQ_Y=47.6 SHAPER_TYPE_Y=ei"},
        {'Y', "2hump_ei", 35.0, "SET_INPUT_SHAPER SHAPER_FREQ_Y=35 SHAPER_TYPE_Y=2hump_ei"},
        {'Y', "3hump_ei", 1234567.0,
         "SET_INPUT_SHAPER SHAPER_FREQ_Y=1.23457e+06 SHAPER_TYPE_Y=3hump_ei"},
    };
    for (const Row& row : rows) {
        CAPTURE(row.axis, row.type);
        mock_client_.clear_gcode_script_history();
        bool success = false;
        api_->advanced().set_input_shaper(
            row.axis, row.type, row.freq, [&]() { success = true; },
            [&](const MoonrakerError& err) { FAIL(err.message); });
        CHECK(success);
        CHECK(last_script_containing(mock_client_, "SET_INPUT_SHAPER") == row.sent);
    }
}

// measure_axes_noise() Tests

TEST_CASE_METHOD(InputShaperTestFixture, "measure_axes_noise handles no accelerometer error",
                 "[calibration][input_shaper]") {
    // When no ADXL is configured, MEASURE_AXES_NOISE should fail
    // This test requires the mock to be configured to simulate missing accelerometer;
    // it checks that the error callback path exists.

    // Configure mock to simulate no accelerometer (implementation detail)
    mock_client_.set_accelerometer_available(false);

    std::atomic<bool> error_called{false};
    std::string captured_error;

    api_->advanced().measure_axes_noise(
        [&](float) { FAIL("Success callback should not be called when accelerometer missing"); },
        [&](const MoonrakerError& err) {
            error_called = true;
            captured_error = err.message;
        });

    // Mock replies may play on lv_timers: advance the virtual clock until the callback runs
    for (int i = 0; i < 200 && !error_called; ++i) {
        lv_tick_inc(100);
        lv_timer_handler_safe();
    }

    REQUIRE(error_called);
    // Error message should mention accelerometer/ADXL
    CHECK((captured_error.find("accelerometer") != std::string::npos ||
           captured_error.find("ADXL") != std::string::npos ||
           captured_error.find("adxl") != std::string::npos));
}

// get_input_shaper_config() Tests

TEST_CASE_METHOD(InputShaperTestFixture, "get_input_shaper_config returns current settings",
                 "[calibration][input_shaper]") {
    // get_input_shaper_config() queries the current input shaper configuration
    // from printer state (via Moonraker's printer.objects.query)

    std::atomic<bool> complete_called{false};
    InputShaperConfig captured_config;

    api_->advanced().get_input_shaper_config(
        [&](const InputShaperConfig& config) {
            captured_config = config;
            complete_called = true;
        },
        [&](const MoonrakerError& err) {
            FAIL("Error callback should not be called: " << err.message);
        });

    // Mock replies may play on lv_timers: advance the virtual clock until the callback runs
    for (int i = 0; i < 200 && !complete_called; ++i) {
        lv_tick_inc(100);
        lv_timer_handler_safe();
    }

    REQUIRE(complete_called);

    // Mock returns config from configfile.config.input_shaper (string values)
    // Expected: mzv@36.7Hz for X, ei@47.6Hz for Y
    REQUIRE(captured_config.is_configured);
    CHECK(captured_config.shaper_type_x == "mzv");
    CHECK(captured_config.shaper_freq_x == Catch::Approx(36.7f).margin(0.1f));
    CHECK(captured_config.shaper_type_y == "ei");
    CHECK(captured_config.shaper_freq_y == Catch::Approx(47.6f).margin(0.1f));
}

// Sweep range + phase reporting
//
// These feed the collector G-code lines directly, with no LVGL pump, so the mock's
// scripted transcript stays out of the way.

namespace {

/// Drives one resonance run and records every (percent, phase) pair.
struct ProgressRecorder {
    std::vector<std::pair<int, ShaperCalibrationPhase>> samples;

    [[nodiscard]] helix::ShaperProgressCallback callback() {
        return [this](int percent, ShaperCalibrationPhase phase, float) {
            samples.emplace_back(percent, phase);
        };
    }

    [[nodiscard]] bool empty() const {
        return samples.empty();
    }

    [[nodiscard]] int last_percent() const {
        return samples.back().first;
    }

    [[nodiscard]] ShaperCalibrationPhase last_phase() const {
        return samples.back().second;
    }

    [[nodiscard]] bool any_phase(ShaperCalibrationPhase phase) const {
        return std::any_of(samples.begin(), samples.end(),
                           [phase](const auto& s) { return s.second == phase; });
    }
};

} // namespace

TEST_CASE_METHOD(InputShaperTestFixture, "sweep progress follows the range read from the printer",
                 "[calibration][input_shaper][sweep_range]") {
    // Not the 5-135 default: 60 Hz is barely three quarters of the way through.
    mock_client_.impl().set_resonance_sweep_range(5.0, 80.0);

    ProgressRecorder progress;
    api_->advanced().start_resonance_test(
        'X', progress.callback(), [](const InputShaperResult&) {}, [](const MoonrakerError&) {});

    // Klipper stops one step short of max_freq, so 79 Hz is the last line of the sweep
    // and the ceiling itself ends the phase. 90 Hz contradicts the range and is dropped:
    // the label must not flip back from "analyzing" to "measuring".
    for (int hz : {5, 60, 70, 79, 90}) {
        mock_client_.dispatch_gcode_response("Testing frequency " + std::to_string(hz) + " Hz");
    }

    REQUIRE(progress.samples.size() == 5);
    CHECK(progress.samples[0] == std::make_pair(0, ShaperCalibrationPhase::Sweeping));
    CHECK(progress.samples[1].first > 65);
    CHECK(progress.samples[1].first < 80);
    CHECK(progress.samples[2].first > 80);
    CHECK(progress.samples[2].first < 95);
    CHECK(progress.samples[3].first > 95);
    CHECK(progress.samples[3].second == ShaperCalibrationPhase::Sweeping);
    // The analysis percent means nothing; the phase is the signal.
    CHECK(progress.samples[4] == std::make_pair(0, ShaperCalibrationPhase::Analyzing));
}

TEST_CASE_METHOD(InputShaperTestFixture, "the first sign of analysis ends the sweep, once",
                 "[calibration][input_shaper][sweep_range]") {
    constexpr const char* kWait = "Wait for calculations..";
    struct Row {
        const char* first;
        const char* later; ///< Lines after the phase change that must report nothing
    };
    const Row rows[] = {
        // What Klipper and Kalico print.
        {"Calculating the best input shaper parameters for x axis", kWait},
        // Some forks' older wording, repeated as a heartbeat (Creality's K1C).
        {kWait, kWait},
        // A fit line, when a fork reworded or dropped the marker.
        {"Fitted shaper 'zv' frequency = 46.4 Hz (vibrations = 30.2%, smoothing ~= 0.077)",
         "Fitted shaper 'mzv' frequency = 53.8 Hz (vibrations = 12.4%, smoothing ~= 0.130)"},
    };
    const Row& row = rows[GENERATE(0, 1, 2)];
    CAPTURE(row.first);

    ProgressRecorder progress;
    api_->advanced().start_resonance_test(
        'X', progress.callback(), [](const InputShaperResult&) {}, [](const MoonrakerError&) {});

    mock_client_.dispatch_gcode_response("Testing frequency 40 Hz");
    REQUIRE(progress.last_phase() == ShaperCalibrationPhase::Sweeping);
    mock_client_.dispatch_gcode_response(row.first);
    REQUIRE(progress.samples.size() == 2);
    CHECK(progress.samples[1] == std::make_pair(0, ShaperCalibrationPhase::Analyzing));

    LogCapture log;
    for (int i = 0; i < 5; ++i) {
        mock_client_.dispatch_gcode_response(row.later);
    }
    CHECK(progress.samples.size() == 2);
    // Each repeat still stamps the activity watchdog, so there is no gap warning.
    CHECK(log.count_containing("gap in SHAPER_CALIBRATE output") == 0);
}

TEST_CASE_METHOD(InputShaperTestFixture, "completion reports the complete phase at 100 percent",
                 "[calibration][input_shaper][sweep_range]") {
    ProgressRecorder progress;
    std::atomic<bool> complete_called{false};
    api_->advanced().start_resonance_test(
        'X', progress.callback(), [&](const InputShaperResult&) { complete_called = true; },
        [](const MoonrakerError&) {});

    mock_client_.dispatch_gcode_response("Testing frequency 40 Hz");
    mock_client_.dispatch_gcode_response("Calculating the best input shaper parameters for x axis");
    mock_client_.dispatch_gcode_response(
        "Recommended shaper_type_x = mzv, shaper_freq_x = 36.7 Hz");
    mock_client_.dispatch_gcode_response(
        "Shaper calibration data written to /tmp/calibration_data_x_nonexistent.csv file");

    REQUIRE(complete_called);
    CHECK(progress.last_percent() == 100);
    CHECK(progress.last_phase() == ShaperCalibrationPhase::Complete);
}

TEST_CASE_METHOD(InputShaperTestFixture,
                 "an impossible configured range uses the defaults and never ends the sweep early",
                 "[calibration][input_shaper][sweep_range]") {
    // max_freq below min_freq would divide by a negative range.
    mock_client_.impl().set_resonance_sweep_range(120.0, 20.0);

    ProgressRecorder progress;
    api_->advanced().start_resonance_test(
        'X', progress.callback(), [](const InputShaperResult&) {}, [](const MoonrakerError&) {});

    for (int hz : {70, 134, 150, 180}) {
        mock_client_.dispatch_gcode_response("Testing frequency " + std::to_string(hz) + " Hz");
    }

    REQUIRE(progress.samples.size() == 4);
    // The defaults are 5-135 Hz, so 70 Hz is mid-sweep.
    CHECK(progress.samples[0].first > 30);
    CHECK(progress.samples[0].first < 70);
    // A guessed ceiling is no end of sweep: overshooting it sits at 100, still measuring.
    CHECK_FALSE(progress.any_phase(ShaperCalibrationPhase::Analyzing));
    CHECK(progress.last_percent() == 100);
}

// Exact G-code bytes: machine limits print as %.1f

TEST_CASE_METHOD(InputShaperTestFixture, "set_machine_limits writes each limit with one decimal",
                 "[calibration][input_shaper]") {
    mock_client_.clear_gcode_script_history();
    MachineLimits limits;
    limits.max_velocity = 300;
    limits.max_accel = 3000.04;
    limits.max_accel_to_decel = 1500.96;
    limits.square_corner_velocity = 5.25;
    api_->advanced().set_machine_limits(limits, []() {}, [](const MoonrakerError&) {});

    CHECK(last_script_containing(mock_client_, "SET_VELOCITY_LIMIT") ==
          "SET_VELOCITY_LIMIT VELOCITY=300.0 ACCEL=3000.0 ACCEL_TO_DECEL=1501.0 "
          "SQUARE_CORNER_VELOCITY=5.2");
}

TEST_CASE_METHOD(InputShaperTestFixture,
                 "the shaper config answers with the live-applied one until Klipper restarts",
                 "[input_shaper][live]") {
    auto& calibration = get_printer_state().calibration_state();
    InputShaperConfig applied;
    applied.is_configured = true;
    applied.shaper_type_x = "ei";
    applied.shaper_freq_x = 52.5f;
    calibration.note_input_shaper_applied(applied);

    InputShaperConfig answered;
    bool answered_ok = false;
    api_->advanced().get_input_shaper_config(
        [&](const InputShaperConfig& config) {
            answered = config;
            answered_ok = true;
        },
        [](const MoonrakerError&) {});
    REQUIRE(answered_ok);
    CHECK(answered.shaper_type_x == "ei");
    CHECK(answered.shaper_freq_x == Catch::Approx(52.5f));

    // A restart reloads the file, which is then the truth again.
    calibration.reset_klippy_volatile();
    CHECK_FALSE(calibration.applied_input_shaper().has_value());
}
