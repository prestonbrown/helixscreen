// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @brief BeltTensionCalibrator over the mock client: one path's sweep and the settling laps
 */

#include "../../include/accel_sensor_manager.h"
#include "../../include/belt_capture.h"
#include "../../include/belt_settle.h"
#include "../../include/belt_tension_calibrator.h"
#include "../../include/belt_tension_types.h"
#include "../../include/mock_persona.h"
#include "../../include/moonraker_advanced_api.h"
#include "../../include/moonraker_api.h"
#include "../../include/moonraker_client_mock.h"
#include "../../include/printer_discovery.h"
#include "../../include/printer_state.h"
#include "../../lvgl/lvgl.h"
#include "../lvgl_test_fixture.h"
#include "../test_helpers/mock_kinematics_env.h"
#include "../test_helpers/printer_state_test_access.h"
#include "../test_helpers/sample_checks.h"
#include "../ui_test_utils.h"
#include "app_globals.h"
#include "core/file_io.h"
#include "core/update_queue.h"
#include "mock/moonraker_client_mock_impl.h"
#include "printer_motion_state.h"
#include "shaper_csv_parser.h"

#include <array>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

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

// BeltCaptureWriter records pluck captures in the format of tests/fixtures/belt_plucks/,
// so a capture drops straight in as a fixture.

namespace fs = std::filesystem;

namespace {

/// Two samples with binary-exact fractions (halves and quarters), so %.6f/
/// %.4f formatting has no rounding ambiguity to reason about - the point of
/// these tests is the format, not floating-point printing edge cases.
std::vector<AccelSample> two_exact_samples() {
    return {
        {0.0f, 100.5f, -50.25f, 9800.125f},
        {0.5f, 101.0f, -49.75f, 9799.875f},
    };
}

} // namespace

TEST_CASE("render_capture writes the exact three-comment-line format",
          "[belt_tension][belt_capture]") {
    CaptureVerdict v;
    v.accepted = true;
    v.reject = PluckReject::NONE;
    v.tone_db = 17.34f;
    v.twice_db = 15.06f;
    v.estimate_hz = 86.03f;
    v.median_hz = 85.5f;

    const std::string text =
        render_capture(two_exact_samples(), 3091.2f, CaptureBufferKind::RINGDOWN, v, 110.0f);

    const std::string expected =
        "# HelixScreen belt pluck capture - ring-down, 110 Hz target\n"
        "# toolhead accelerometer, the window read past the strike\n"
        "# sample_rate_hz=3091.2 verdict=ACCEPTED tone_db=17.3 twice_db=15.1 "
        "estimate_hz=86.0 median_hz=85.5\n"
        "#time,accel_x,accel_y,accel_z\n"
        "0.000000,100.5000,-50.2500,9800.1250\n"
        "0.500000,101.0000,-49.7500,9799.8750\n";

    CHECK(text == expected);
}

TEST_CASE("a real fixture survives render_capture unchanged",
          "[belt_tension][belt_capture][golden]") {
    std::ifstream in("tests/fixtures/belt_plucks/a_belt_86hz_3.csv");
    REQUIRE(in.good());
    std::stringstream ss;
    ss << in.rdbuf();
    const std::string original_text = ss.str();

    const auto original_samples = parse_accel_csv(original_text);
    REQUIRE(original_samples.size() == 1545);
    const float rate = parse_capture_sample_rate(original_text);
    CHECK(rate == Catch::Approx(3091.2f));

    CaptureVerdict v;
    v.accepted = true;

    const std::string rendered =
        render_capture(original_samples, rate, CaptureBufferKind::RINGDOWN, v, 110.0f);
    const auto round_tripped = parse_accel_csv(rendered);

    REQUIRE(round_tripped.size() == original_samples.size());
    helix::test::SampleChecks samples;
    for (size_t i = 0; i < original_samples.size(); ++i) {
        SAMPLE_CHECK(samples, round_tripped[i].time == original_samples[i].time, i);
        SAMPLE_CHECK(samples, round_tripped[i].x == original_samples[i].x, i);
        SAMPLE_CHECK(samples, round_tripped[i].y == original_samples[i].y, i);
        SAMPLE_CHECK(samples, round_tripped[i].z == original_samples[i].z, i);
    }
    samples.done(original_samples.size() * 4);
}

namespace {

/// RAII temp directory.
class TempDirFixture {
  public:
    TempDirFixture() {
        dir_ = fs::temp_directory_path() /
               ("helix_belt_capture_test_" +
                std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
        fs::create_directories(dir_);
    }
    ~TempDirFixture() {
        std::error_code ec;
        fs::remove_all(dir_, ec);
    }
    [[nodiscard]] const fs::path& dir() const {
        return dir_;
    }

  private:
    fs::path dir_;
};

size_t count_files(const fs::path& dir) {
    size_t n = 0;
    for (const auto& entry : fs::directory_iterator(dir)) {
        (void)entry;
        ++n;
    }
    return n;
}

} // namespace

TEST_CASE("BeltCaptureWriter creates its directory and writes event, ring-down and quiet files",
          "[belt_tension][belt_capture]") {
    TempDirFixture tmp;
    const fs::path dir = tmp.dir() / "does" / "not" / "exist";
    BeltCaptureWriter writer(dir.string(), 110.0f);
    REQUIRE(writer.enabled());
    REQUIRE(fs::exists(dir));

    const auto event = two_exact_samples();
    const std::vector<AccelSample> ringdown = {{1.0f, 5.0f, 6.0f, 7.0f}};
    CaptureVerdict v;
    v.accepted = true;
    v.estimate_hz = 86.0f;
    writer.write_event(event, &ringdown, 3091.2f, v);
    writer.write_quiet(two_exact_samples(), 3200.0f);
    REQUIRE(count_files(dir) == 3);

    auto content_of = [&dir](const char* part) {
        for (const auto& entry : fs::directory_iterator(dir)) {
            if (entry.path().filename().string().find(part) != std::string::npos) {
                return helix::text_io::read_file(entry.path()).value_or("");
            }
        }
        return std::string();
    };
    const std::string event_text = content_of("_event.csv");
    const std::string ringdown_text = content_of("_ringdown.csv");
    const std::string quiet_text = content_of("quiet_0001");

    // Each file holds its own buffer and says which it is.
    const auto parsed_event = parse_accel_csv(event_text);
    const auto parsed_ringdown = parse_accel_csv(ringdown_text);
    REQUIRE(parsed_event.size() == event.size());
    REQUIRE(parsed_ringdown.size() == ringdown.size());
    CHECK(parsed_event[0].x == event[0].x);
    CHECK(parsed_ringdown[0].x == ringdown[0].x);
    CHECK(event_text.find("capture - event") != std::string::npos);
    CHECK(ringdown_text.find("ring-down") != std::string::npos);

    CHECK(parse_accel_csv(quiet_text).size() == 2);
    CHECK(quiet_text.find("verdict=") == std::string::npos);
}

namespace {

/// Resolve tests/fixtures/ from __FILE__ so the test does not depend on cwd.
std::string fixture_dir() {
    std::string src = __FILE__;
    auto pos = src.rfind("/tests/unit/");
    if (pos != std::string::npos) {
        return src.substr(0, pos) + "/tests/fixtures/";
    }
    return "tests/fixtures/";
}

/// Real captures, one file per diagonal, named by axis: Path A is 1,-1 and
/// Path B is 1,1. Klipper writes bins every ~1.5 Hz well past the sweep
/// ceiling, and the two files' %.1f bins sit slightly off each other's grid:
/// the shape the band limit and interpolation exist for.
BeltCurve load_fixture(const std::string& name) {
    const std::string path = fixture_dir() + "belt_sweeps/" + name;
    auto data = parse_resonance_csv(path);
    INFO("fixture missing or unparsable: " << path);
    REQUIRE(data.error == ResonanceCsvError::NONE);
    REQUIRE_FALSE(data.curve.empty());
    return data.curve;
}

/// Compare a printer's captured pair over its own sweep band.
BeltComparison compare_fixture(const std::string& printer, float lo, float hi) {
    return compare_belt_paths(load_fixture(printer + "_axis_1_-1.csv"),
                              load_fixture(printer + "_axis_1_1.csv"), lo, hi);
}

BeltPeak peak(float hz, float amp) {
    return BeltPeak{hz, amp};
}

} // namespace

// Expected values below were computed independently from the CSVs with numpy (np.interp
// onto the 1,-1 grid, np.corrcoef), each over the printer's own [resonance_tester] band.
TEST_CASE("real captures: similarity, verdict and main pair", "[belt][compare][1737]") {
    using Verdict = BeltVerdict;
    struct Row {
        const char* fixture;
        float lo, hi, similarity;
        std::optional<Verdict> verdict;
        float pair_a, pair_b; // 0: not pinned
    };
    const Row rows[] = {
        // Uneven belts: the gantry is due for re-racking.
        {"voron24_kalico", 5, 135, 48.3f, Verdict::ADJUST, 36.3f, 34.8f},
        {"k1c", 5, 133.333f, 98.9f, Verdict::MATCHED, 58.7f, 58.6f},
        {"ad5m", 5, 100, 97.4f, Verdict::MATCHED, 46.9f, 46.9f},
        {"k2plus", 20, 120, 92.2f, Verdict::MATCHED, 0, 0},
        {"ad5x", 20, 80, 99.5f, Verdict::MATCHED, 54.2f, 54.2f},
        {"u1", 5, 100, 81.7f, Verdict::CLOSE, 49.9f, 46.8f},
        // Later full sweeps of the Voron above. None reads Good (#1737), and 72.9 sits
        // 0.2 under the Fair line, so only the scores are pinned.
        {"voron24_settled", 5, 135, 35.0f, std::nullopt, 0, 0},
        {"voron24_settled_repeat", 5, 135, 24.6f, std::nullopt, 0, 0},
        {"voron24_turn1", 5, 135, 72.9f, std::nullopt, 0, 0},
        {"voron24_turn2", 5, 135, 56.8f, std::nullopt, 0, 0},
    };
    for (const Row& row : rows) {
        INFO(row.fixture);
        const auto cmp = compare_fixture(row.fixture, row.lo, row.hi);
        REQUIRE(cmp.valid);
        CHECK(cmp.similarity_percent == Catch::Approx(row.similarity).margin(1.0f));
        if (row.verdict) {
            CHECK(cmp.verdict == *row.verdict);
        }
        if (row.pair_a > 0) {
            REQUIRE_FALSE(cmp.peaks.pairs.empty());
            CHECK(cmp.peaks.pairs.front().a.freq_hz == Catch::Approx(row.pair_a).margin(0.1f));
            CHECK(cmp.peaks.pairs.front().b.freq_hz == Catch::Approx(row.pair_b).margin(0.1f));
        }
    }
}

// pair_belt_peaks()

TEST_CASE("greedy pairing takes the globally closest pair first", "[belt][compare][pair]") {
    // Both a=10 (7 Hz) and a=15 (2 Hz) are within the threshold of b=17;
    // pairing in list order would take a=10 and strand a=15.
    const auto r = pair_belt_peaks({peak(10.0f, 1.0f), peak(15.0f, 1.0f)}, {peak(17.0f, 1.0f)});
    REQUIRE(r.pairs.size() == 1);
    CHECK(r.pairs[0].a.freq_hz == Catch::Approx(15.0f));
    CHECK(r.pairs[0].b.freq_hz == Catch::Approx(17.0f));
    REQUIRE(r.unpaired_a.size() == 1);
    CHECK(r.unpaired_a[0].freq_hz == Catch::Approx(10.0f));
}

TEST_CASE("threshold is median + 1.5 * IQR when under the cap", "[belt][compare][pair]") {
    // All |fa - fb|: 0.4, 0.4, 0.6, 0.6, 1.6, 1.6 (sorted). Linear-interpolation
    // percentiles between closest ranks (numpy's default): p25 = 0.45,
    // median = 0.6, p75 = 1.35 -> threshold = 0.6 + 1.5 * 0.9 = 1.95.
    // The cap does not bind.
    const std::vector<BeltPeak> a{peak(10.0f, 1.0f), peak(11.0f, 1.0f), peak(12.0f, 1.0f)};
    const std::vector<BeltPeak> b{peak(10.4f, 1.0f), peak(11.6f, 1.0f)};
    const auto r = pair_belt_peaks(a, b);

    CHECK(r.threshold_hz == Catch::Approx(1.95f).margin(0.005f));
    REQUIRE(r.pairs.size() == 2);
    // Both 0.4 Hz distances tie; lower a index wins first.
    CHECK(r.pairs[0].a.freq_hz == Catch::Approx(10.0f));
    CHECK(r.pairs[0].b.freq_hz == Catch::Approx(10.4f));
    CHECK(r.pairs[1].a.freq_hz == Catch::Approx(12.0f));
    CHECK(r.pairs[1].b.freq_hz == Catch::Approx(11.6f));
    REQUIRE(r.unpaired_a.size() == 1);
    CHECK(r.unpaired_a[0].freq_hz == Catch::Approx(11.0f));
}

// MoonrakerAdvancedAPI::detect_belt_hardware. Accelerometers have no get_status(), so
// discovery seeds AccelSensorManager from the configfile sections (#1262).

namespace {

// Seeds AccelSensorManager from a configfile.config payload, the way discovery
// does: the config keys are classified by PrinterDiscovery, then the manager
// discovers from it.
//
// Draining on both sides keeps a callback some earlier test queued from
// repopulating the singleton on OUR drain, after the seed.
void seed_accel_manager(const nlohmann::json& config) {
    helix::ui::UpdateQueue::instance().drain();
    helix::PrinterDiscovery hw;
    hw.parse_config_keys(config);
    helix::sensors::AccelSensorManager::instance().discover(hw);
    helix::ui::UpdateQueue::instance().drain();
}

/// Points HELIX_MOCK_KINEMATICS at `value` for the scope and restores whatever
/// was there before; see tests/test_helpers/mock_kinematics_env.h.
using MockKinematicsGuard = helix_test::MockKinematicsEnv;

/// Runs detect_belt_hardware against a mock whose configfile reports
/// HELIX_MOCK_KINEMATICS and returns the hardware it detected.
helix::calibration::BeltTensionHardware detect_with_kinematics(const char* kinematics) {
    MockKinematicsGuard env(kinematics);
    PrinterState state;
    state.init_subjects(false);
    MoonrakerClientMock client(MoonrakerClientMock::PrinterType::GENERIC_COREXY);
    MoonrakerAPI api(client, state);
    MoonrakerAdvancedAPI advanced(client, api);

    bool completed = false;
    helix::calibration::BeltTensionHardware detected;
    advanced.detect_belt_hardware(
        [&](const helix::calibration::BeltTensionHardware& hw) {
            completed = true;
            detected = hw;
        },
        [&](const MoonrakerError&) {});
    REQUIRE(completed);
    return detected;
}

} // namespace

TEST_CASE("detect_belt_hardware reads has_adxl from the accelerometer sections",
          "[belt_tension][detect]") {
    LVGLTestFixture fixture;
    PrinterState state;
    state.init_subjects(false);
    struct Row {
        const char* section;
        bool has_adxl;
    };
    const Row rows[] = {
        {"adxl345", true}, {"adxl345 hotend", true}, {"lis2dw", true}, {"printer", false}};
    for (const Row& row : rows) {
        INFO(row.section);
        nlohmann::json config;
        config[row.section] = nlohmann::json::object();
        seed_accel_manager(config);

        MoonrakerClientMock client(MoonrakerClientMock::PrinterType::GENERIC_COREXY);
        MoonrakerAPI api(client, state);
        MoonrakerAdvancedAPI advanced(client, api);
        bool completed = false;
        helix::calibration::BeltTensionHardware detected;
        advanced.detect_belt_hardware(
            [&](const helix::calibration::BeltTensionHardware& hw) {
                completed = true;
                detected = hw;
            },
            [&](const MoonrakerError&) {});
        REQUIRE(completed);
        CHECK(detected.has_adxl == row.has_adxl);
    }
}

// COREXY only where the two diagonals are the two belt paths (#1721).
TEST_CASE("detect_belt_hardware classifies kinematics", "[belt][detect]") {
    using Type = helix::calibration::KinematicsType;
    struct Row {
        const char* kinematics;
        Type type;
    };
    const Row rows[] = {
        {"corexz", Type::UNKNOWN},        {"limited_corexy", Type::COREXY},
        {"hybrid_corexy", Type::UNKNOWN}, {"delta", Type::UNKNOWN},
        {"cartesian", Type::CARTESIAN},   {"limited_cartesian", Type::CARTESIAN},
    };
    for (const Row& row : rows) {
        INFO(row.kinematics);
        const auto detected = detect_with_kinematics(row.kinematics);
        CHECK(detected.kinematics == row.type);
        CHECK(detected.kinematics_name == row.kinematics);
    }
}
