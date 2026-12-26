// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_panel_calibration_pid.h"

#include "../../include/klipper_config_editor.h"
#include "../../include/ui_panel_calibration_pid.h"
#include "../lvgl_test_fixture.h"
#include "../ui_test_utils.h"
#include "core/update_queue.h"
#include "klipper_config_editor.h"
#include "lvgl/lvgl.h"
#include "moonraker_advanced_api.h"
#include "moonraker_api.h"
#include "moonraker_client_mock.h"
#include "printer_state.h"

#include <atomic>
#include <cstdlib>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using helix::system::ConfigEdit;
using helix::system::KlipperConfigEditor;
using namespace helix;

using ControlType = PIDCalibrationPanel::ControlType;
using CalibMethod = PIDCalibrationPanel::CalibMethod;

namespace {

/// The value a SET_VALUE/ADD_KEY edit assigns to `key`, or "" when absent.
std::string value_of(const std::vector<ConfigEdit>& edits, const std::string& key) {
    for (const auto& e : edits) {
        if (e.type != ConfigEdit::Type::REMOVE_KEY && e.key == key)
            return e.value;
    }
    return "";
}

} // namespace

// build_control_migration_edits()

TEST_CASE("Migrating to MPC names the part fan unless the section names a fan", "[mpc_migration]") {
    KlipperConfigEditor editor;
    const auto edits =
        PIDCalibrationPanel::build_control_migration_edits(CalibMethod::MPC, 50, "fan");

    auto added = editor.apply_edits("[extruder]\nstep_pin: PA1\n", "extruder", edits);
    REQUIRE(added.has_value());
    CHECK(added->find("\ncooling_fan: fan") != std::string::npos);

    // Kalico reads any fan object; a user's own choice is not ours to replace.
    auto kept =
        editor.apply_edits("[extruder]\ncooling_fan: fan_generic nozzle\n", "extruder", edits);
    REQUIRE(kept.has_value());
    CHECK(kept->find("cooling_fan: fan_generic nozzle") != std::string::npos);
    CHECK(kept->find("cooling_fan: fan\n") == std::string::npos);

    CHECK(value_of(PIDCalibrationPanel::build_control_migration_edits(CalibMethod::MPC, 50),
                   "cooling_fan")
              .empty());
    CHECK(value_of(PIDCalibrationPanel::build_control_migration_edits(CalibMethod::PID, 50, "fan"),
                   "cooling_fan")
              .empty());
}

// cooling_fan offer for heaters already on MPC

TEST_CASE("The cooling_fan edit adds the fan and touches nothing else", "[mpc_migration]") {
    KlipperConfigEditor editor;
    const auto edits = PIDCalibrationPanel::build_cooling_fan_edits("fan_generic part");
    REQUIRE(edits.size() == 1);

    const auto added =
        editor.apply_edits("[extruder]\ncontrol: mpc\nheater_power: 50\n", "extruder", edits);
    REQUIRE(added);
    CHECK(added->find("\ncooling_fan: fan_generic part") != std::string::npos);
    CHECK(added->find("control: mpc") != std::string::npos);
    CHECK(added->find("heater_power: 50") != std::string::npos);

    const auto kept = editor.apply_edits("[extruder]\ncooling_fan: fan\n", "extruder", edits);
    REQUIRE(kept);
    CHECK(kept->find("cooling_fan: fan\n") != std::string::npos);
    CHECK(kept->find("fan_generic part") == std::string::npos);

    CHECK(PIDCalibrationPanel::build_cooling_fan_edits("").empty());
}

TEST_CASE("A heater card names the switch only when the config changes",
          "[mpc_migration][pid_intro]") {
    using P = PIDCalibrationPanel;
    using N = P::HeaterNote;
    CHECK(P::heater_note(ControlType::PID, CalibMethod::MPC) == N::SwitchesToMpc);
    CHECK(P::heater_note(ControlType::MPC, CalibMethod::PID) == N::SwitchesToPid);
    CHECK(P::heater_note(ControlType::PID, CalibMethod::PID) == N::StaysPid);
    CHECK(P::heater_note(ControlType::MPC, CalibMethod::MPC) == N::StaysMpc);
    // An unread config is never promised a rewrite.
    CHECK(P::heater_note(ControlType::UNKNOWN, CalibMethod::MPC) == N::StaysMpc);
}

TEST_CASE("Measuring the part fan lengthens an MPC nozzle run only", "[mpc_migration][pid_intro]") {
    using helix::calibration::heater_calibration_seconds;
    using helix::calibration::HeaterPricing;
    HeaterPricing nozzle;
    nozzle.climb_rate = 0.25f;
    nozzle.mpc = true;
    HeaterPricing with_fan = nozzle;
    with_fan.measure_fan = true;
    CHECK(heater_calibration_seconds(with_fan) > heater_calibration_seconds(nozzle));

    nozzle.mpc = with_fan.mpc = false;
    CHECK(heater_calibration_seconds(with_fan) == heater_calibration_seconds(nozzle));

    HeaterPricing bed;
    bed.bed = bed.mpc = true;
    HeaterPricing bed_fan = bed;
    bed_fan.measure_fan = true;
    CHECK(heater_calibration_seconds(bed_fan) == heater_calibration_seconds(bed));
}

using MPCResult = MoonrakerAdvancedAPI::MPCResult;

// Test Fixture

class MPCCalibrateTestFixture : public LVGLTestFixture {
  public:
    MPCCalibrateTestFixture() : mock_client_(MoonrakerClientMock::PrinterType::VORON_24) {
        state_.init_subjects(false);
        // execute_gcode() halted gate would otherwise reject every command.
        state_.set_klippy_state_sync(helix::KlippyState::READY);
        api_ = std::make_unique<MoonrakerAPI>(mock_client_, state_);
    }
    ~MPCCalibrateTestFixture() {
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
    MPCResult captured_result_;

    std::vector<int> progress_phases_;
    std::vector<int> progress_totals_;
    std::vector<std::string> progress_descriptions_;
};

// Kalico sends the result as one respond_info: one message of "// " lines. The fan
// list is empty without a cooling_fan, and its %.6g can print exponents.
TEST_CASE_METHOD(MPCCalibrateTestFixture,
                 "MPC calibrate collector parses Kalico's single multi-line result message",
                 "[mpc_collector]") {
    const auto [fan_breakpoints, fan_list, expected] =
        GENERATE(table<int, std::string, std::string>({
            {0, "0.0892993", "0.0892993"},
            {7, "0.0892993, 0.0940654, 0.114036", "0.0892993, 0.0940654, 0.114036"},
            {3, "", ""},
            {3, "0.0892993, 1e-05, 2.5e+01", "0.0892993, 1e-05, 2.5e+01"},
        }));
    api_->advanced().start_mpc_calibrate(
        "extruder", 220, fan_breakpoints,
        [this](const MPCResult& result) {
            captured_result_ = result;
            result_received_.store(true);
        },
        [this](const MoonrakerError&) { error_received_.store(true); });

    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    mock_client_.dispatch_gcode_response("// Finished MPC calibration of heater 'extruder'\n"
                                         "// Measured:\n"
                                         "// block_heat_capacity=17.9784 [J/K]\n"
                                         "// sensor_responsiveness=0.0971234 [K/s/K]\n"
                                         "// ambient_transfer=0.0892993 [W/K]\n"
                                         "// fan_ambient_transfer=" +
                                         fan_list + " [W/K]");
    std::this_thread::sleep_for(std::chrono::milliseconds(50));

    REQUIRE(result_received_.load());
    REQUIRE_FALSE(error_received_.load());
    CHECK(captured_result_.block_heat_capacity == Catch::Approx(17.9784f).margin(0.0001f));
    CHECK(captured_result_.sensor_responsiveness == Catch::Approx(0.0971234f).margin(0.00001f));
    CHECK(captured_result_.ambient_transfer == Catch::Approx(0.0892993f).margin(0.00001f));
    CHECK(captured_result_.fan_ambient_transfer == (fan_breakpoints > 0 ? expected : ""));
}

TEST_CASE_METHOD(MPCCalibrateTestFixture, "MPC calibrate collector reports progress phases",
                 "[mpc_collector]") {
    api_->advanced().start_mpc_calibrate(
        "extruder", 200, 3,
        [this](const MPCResult& result) {
            captured_result_ = result;
            result_received_.store(true);
        },
        [this](const MoonrakerError&) { error_received_.store(true); },
        [this](int phase, int total, const std::string& desc) {
            progress_phases_.push_back(phase);
            progress_totals_.push_back(total);
            progress_descriptions_.push_back(desc);
        });

    mock_client_.dispatch_gcode_response("Waiting for heater to settle");
    mock_client_.dispatch_gcode_response("Performing heatup test");
    mock_client_.dispatch_gcode_response("measuring power usage with 50% fan");
    mock_client_.dispatch_gcode_response("measuring power usage with 100% fan");

    REQUIRE(progress_phases_.size() == 4);
    REQUIRE(progress_phases_[0] == 1);
    REQUIRE(progress_phases_[1] == 2);
    REQUIRE(progress_phases_[2] == 4);
    REQUIRE(progress_phases_[3] == 4);
    REQUIRE(progress_descriptions_[0] == "Waiting for heater to settle");
    REQUIRE(progress_descriptions_[1] == "Performing heatup test");
    REQUIRE(progress_descriptions_[2].find("50%") != std::string::npos);
    REQUIRE(progress_descriptions_[3].find("100%") != std::string::npos);

    // Complete the collector to avoid dangling callback in mock client destruction
    mock_client_.dispatch_gcode_response(
        "Finished MPC calibration\nblock_heat_capacity=18 [J/K]\n"
        "sensor_responsiveness=0.1 [K/s/K]\nambient_transfer=0.05 [W/K]");
}

TEST_CASE_METHOD(MPCCalibrateTestFixture,
                 "MPC calibrate collector answers once, and only for lines of its own",
                 "[mpc_collector]") {
    const std::string done = "Finished MPC calibration\nblock_heat_capacity=18 [J/K]\n"
                             "sensor_responsiveness=0.1 [K/s/K]\nambient_transfer=0.05 [W/K]";
    const struct {
        const char* name;
        std::vector<std::string> lines;
        int successes, errors;
        const char* error_names;
    } rows[] = {
        {"unknown command", {"Unknown command: \"MPC_CALIBRATE\""}, 0, 1, "MPC_CALIBRATE"},
        {"Klipper error",
         {"!! Error: heater extruder not heating at expected rate"},
         0,
         1,
         "Error"},
        {"unrelated lines", {"ok", "T:200.0 /200.0 B:60.0 /60.0", "// fit error: 0.2"}, 0, 0, ""},
        {"after the result",
         {done, "Finished MPC calibration heater=extruder", "!! Error: x"},
         1,
         0,
         ""},
    };
    for (const auto& r : rows) {
        INFO(r.name);
        int successes = 0, errors = 0;
        std::string error;
        api_->advanced().start_mpc_calibrate(
            "extruder", 200, 3, [&](const MPCResult&) { ++successes; },
            [&](const MoonrakerError& err) {
                ++errors;
                error = err.message;
            });

        for (const auto& line : r.lines) {
            mock_client_.dispatch_gcode_response(line);
        }
        CHECK(successes == r.successes);
        CHECK(errors == r.errors);
        CHECK(error.find(r.error_names) != std::string::npos);

        // A collector still listening would leak its callbacks into the next row
        if (r.successes + r.errors == 0) {
            mock_client_.dispatch_gcode_response("!! Error: end of row");
        }
        helix::ui::UpdateQueue::instance().drain_until_empty();
    }
}

namespace {

/// Scoped HELIX_MOCK_KALICO override. is_mock_kalico() re-reads the environment on
/// every printer.objects.query, so setting it around a call is enough, no restart,
/// no cached copy. Mirrors ScopedProbeType in test_mock_printer.cpp.
class ScopedKalico {
  public:
    explicit ScopedKalico(const char* value) {
        if (const char* prev = std::getenv("HELIX_MOCK_KALICO")) {
            had_prev_ = true;
            prev_ = prev;
        }
        setenv("HELIX_MOCK_KALICO", value, 1);
    }
    ~ScopedKalico() {
        if (had_prev_) {
            setenv("HELIX_MOCK_KALICO", prev_.c_str(), 1);
        } else {
            unsetenv("HELIX_MOCK_KALICO");
        }
    }

    ScopedKalico(const ScopedKalico&) = delete;
    ScopedKalico& operator=(const ScopedKalico&) = delete;

  private:
    bool had_prev_ = false;
    std::string prev_;
};
} // namespace

class MPCDetectionTestFixture : public LVGLTestFixture {
  public:
    MPCDetectionTestFixture() : mock_client_(MoonrakerClientMock::PrinterType::VORON_24) {
        state_.init_subjects(false);
        api_ = std::make_unique<MoonrakerAPI>(mock_client_, state_);
    }
    ~MPCDetectionTestFixture() {
        api_.reset();
    }

    MoonrakerClientMock mock_client_;
    PrinterState state_;
    std::unique_ptr<MoonrakerAPI> api_;
};

TEST_CASE_METHOD(MPCDetectionTestFixture,
                 "get_heater_control_type reads the heater's section of the config",
                 "[mpc_detection]") {
    const struct {
        const char* name;
        const char* heater;
        bool kalico;
        const char* cooling_fan; // nullptr: the section names none
        const char* type;        // "": an error naming a heater not in the config
        int names_fan;
    } rows[] = {
        {"default extruder", "extruder", false, nullptr, "pid", 0},
        {"undeclared heater", "nonexistent_heater", false, nullptr, "", -1},
        {"Kalico MPC", "extruder", true, nullptr, "mpc", 0},
        {"Kalico MPC with a part fan", "extruder", true, "fan", "mpc", 1},
    };
    for (const auto& r : rows) {
        INFO(r.name);
        ScopedKalico kalico(r.kalico ? "1" : "0");
        if (r.cooling_fan) {
            mock_client_.set_extruder_cooling_fan(r.cooling_fan);
        }
        std::string type, error;
        int names_fan = -1;
        api_->advanced().get_heater_control_type(
            r.heater,
            [&](const std::string& t, bool names) {
                type = t;
                names_fan = names ? 1 : 0;
            },
            [&](const MoonrakerError& err) { error = err.message; });

        CHECK(type == r.type);
        CHECK(names_fan == r.names_fan);
        if (type.empty()) {
            CHECK(error.find("not in config") != std::string::npos);
        } else {
            CHECK(error.empty());
        }
    }
}

TEST_CASE("PID -> MPC -> PID round trip leaves no MPC keys active", "[mpc_migration]") {
    KlipperConfigEditor editor;
    const std::string original = "[extruder]\n"
                                 "step_pin: PA1\n"
                                 "control: pid\n"
                                 "pid_kp: 22.865\n"
                                 "pid_ki: 1.292\n"
                                 "pid_kd: 101.178\n";

    // Forward: the panel's migration.
    auto to_mpc = editor.apply_edits(
        original, "extruder",
        PIDCalibrationPanel::build_control_migration_edits(CalibMethod::MPC, 50, "fan"));
    REQUIRE(to_mpc.has_value());
    REQUIRE(to_mpc->find("control: mpc") != std::string::npos);
    REQUIRE(to_mpc->find("heater_power: 50") != std::string::npos);
    REQUIRE(to_mpc->find("\ncooling_fan: fan") != std::string::npos);

    // A hand-written config carrying the thermal model in the section itself.
    auto calibrated = editor.apply_edits(
        *to_mpc, "extruder",
        {
            {ConfigEdit::Type::ADD_KEY, "block_heat_capacity", "22.7"},
            {ConfigEdit::Type::ADD_KEY, "sensor_responsiveness", "0.148"},
            {ConfigEdit::Type::ADD_KEY, "ambient_transfer", "0.148"},
            {ConfigEdit::Type::ADD_KEY, "fan_ambient_transfer", "0.05, 0.1, 0.2"},
        });
    REQUIRE(calibrated.has_value());

    // Reverse: back to PID.
    auto to_pid = editor.apply_edits(
        *calibrated, "extruder",
        PIDCalibrationPanel::build_control_migration_edits(CalibMethod::PID, 50));
    REQUIRE(to_pid.has_value());

    REQUIRE(to_pid->find("control: pid") != std::string::npos);
    REQUIRE(to_pid->find("control: mpc") == std::string::npos);

    // REMOVE_KEY comments keys out rather than deleting the line, so assert on
    // the active form: no MPC key may survive at the start of a line.
    for (const char* key : {"heater_power", "block_heat_capacity", "sensor_responsiveness",
                            "ambient_transfer", "fan_ambient_transfer", "cooling_fan"}) {
        const std::string active = "\n" + std::string(key) + ":";
        INFO("MPC key still active after reverse migration: " << key);
        REQUIRE(to_pid->find(active) == std::string::npos);
    }

    // The PID values the heater needs are untouched.
    REQUIRE(to_pid->find("pid_kp: 22.865") != std::string::npos);
    REQUIRE(to_pid->find("step_pin: PA1") != std::string::npos);
}

TEST_CASE("Migration edits leave the SAVE_CONFIG block untouched", "[mpc_migration]") {
    // Klipper refuses to start with "autosave state corrupted" if a "#*# " line
    // appears above the autosave header, so edits must never reach past it.
    KlipperConfigEditor editor;
    const std::string autosave =
        "#*# <---------------------- SAVE_CONFIG ---------------------->\n"
        "#*# DO NOT EDIT THIS BLOCK OR BELOW. The contents are auto-generated.\n"
        "#*#\n"
        "#*# [extruder]\n"
        "#*# control = pid\n"
        "#*# pid_kp = 35.492\n"
        "#*# block_heat_capacity = 8.88445\n";
    const std::string content = "[extruder]\nstep_pin: PA1\ncontrol: pid\n\n" + autosave;

    for (auto target : {CalibMethod::MPC, CalibMethod::PID}) {
        auto result = editor.apply_edits(
            content, "extruder", PIDCalibrationPanel::build_control_migration_edits(target, 50));
        REQUIRE(result.has_value());

        INFO("target = " << (target == CalibMethod::MPC ? "mpc" : "pid"));
        // The block survives verbatim...
        REQUIRE(result->find(autosave) != std::string::npos);
        // ...and nothing was inserted above the header.
        REQUIRE(result->find("#*# ") == result->find(autosave));
    }
}
