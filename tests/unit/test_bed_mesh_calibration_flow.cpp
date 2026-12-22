// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// Mesh calibration over the mock client, through the real MoonrakerAdvancedAPI
// collector and BedMeshPanel's flow, judged by the gcode actually sent.

#include "ui_modal.h"
#include "ui_panel_bed_mesh.h"

#include "../lvgl_test_fixture.h"
#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/bed_mesh_panel_test_access.h"
#include "../test_helpers/printer_state_test_access.h"
#include "../ui_test_utils.h"
#include "app_globals.h"
#include "calibration_catalog.h"
#include "calibration_history_store.h"
#include "core/observer_factory.h"
#include "core/update_queue.h"
#include "filament_database.h"
#include "gcode_wait_line.h"
#include "mock/moonraker_client_mock_impl.h"
#include "moonraker_advanced_api.h"
#include "moonraker_api.h"
#include "moonraker_api_mock.h"
#include "moonraker_client_mock.h"
#include "panel_widget_manager.h"
#include "printer_discovery.h"
#include "printer_network_state.h"
#include "printer_state.h"
#include "printer_temperature_state.h"
#include "standard_macros.h"
#include "temperature_controller.h"
#include "thermal_rate_model.h"

#include <algorithm>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "../catch_amalgamated.hpp"

using helix::ui::UpdateQueue;
using json = nlohmann::json;

namespace {

void drain() {
    helix::ui::UpdateQueue::instance().drain_until_empty(32);
}

bool mentions(const std::string& haystack, const char* needle) {
    return haystack.find(needle) != std::string::npos;
}

/// Index of the first sent script containing @p needle, or -1.
long first_sent(const std::vector<std::string>& history, const char* needle) {
    const auto it = std::find_if(history.begin(), history.end(),
                                 [needle](const std::string& s) { return mentions(s, needle); });
    return it == history.end() ? -1 : static_cast<long>(it - history.begin());
}

bool any_sent(const std::vector<std::string>& history, const char* needle) {
    return first_sent(history, needle) >= 0;
}

/// Let the bed mesh slot resolve from macros detected among @p objects.
void detect_macros_in(const json& objects) {
    helix::PrinterDiscovery hardware;
    hardware.parse_objects(objects);
    StandardMacros::instance().init(hardware, "");
}

class CalibrationCollectorFixture : public LVGLTestFixture {
  public:
    MoonrakerClientMock client{MoonrakerClientMock::PrinterType::VORON_24};
    helix::PrinterState state;
    MoonrakerAPI api{client, state};
    MoonrakerAdvancedAPI advanced{client, api};

    int completions = 0;
    std::vector<std::string> errors;
    std::vector<std::pair<int, int>> progress;

    CalibrationCollectorFixture() {
        state.init_subjects(false);
    }
    ~CalibrationCollectorFixture() override {
        drain();
    }

    /// A calibration whose RPC never returns, so only console lines can end it.
    void start(bool shipped = true) {
        client.force_next_gcode_dropped_response("BED_MESH_CALIBRATE");
        advanced.start_bed_mesh_calibrate(
            {"BED_MESH_CALIBRATE BED_TEMP=60", /*self_prepares=*/shipped, /*shipped=*/shipped},
            [this](int current, int total) { progress.emplace_back(current, total); },
            [this]() { ++completions; },
            [this](const MoonrakerError& err) { errors.push_back(err.message); },
            /*expected_probes=*/81, /*probe_samples=*/1);
        REQUIRE(client.gcode_script_history().size() == 1);
        REQUIRE(completions == 0);
        REQUIRE(errors.empty());
    }
};

/// A TemperatureController the panel's heater sends reach, for as long as it lives.
class ScopedTemperatureController {
  public:
    ScopedTemperatureController(helix::PrinterState& state, IMoonrakerAPI* api)
        : controller_(state, api) {
        helix::PanelWidgetManager::instance().register_shared_resource(&controller_);
    }
    ~ScopedTemperatureController() {
        helix::PanelWidgetManager::instance().register_shared_resource(
            static_cast<helix::TemperatureController*>(nullptr));
    }

  private:
    helix::TemperatureController controller_;
};

class BedMeshPanelFlowFixture : public LVGLTestFixture {
  public:
    MoonrakerClientMock client{MoonrakerClientMock::PrinterType::VORON_24};
    helix::PrinterState state;
    MoonrakerAPI api{client, state};

    std::vector<std::string> errors;
    std::vector<std::string> successes;
    /// How many scripts had been sent when each success was reported.
    std::vector<size_t> sent_at_success;

    BedMeshPanelFlowFixture() {
        state.init_subjects(false);
        set_moonraker_api(nullptr); // only panel.set_api() reaches the mock
        client.clear_gcode_script_history();
        // The panel reads bed temperatures and homing from the process-wide state,
        // whose subjects no base fixture creates.
        helix::PrinterStateTestAccess::reset(get_printer_state());
        get_printer_state().init_subjects(false);
        get_printer_state().update_from_status({{"toolhead", {{"homed_axes", ""}}}});
        set_link(true);
        helix::ui::set_test_notification_error_hook(
            [this](const std::string& m) { errors.push_back(m); });
        helix::ui::set_test_notification_success_hook([this](const std::string& m) {
            successes.push_back(m);
            sent_at_success.push_back(sent().size());
        });
    }
    ~BedMeshPanelFlowFixture() override {
        helix::ui::set_test_notification_error_hook(nullptr);
        helix::ui::set_test_notification_success_hook(nullptr);
        StandardMacros::instance().init(helix::PrinterDiscovery{}, "");
        drain();
    }

    static void use_printer(const std::string& printer_name) {
        StandardMacros::instance().init(helix::PrinterDiscovery{}, printer_name);
    }

    static void detect_macros(const json& objects) {
        detect_macros_in(objects);
    }

    static void set_link(bool up) {
        lv_subject_set_int(
            get_printer_state().network_state().get_printer_connection_state_subject(),
            static_cast<int>(up ? helix::ConnectionState::CONNECTED
                                : helix::ConnectionState::DISCONNECTED));
        drain();
    }

    static void set_nozzle(double target) {
        get_printer_state().update_from_status(
            {{"extruder", {{"temperature", 25.0}, {"target", target}}}});
    }

    static void set_bed(double temperature, double target) {
        get_printer_state().update_from_status(
            {{"heater_bed", {{"temperature", temperature}, {"target", target}}}});
    }

    /// Open the calibrate dialog, give the mesh a name, and let the flow run out.
    void calibrate_as(BedMeshPanel& panel, const char* name) {
        panel.start_calibration();
        drain();
        panel.submit_calibration_name(name);
        drain();
    }

    const std::vector<std::string>& sent() const {
        return client.gcode_script_history();
    }
};

} // namespace

// Collector: console lines that end a calibration

TEST_CASE_METHOD(CalibrationCollectorFixture,
                 "an unknown command in a shipped sequence fails the calibration",
                 "[bed_mesh_flow][cc1]") {
    start();
    client.dispatch_gcode_response("// probe at 9.998,9.998 is z=0.265669");
    REQUIRE(progress.size() == 1); // the collector is listening

    // Kalico's spelling: no space after the colon, the name quoted.
    client.dispatch_gcode_response("// Unknown command:\"LOAD_CELL_SAVE_TARE\"");
    REQUIRE(errors.size() == 1);
    CHECK(mentions(errors[0], "LOAD_CELL_SAVE_TARE"));
    CHECK(completions == 0);

    // A failed calibration stays failed.
    client.dispatch_gcode_response("// Mesh Bed Leveling Complete");
    CHECK(completions == 0);
    CHECK(errors.size() == 1);
}

TEST_CASE_METHOD(
    CalibrationCollectorFixture,
    "an unknown command in any other calibration is logged, and the calibration runs on",
    "[bed_mesh_flow]") {
    start(/*shipped=*/false);
    client.dispatch_gcode_response("// Unknown command:\"CLEAN_NOZZLE\"");
    CHECK(errors.empty());
    CHECK(completions == 0);

    client.dispatch_gcode_response("// probe at 9.998,9.998 is z=0.265669");
    CHECK(progress.size() == 1); // still listening
    client.dispatch_gcode_response("// Mesh Bed Leveling Complete");
    CHECK(completions == 1);
    CHECK(errors.empty());
}

TEST_CASE_METHOD(CalibrationCollectorFixture,
                 "an unknown BED_MESH_CALIBRATE still points at the missing [bed_mesh]",
                 "[bed_mesh_flow]") {
    SECTION("in a shipped sequence") {
        start(/*shipped=*/true);
    }
    SECTION("in any other command, since the calibration itself never ran") {
        start(/*shipped=*/false);
    }
    client.dispatch_gcode_response("// Unknown command:\"BED_MESH_CALIBRATE\"");
    REQUIRE(errors.size() == 1);
    CHECK(mentions(errors[0], "[bed_mesh]"));
}

TEST_CASE_METHOD(CalibrationCollectorFixture,
                 "a line that only mentions an unknown command does not fail calibration",
                 "[bed_mesh_flow]") {
    start();
    client.dispatch_gcode_response("// Skipping Unknown command:\"FOO\" in a narration line");
    client.dispatch_gcode_response("// Mesh Bed Leveling Complete");
    CHECK(errors.empty());
    CHECK(completions == 1);
}

// Panel: the name comes first, and decides what is sent

// start_calibration() drives the panel's own calibrate-state and name
// subjects, which only init_subjects() creates: driving the state machine on
// an uninitialized panel notifies uninitialized subjects.
TEST_CASE_METHOD(BedMeshPanelFlowFixture,
                 "start_calibration moves an initialized panel into naming", "[bed_mesh_flow]") {
    use_printer("");
    BedMeshPanel panel;
    panel.set_api(&api);
    panel.init_subjects();
    REQUIRE(helix::ui::BedMeshPanelTestAccess::calibrate_state_type(panel) ==
            static_cast<int>(LV_SUBJECT_TYPE_INT));

    panel.start_calibration();
    drain();

    CHECK(helix::ui::BedMeshPanelTestAccess::calibrate_state(panel) ==
          static_cast<int>(BedMeshCalibrationState::NAMING));
    CHECK(sent().empty());
}

TEST_CASE_METHOD(BedMeshPanelFlowFixture, "a calibration that cannot start shows why",
                 "[bed_mesh_flow]") {
    use_printer("");
    BedMeshPanel panel; // no API
    panel.init_subjects();
    lv_subject_t* error = lv_xml_get_subject(nullptr, "bed_mesh_error_message");
    REQUIRE(error != nullptr);
    // The error label redraws only on a notification of its subject.
    int notes = 0;
    ObserverGuard guard = helix::ui::observe<const char*>(
        error, &notes, [](int* n, const char*) { ++*n; }, subject_never_freed(),
        helix::ui::Dispatch::Immediate);
    notes = 0;

    calibrate_as(panel, "default");

    CHECK(notes > 0);
    CHECK(std::string(lv_subject_get_string(error)).find("API") != std::string::npos);
}

TEST_CASE_METHOD(BedMeshPanelFlowFixture, "the mesh is named before any calibration gcode is sent",
                 "[bed_mesh_flow]") {
    use_printer("");
    BedMeshPanel panel;
    panel.set_api(&api);
    panel.init_subjects();

    panel.start_calibration();
    drain();
    CHECK(sent().empty());

    panel.submit_calibration_name("default");
    drain();
    CHECK(any_sent(sent(), "BED_MESH_CALIBRATE"));
}

TEST_CASE_METHOD(BedMeshPanelFlowFixture,
                 "a mesh kept as default is probed with no PROFILE and never saved to default",
                 "[bed_mesh_flow]") {
    use_printer("");
    set_bed(24.0, 0.0);
    BedMeshPanel panel;
    panel.set_api(&api);
    panel.init_subjects();
    calibrate_as(panel, "default");

    const long mesh = first_sent(sent(), "BED_MESH_CALIBRATE");
    REQUIRE(mesh >= 0);
    CHECK_FALSE(mentions(sent()[mesh], "PROFILE"));
    // Klipper stores it in default itself, and refuses a SAVE there.
    CHECK_FALSE(any_sent(sent(), "BED_MESH_PROFILE"));
    CHECK(errors.empty());
    REQUIRE(successes.size() == 1);
    CHECK(mentions(successes[0], "'default'"));
}

TEST_CASE_METHOD(BedMeshPanelFlowFixture, "a named mesh is probed straight into that profile",
                 "[bed_mesh_flow]") {
    use_printer("");
    BedMeshPanel panel;
    panel.set_api(&api);
    panel.init_subjects();
    calibrate_as(panel, "cold");

    const long mesh = first_sent(sent(), "BED_MESH_CALIBRATE");
    REQUIRE(mesh >= 0);
    CHECK(mentions(sent()[mesh], "PROFILE=cold"));
    // Nothing to copy and nothing to clean up.
    CHECK_FALSE(any_sent(sent(), "BED_MESH_PROFILE"));
    CHECK(errors.empty());
    REQUIRE(successes.size() == 1);
    CHECK(mentions(successes[0], "'cold'"));
}

TEST_CASE_METHOD(BedMeshPanelFlowFixture,
                 "a self-preparing mesh sequence is sent alone, at the bed temperature it needs",
                 "[bed_mesh_flow][cc1]") {
    use_printer("Elegoo Centauri Carbon");
    REQUIRE(StandardMacros::instance().get(StandardMacroSlot::BedMesh).get_source() ==
            MacroSource::SHIPPED);

    SECTION("a set bed target is the probe temperature") {
        set_bed(24.0, 70.0);
        REQUIRE(lv_subject_get_int(
                    get_printer_state().temperature_state().get_bed_target_subject()) == 700);

        BedMeshPanel panel;
        panel.set_api(&api);
        panel.init_subjects();
        calibrate_as(panel, "default");

        // No preheat wait and no G28 ahead of it: the sequence does both itself.
        REQUIRE(sent().size() == 1);
        CHECK(sent()[0] == "BED_MESH_CALIBRATE BED_TEMP=70");
    }

    SECTION("a target below a hot bed is not a temperature to cool to") {
        set_bed(100.4, 60.0);

        BedMeshPanel panel;
        panel.set_api(&api);
        panel.init_subjects();
        calibrate_as(panel, "default");

        REQUIRE(sent().size() == 1);
        CHECK(sent()[0] == "BED_MESH_CALIBRATE BED_TEMP=100");
    }

    SECTION("an idle bed still hot is probed at the temperature it has") {
        set_bed(87.4, 0.0);
        REQUIRE(lv_subject_get_int(
                    get_printer_state().temperature_state().get_bed_temp_subject()) == 874);

        BedMeshPanel panel;
        panel.set_api(&api);
        panel.init_subjects();
        calibrate_as(panel, "default");

        REQUIRE(sent().size() == 1);
        CHECK(sent()[0] == "BED_MESH_CALIBRATE BED_TEMP=87");
    }

    SECTION("a named mesh reaches the firmware's macro as PROFILE") {
        set_bed(24.0, 0.0);

        BedMeshPanel panel;
        panel.set_api(&api);
        panel.init_subjects();
        calibrate_as(panel, "cold");

        REQUIRE(sent().size() == 1);
        CHECK(sent()[0] == "BED_MESH_CALIBRATE PROFILE=cold BED_TEMP=60");
        CHECK(errors.empty());
        REQUIRE(successes.size() == 1);
        CHECK(mentions(successes[0], "'cold'"));
    }
}

TEST_CASE_METHOD(BedMeshPanelFlowFixture, "a bed temperature picked on the intro is the probe's",
                 "[bed_mesh_flow][calibration_intro]") {
    SECTION("a shipped sequence is given the picked temperature over the set target") {
        use_printer("Elegoo Centauri Carbon");
        set_bed(24.0, 70.0);
        BedMeshPanel panel;
        panel.set_api(&api);
        panel.init_subjects();
        panel.pick_heat_choice(2);
        const auto petg = filament::find_material("PETG");
        REQUIRE(petg);
        calibrate_as(panel, "default");

        REQUIRE(sent().size() == 1);
        CHECK(sent()[0] == "BED_MESH_CALIBRATE BED_TEMP=" + std::to_string(petg->bed_temp));
    }

    SECTION("a cold bed is neither heated nor waited for") {
        use_printer("");
        ScopedTemperatureController heaters(get_printer_state(), &api);
        set_nozzle(0.0);
        set_bed(24.0, 0.0);
        BedMeshPanel panel;
        panel.set_api(&api);
        panel.init_subjects();
        panel.pick_heat_choice(0);
        client.force_next_gcode_dropped_response("TEMPERATURE_WAIT");
        calibrate_as(panel, "default");

        REQUIRE(any_sent(sent(), "TEMPERATURE_WAIT SENSOR=extruder"));
        CHECK_FALSE(any_sent(sent(), "TEMPERATURE_WAIT SENSOR=heater_bed"));
        CHECK_FALSE(any_sent(sent(), "HEATER=heater_bed TARGET=6"));
    }
}

TEST_CASE_METHOD(BedMeshPanelFlowFixture,
                 "a self-preparing sequence turns off afterwards the heaters that were off",
                 "[bed_mesh_flow][cc1]") {
    use_printer("Elegoo Centauri Carbon");
    ScopedTemperatureController heaters(get_printer_state(), &api);
    get_printer_state().update_from_status(
        {{"extruder", {{"temperature", 25.0}, {"target", 0.0}}}});

    SECTION("bed and nozzle both off") {
        set_bed(24.0, 0.0);
        BedMeshPanel panel;
        panel.set_api(&api);
        panel.init_subjects();
        calibrate_as(panel, "default");

        // Nothing goes out ahead of the sequence: it heats the printer itself.
        REQUIRE(first_sent(sent(), "BED_MESH_CALIBRATE") == 0);
        CHECK(first_sent(sent(), "HEATER=extruder TARGET=0") > 0);
        CHECK(first_sent(sent(), "HEATER=heater_bed TARGET=0") > 0);
    }

    SECTION("a bed the user was heating stays on") {
        set_bed(24.0, 70.0);
        BedMeshPanel panel;
        panel.set_api(&api);
        panel.init_subjects();
        calibrate_as(panel, "default");

        REQUIRE(first_sent(sent(), "BED_MESH_CALIBRATE") == 0);
        CHECK(first_sent(sent(), "HEATER=extruder TARGET=0") > 0);
        CHECK_FALSE(any_sent(sent(), "HEATER=heater_bed TARGET=0"));
    }
}

TEST_CASE_METHOD(BedMeshPanelFlowFixture,
                 "a mesh that finishes behind the screensaver still cools down and saves",
                 "[bed_mesh_flow][1516]") {
    use_printer("Elegoo Centauri Carbon");
    ScopedTemperatureController heaters(get_printer_state(), &api);
    get_printer_state().update_from_status(
        {{"extruder", {{"temperature", 25.0}, {"target", 0.0}}}});
    set_bed(24.0, 0.0);
    BedMeshPanel panel;
    panel.set_api(&api);
    panel.init_subjects();

    client.defer_next("printer.gcode.script");
    calibrate_as(panel, "default");
    REQUIRE(client.call_count("printer.gcode.script") == 1); // the mesh command, held
    REQUIRE(successes.empty());

    panel.on_deactivate(DeactivateReason::Suspended);
    client.fire_deferred("printer.gcode.script");
    drain();
    panel.on_activate();
    drain();

    CHECK(any_sent(sent(), "HEATER=extruder TARGET=0"));
    CHECK(any_sent(sent(), "HEATER=heater_bed TARGET=0"));
    CHECK(errors.empty());
    REQUIRE(successes.size() == 1);
    CHECK(mentions(successes[0], "'default'"));
}

TEST_CASE_METHOD(BedMeshPanelFlowFixture,
                 "a wake from the screensaver keeps the intro's pick and the profiles view",
                 "[bed_mesh_flow][calibration_intro]") {
    BedMeshPanel panel;
    panel.set_api(&api);
    panel.init_subjects();
    lv_subject_t* choice = lv_xml_get_subject(nullptr, "bed_mesh_heat_choice");
    lv_subject_t* view = lv_xml_get_subject(nullptr, "bed_mesh_view");
    REQUIRE(choice != nullptr);
    REQUIRE(view != nullptr);
    panel.on_activate();
    drain();
    panel.pick_heat_choice(3);
    panel.show_view(1);

    panel.on_deactivate(DeactivateReason::Suspended);
    panel.on_activate();
    drain();
    CHECK(lv_subject_get_int(choice) == 3);
    CHECK(lv_subject_get_int(view) == 1);

    // Leaving and coming back starts over.
    panel.on_deactivate(DeactivateReason::NavigateAway);
    panel.on_activate();
    drain();
    CHECK(lv_subject_get_int(choice) == 1);
    CHECK(lv_subject_get_int(view) == 0);
}

TEST_CASE_METHOD(BedMeshPanelFlowFixture,
                 "the intro's duration prices the heat-up from the bed's own heating rate",
                 "[bed_mesh_flow][calibration_intro]") {
    struct RatesScope {
        RatesScope() {
            ThermalRateManager::instance().reset();
            ThermalRateManager::instance().get_model("heater_bed").set_default_rate(2.0f);
        }
        ~RatesScope() {
            ThermalRateManager::instance().reset();
        }
    } rates;
    const auto pla = filament::find_material("PLA");
    REQUIRE(pla);
    const double pla_c = pla->bed_temp;
    set_bed(pla_c - 20.0, 0.0);
    BedMeshPanel panel;
    panel.set_api(&api);
    panel.init_subjects();
    lv_subject_t* duration = lv_xml_get_subject(nullptr, "bed_mesh_intro_duration");
    REQUIRE(duration != nullptr);
    panel.on_activate();
    drain();
    // The minutes in the footer's line: the number after "about".
    const auto minutes = [&] {
        const std::string line = lv_subject_get_string(duration);
        const auto at = line.find_first_of("0123456789", line.find("about"));
        REQUIRE(at != std::string::npos);
        return std::stoi(line.substr(at));
    };
    const int probing =
        helix::calibration::step_default_minutes(helix::calibration::StepKind::BedMesh);

    // 20° to go at 2 s/°C is 40 s, a minute, on top of the catalog's probing time.
    CHECK(minutes() == probing + 1);
    panel.pick_heat_choice(0);
    CHECK(minutes() == probing);
    panel.pick_heat_choice(1);
    CHECK(minutes() == probing + 1);

    // A colder bed takes longer, priced again when the panel opens.
    panel.on_deactivate(DeactivateReason::NavigateAway);
    set_bed(pla_c - 50.0, 0.0);
    panel.on_activate();
    drain();
    CHECK(minutes() == probing + 2);
}

TEST_CASE_METHOD(BedMeshPanelFlowFixture,
                 "a plain BED_MESH_CALIBRATE still gets the panel's preheat and homing",
                 "[bed_mesh_flow]") {
    use_printer("");
    REQUIRE(StandardMacros::instance().get(StandardMacroSlot::BedMesh).get_source() !=
            MacroSource::SHIPPED);
    set_bed(24.0, 0.0);

    BedMeshPanel panel;
    panel.set_api(&api);
    panel.init_subjects();
    calibrate_as(panel, "default");

    const long wait = first_sent(sent(), "TEMPERATURE_WAIT");
    const long home = first_sent(sent(), "G28");
    const long mesh = first_sent(sent(), "BED_MESH_CALIBRATE");
    REQUIRE(mesh >= 0);
    CHECK(wait >= 0);
    CHECK(home >= 0);
    CHECK(wait < home);
    CHECK(home < mesh);
}

namespace {
constexpr const char* kNozzleOff = "HEATER=extruder TARGET=0";
constexpr const char* kBedOff = "HEATER=heater_bed TARGET=0";
} // namespace

/// A preheat in progress: both heaters were off and the wait never answers.
class BedMeshHeatFixture : public BedMeshPanelFlowFixture {
  public:
    ScopedTemperatureController heaters{get_printer_state(), &api};
    std::unique_ptr<BedMeshPanel> panel = std::make_unique<BedMeshPanel>();

    BedMeshHeatFixture() {
        use_printer("");
        set_nozzle(0.0);
        set_bed(24.0, 0.0);
        panel->set_api(&api);
        panel->init_subjects();
        client.force_next_gcode_dropped_response("TEMPERATURE_WAIT");
        calibrate_as(*panel, "default");
        REQUIRE(any_sent(sent(), "TEMPERATURE_WAIT"));
        REQUIRE_FALSE(any_sent(sent(), "G28"));
    }
};

TEST_CASE_METHOD(BedMeshHeatFixture, "the preheat waits on each heater it turned on",
                 "[bed_mesh_flow]") {
    CHECK(any_sent(sent(), "TEMPERATURE_WAIT SENSOR=extruder"));
    CHECK(any_sent(sent(), "TEMPERATURE_WAIT SENSOR=heater_bed"));
}

TEST_CASE_METHOD(BedMeshHeatFixture, "the preheat accepts a heater settled just under its target",
                 "[bed_mesh_flow]") {
    // A heater under PID can hold a fraction of a degree under its target for
    // good: each wait must return there rather than hold the queue.
    std::map<std::string, double> targets;
    std::map<std::string, double> minimums;
    for (const std::string& script : sent()) {
        size_t start = 0;
        while (start <= script.size()) {
            const size_t end = std::min(script.find('\n', start), script.size());
            const std::string_view line(script.data() + start, end - start);
            const auto target = helix::heater_target_line(line);
            if (!target.heater.empty() && target.target) {
                targets[target.heater] = *target.target;
            }
            const auto wait = helix::classify_wait_line(line);
            if (wait.kind == helix::WaitKind::TemperatureWait && wait.minimum) {
                minimums[wait.sensor] = *wait.minimum;
            }
            start = end + 1;
        }
    }
    for (const char* heater : {"extruder", "heater_bed"}) {
        INFO(heater);
        REQUIRE(targets.count(heater) == 1);
        REQUIRE(minimums.count(heater) == 1);
        CHECK(targets[heater] > 0.0);
        CHECK(minimums[heater] <= targets[heater] - 0.5);
    }
}

TEST_CASE_METHOD(BedMeshHeatFixture, "a preheating mesh holds SIGTERM for its heat",
                 "[bed_mesh_flow][heater_hold]") {
    REQUIRE(panel->holds_owned_heat());
    CHECK(helix::CleanupHold::any_held_signal_safe());

    SECTION("shutdown sends both offs and nothing that moves") {
        client.clear_gcode_script_history();
        panel->before_disconnect();
        drain();
        CHECK(any_sent(sent(), kNozzleOff));
        CHECK(any_sent(sent(), kBedOff));
        CHECK_FALSE(any_sent(sent(), "G28"));
        CHECK_FALSE(any_sent(sent(), "G1 "));
        CHECK_FALSE(any_sent(sent(), "BED_MESH_CALIBRATE"));
        CHECK_FALSE(panel->holds_owned_heat());
        CHECK_FALSE(helix::CleanupHold::any_held_signal_safe());
    }

    SECTION("shutdown leaves a bed someone has retargeted since") {
        set_bed(24.0, 80.0);
        client.clear_gcode_script_history();
        panel->before_disconnect();
        drain();
        CHECK(any_sent(sent(), kNozzleOff));
        CHECK_FALSE(any_sent(sent(), kBedOff));
        CHECK_FALSE(panel->holds_owned_heat());
    }

    SECTION("an error ending clears both and releases") {
        client.clear_gcode_script_history();
        panel->on_calibration_error("Preheat failed");
        drain();
        CHECK(any_sent(sent(), kNozzleOff));
        CHECK(any_sent(sent(), kBedOff));
        CHECK_FALSE(panel->holds_owned_heat());
    }

    SECTION("emergency stop releases without a send of its own") {
        client.clear_gcode_script_history();
        panel->handle_emergency_stop();
        drain();
        CHECK_FALSE(any_sent(sent(), kBedOff));
        CHECK_FALSE(panel->holds_owned_heat());
        CHECK_FALSE(helix::CleanupHold::any_held_signal_safe());
    }

    SECTION("leaving for another view gives the heat back") {
        client.clear_gcode_script_history();
        panel->on_deactivating(DeactivateReason::NavigateAway);
        drain();
        CHECK(any_sent(sent(), kNozzleOff));
        CHECK(any_sent(sent(), kBedOff));
        CHECK_FALSE(any_sent(sent(), "G28"));
        CHECK_FALSE(panel->holds_owned_heat());
    }

    SECTION("a hot-reload gives the heat back") {
        client.clear_gcode_script_history();
        panel->on_deactivating(DeactivateReason::Rebuild);
        drain();
        CHECK(any_sent(sent(), kBedOff));
        CHECK_FALSE(panel->holds_owned_heat());
    }

    SECTION("the screensaver keeps the heat") {
        client.clear_gcode_script_history();
        panel->on_deactivating(DeactivateReason::Suspended);
        drain();
        CHECK_FALSE(any_sent(sent(), kBedOff));
        CHECK(panel->holds_owned_heat());
    }

    SECTION("destroying the panel releases") {
        panel.reset();
        CHECK_FALSE(helix::CleanupHold::any_held_signal_safe());
    }
}

TEST_CASE_METHOD(BedMeshPanelFlowFixture, "a mesh wrapper's own target is still this run's heat",
                 "[bed_mesh_flow][heater_hold]") {
    use_printer("");
    ScopedTemperatureController heaters(get_printer_state(), &api);
    set_nozzle(0.0);
    set_bed(24.0, 0.0);
    BedMeshPanel panel;
    panel.set_api(&api);
    panel.init_subjects();
    client.force_next_gcode_dropped_response("BED_MESH_CALIBRATE");
    calibrate_as(panel, "default");
    REQUIRE(any_sent(sent(), "BED_MESH_CALIBRATE"));
    REQUIRE(panel.holds_owned_heat());

    set_bed(24.0, 70.0);
    client.clear_gcode_script_history();
    panel.on_calibration_error("probe failed");
    drain();

    CHECK(any_sent(sent(), kBedOff));
    CHECK_FALSE(panel.holds_owned_heat());
}

TEST_CASE_METHOD(BedMeshPanelFlowFixture, "a finished mesh holds nothing for its heat",
                 "[bed_mesh_flow][heater_hold]") {
    use_printer("");
    ScopedTemperatureController heaters(get_printer_state(), &api);
    set_nozzle(0.0);
    set_bed(24.0, 0.0);
    BedMeshPanel panel;
    panel.set_api(&api);
    panel.init_subjects();
    calibrate_as(panel, "default");

    CHECK(any_sent(sent(), kBedOff));
    CHECK_FALSE(panel.holds_owned_heat());
}

TEST_CASE_METHOD(BedMeshPanelFlowFixture, "a mesh on heaters already running holds nothing",
                 "[bed_mesh_flow][heater_hold]") {
    use_printer("");
    ScopedTemperatureController heaters(get_printer_state(), &api);
    set_nozzle(180.0);
    set_bed(24.0, 70.0);
    BedMeshPanel panel;
    panel.set_api(&api);
    panel.init_subjects();
    client.force_next_gcode_dropped_response("BED_MESH_CALIBRATE");
    calibrate_as(panel, "default");
    REQUIRE(any_sent(sent(), "BED_MESH_CALIBRATE"));

    CHECK_FALSE(panel.holds_owned_heat());
    panel.before_disconnect();
    drain();
    CHECK_FALSE(any_sent(sent(), kBedOff));
}

TEST_CASE_METHOD(BedMeshPanelFlowFixture,
                 "a command that cannot be named is copied into the chosen profile afterwards",
                 "[bed_mesh_flow]") {
    detect_macros({"gcode_macro G29"});
    REQUIRE(StandardMacros::instance().get(StandardMacroSlot::BedMesh).get_macro() == "G29");
    client.impl().force_next_mesh_calibration("G29", "default");

    BedMeshPanel panel;
    panel.set_api(&api);
    panel.init_subjects();
    calibrate_as(panel, "cold");

    const long mesh = first_sent(sent(), "G29");
    const long load = first_sent(sent(), "BED_MESH_PROFILE LOAD=default");
    const long save = first_sent(sent(), "BED_MESH_PROFILE SAVE=cold");
    REQUIRE(mesh >= 0);
    REQUIRE(load >= 0);
    REQUIRE(save >= 0);
    CHECK(mesh < load);
    CHECK(load < save);
    CHECK_FALSE(any_sent(sent(), "REMOVE"));
    CHECK(errors.empty());
    REQUIRE(successes.size() == 1);
    CHECK(mentions(successes[0], "'cold'"));
}

TEST_CASE_METHOD(BedMeshPanelFlowFixture,
                 "a refused save is an error, and the only copy of the mesh is not removed",
                 "[bed_mesh_flow]") {
    detect_macros({"gcode_macro G29"});
    client.impl().force_next_mesh_calibration("G29", "default");
    client.force_next_gcode_console_reply(
        "BED_MESH_PROFILE SAVE=",
        "// Unable to save to profile [cold], the bed has not been probed");

    BedMeshPanel panel;
    panel.set_api(&api);
    panel.init_subjects();
    calibrate_as(panel, "cold");

    REQUIRE(any_sent(sent(), "BED_MESH_PROFILE SAVE=cold")); // the save was attempted
    CHECK_FALSE(any_sent(sent(), "REMOVE"));
    CHECK(successes.empty());
    REQUIRE(errors.size() == 1);
    CHECK(mentions(errors[0], "cold"));
}

TEST_CASE_METHOD(BedMeshPanelFlowFixture,
                 "a BED_MESH_CALIBRATE that drops its PROFILE is copied from default",
                 "[bed_mesh_flow]") {
    detect_macros({"gcode_macro BED_MESH_CALIBRATE"});
    client.impl().force_next_mesh_calibration("BED_MESH_CALIBRATE", "default");

    BedMeshPanel panel;
    panel.set_api(&api);
    panel.init_subjects();
    calibrate_as(panel, "cold");

    const long mesh = first_sent(sent(), "BED_MESH_CALIBRATE");
    REQUIRE(mesh >= 0);
    REQUIRE(mentions(sent()[mesh], "PROFILE=cold"));
    const long load = first_sent(sent(), "BED_MESH_PROFILE LOAD=default");
    const long save = first_sent(sent(), "BED_MESH_PROFILE SAVE=cold");
    CHECK(mesh < load);
    CHECK(load < save);
    CHECK(errors.empty());
    REQUIRE(successes.size() == 1);
    CHECK(mentions(successes[0], "'cold'"));
}

TEST_CASE_METHOD(BedMeshPanelFlowFixture,
                 "a calibration that stored no new mesh is an error, never a success",
                 "[bed_mesh_flow]") {
    SECTION("the copy plan, whose default did not change") {
        detect_macros({"gcode_macro G29"});
        BedMeshPanel panel;
        panel.set_api(&api);
        panel.init_subjects();
        calibrate_as(panel, "cold");
        REQUIRE(any_sent(sent(), "G29"));
        // The default already there is not this calibration's mesh.
        CHECK_FALSE(any_sent(sent(), "BED_MESH_PROFILE"));
    }

    SECTION("stored under a profile nobody chose") {
        detect_macros({"gcode_macro BED_MESH_CALIBRATE"});
        client.impl().force_next_mesh_calibration("BED_MESH_CALIBRATE", "adaptive");
        BedMeshPanel panel;
        panel.set_api(&api);
        panel.init_subjects();
        calibrate_as(panel, "cold");
        REQUIRE(any_sent(sent(), "BED_MESH_CALIBRATE"));
        CHECK_FALSE(any_sent(sent(), "BED_MESH_PROFILE"));
    }

    CHECK(successes.empty());
    REQUIRE(errors.size() == 1);
    CHECK(mentions(errors[0], "cold"));
}

TEST_CASE_METHOD(BedMeshPanelFlowFixture,
                 "a Complete line while the calibration still runs starts the copy, and the "
                 "SAVE_CONFIG prompt follows it",
                 "[bed_mesh_flow]") {
    detect_macros({"gcode_macro G29"});
    client.impl().force_next_mesh_calibration("G29", "default");
    // The command keeps running after its console reports the mesh, as a macro
    // that goes on to measure a Z offset does.
    client.force_next_gcode_dropped_response("G29");

    BedMeshPanel panel;
    panel.set_api(&api);
    panel.init_subjects();
    calibrate_as(panel, "cold");
    const long mesh = first_sent(sent(), "G29");
    REQUIRE(mesh >= 0);
    REQUIRE_FALSE(any_sent(sent(), "BED_MESH_PROFILE"));
    REQUIRE(successes.empty());

    client.dispatch_gcode_response("// Mesh Bed Leveling Complete");
    drain();

    const long load = first_sent(sent(), "BED_MESH_PROFILE LOAD=default");
    const long save = first_sent(sent(), "BED_MESH_PROFILE SAVE=cold");
    CHECK(mesh < load);
    CHECK(load < save);
    REQUIRE(successes.size() == 1);
    CHECK(mentions(successes[0], "'cold'"));
    // Reported, with the prompt that follows, only once the copy is stored...
    CHECK(sent_at_success[0] > static_cast<size_t>(save));
    // ...and SAVE_CONFIG waits for the user's answer.
    CHECK_FALSE(any_sent(sent(), "SAVE_CONFIG"));
    CHECK(errors.empty());
}

// Guided run: calibrate_for_run() and end_run()

namespace {

/// The largest minus the smallest Z among @p points, worked out here.
double points_spread(const json& points) {
    double lo = 1e9;
    double hi = -1e9;
    for (const auto& row : points) {
        for (const auto& z : row) {
            lo = std::min(lo, z.get<double>());
            hi = std::max(hi, z.get<double>());
        }
    }
    return hi - lo;
}

class BedMeshRunFixture : public BedMeshPanelFlowFixture {
  public:
    BedMeshPanel panel;
    std::vector<std::pair<std::string, std::optional<double>>> stored;
    std::vector<std::pair<std::string, std::string>> failed;

    BedMeshRunFixture() {
        use_printer("");
    }

    BedMeshPanel::RunHooks hooks() {
        BedMeshPanel::RunHooks h;
        h.stored = [this](const std::string& profile, std::optional<double> range) {
            stored.emplace_back(profile, range);
        };
        h.failed = [this](const std::string& why, const std::string& staged, const std::string&) {
            failed.emplace_back(why, staged);
        };
        return h;
    }

    /// Heaters already at a probing target, so nothing is preheated.
    static void heaters_on() {
        set_nozzle(150.0);
        set_bed(60.0, 60.0);
    }

    static void homed() {
        get_printer_state().update_from_status({{"toolhead", {{"homed_axes", "xyz"}}}});
    }

    int queries() const {
        return client.call_count("printer.objects.query");
    }

    int scripts() const {
        return client.call_count("printer.gcode.script");
    }
};

} // namespace

TEST_CASE_METHOD(BedMeshRunFixture,
                 "a guided run's mesh is handed to the run with its flatness, and nothing asks "
                 "to save it",
                 "[bed_mesh_flow][bed_mesh_run]") {
    panel.calibrate_for_run(&api, hooks());
    drain();

    REQUIRE(any_sent(sent(), "BED_MESH_CALIBRATE"));
    REQUIRE(stored.size() == 1);
    CHECK(stored[0].first == "default");
    const json points = client.impl().bed_mesh_status()["profiles"]["default"]["points"];
    REQUIRE(points.size() > 1);
    const double spread = points_spread(points);
    REQUIRE(spread > 0.0);
    REQUIRE(stored[0].second.has_value());
    CHECK(*stored[0].second == Catch::Approx(spread).margin(1e-6));
    CHECK(failed.empty());
    CHECK(successes.empty());
    CHECK(errors.empty());
    CHECK_FALSE(any_sent(sent(), "SAVE_CONFIG"));
    CHECK(helix::ui::BedMeshPanelTestAccess::calibrate_state(panel) ==
          static_cast<int>(BedMeshCalibrationState::IDLE));
}

TEST_CASE_METHOD(BedMeshRunFixture,
                 "a guided run whose calibration stored nothing hears why, with no toast",
                 "[bed_mesh_flow][bed_mesh_run]") {
    client.impl().force_next_mesh_calibration("BED_MESH_CALIBRATE", "adaptive");
    panel.calibrate_for_run(&api, hooks());
    drain();

    REQUIRE(any_sent(sent(), "BED_MESH_CALIBRATE"));
    CHECK(stored.empty());
    REQUIRE(failed.size() == 1);
    CHECK(mentions(failed[0].first, "default"));
    CHECK(failed[0].second.empty());
    CHECK(errors.empty());
    CHECK(helix::ui::BedMeshPanelTestAccess::calibrate_state(panel) ==
          static_cast<int>(BedMeshCalibrationState::IDLE));
}

TEST_CASE_METHOD(BedMeshRunFixture,
                 "a cancelled run's preparation sends nothing more once its reply arrives",
                 "[bed_mesh_flow][bed_mesh_run]") {
    SECTION("cancelled while the stored meshes are read") {
        set_bed(24.0, 0.0); // a cold bed is preheated first
        client.defer_next("printer.objects.query");
        panel.calibrate_for_run(&api, hooks());
        drain();
        REQUIRE(queries() == 1);
        REQUIRE(scripts() == 0);

        panel.end_run(BedMeshPanel::RunEnd::Cancelled);
        client.fire_deferred("printer.objects.query");
        drain();
        CHECK(scripts() == 0);
    }

    SECTION("cancelled while the preheat waits") {
        set_bed(24.0, 0.0);
        client.defer_next("printer.gcode.script");
        panel.calibrate_for_run(&api, hooks());
        drain();
        REQUIRE(mentions(client.last_send_script(), "TEMPERATURE_WAIT"));
        const int before = scripts();

        panel.end_run(BedMeshPanel::RunEnd::Cancelled);
        drain();
        const int after_cancel = scripts();
        client.fire_deferred("printer.gcode.script");
        drain();
        CHECK(scripts() == after_cancel);
        CHECK_FALSE(any_sent(sent(), "G28"));
    }

    SECTION("cancelled while homing") {
        heaters_on();
        client.defer_next("printer.gcode.script");
        panel.calibrate_for_run(&api, hooks());
        drain();
        REQUIRE(mentions(client.last_send_script(), "G28"));
        REQUIRE(queries() == 1);

        panel.end_run(BedMeshPanel::RunEnd::Cancelled);
        client.fire_deferred("printer.gcode.script");
        drain();
        CHECK(queries() == 1);
    }

    SECTION("cancelled while the probe count is read") {
        heaters_on();
        homed();
        panel.calibrate_for_run(&api, hooks());
        // The stored meshes have been read; the next query is the probe count.
        REQUIRE(queries() == 1);
        client.defer_next("printer.objects.query");
        drain();
        REQUIRE(queries() == 2);

        panel.end_run(BedMeshPanel::RunEnd::Cancelled);
        client.fire_deferred("printer.objects.query");
        drain();
        CHECK_FALSE(any_sent(sent(), "BED_MESH_CALIBRATE"));
        CHECK_FALSE(panel.calibration_command_sent());
    }

    CHECK(errors.empty());
}

TEST_CASE_METHOD(BedMeshRunFixture,
                 "a stopped run's calibration ignores what its command reports afterwards",
                 "[bed_mesh_flow][bed_mesh_run]") {
    heaters_on();
    homed();
    client.set_config_bed_mesh_probe_count(3, 3);
    client.defer_next("printer.gcode.script");
    panel.calibrate_for_run(&api, hooks());
    drain();
    REQUIRE(mentions(client.last_send_script(), "BED_MESH_CALIBRATE"));
    REQUIRE(panel.calibration_command_sent());

    panel.end_run(BedMeshPanel::RunEnd::Stopped);
    drain();
    lv_subject_t* progress = lv_xml_get_subject(nullptr, "bed_mesh_probe_progress");
    REQUIRE(progress != nullptr);
    REQUIRE(lv_subject_get_int(progress) == 0);
    const int queries_at_stop = queries();

    SECTION("a probe point") {
        client.dispatch_gcode_response("// probe at 9.998,9.998 is z=0.265669");
        drain();
        CHECK(lv_subject_get_int(progress) == 0);
    }

    SECTION("the mesh finishing") {
        client.dispatch_gcode_response("// Mesh Bed Leveling Complete");
        drain();
        CHECK(queries() == queries_at_stop);
    }

    SECTION("the command failing") {
        client.fire_deferred_error("printer.gcode.script",
                                   MoonrakerError::unknown("Printer is shutdown"));
        drain();
        CHECK(helix::ui::BedMeshPanelTestAccess::calibrate_state(panel) ==
              static_cast<int>(BedMeshCalibrationState::IDLE));
    }

    CHECK(errors.empty());
}

TEST_CASE_METHOD(BedMeshRunFixture,
                 "a guided run probes at the default bed temperature, not the intro's last pick",
                 "[bed_mesh_flow][bed_mesh_run]") {
    ScopedTemperatureController heaters(get_printer_state(), &api);
    set_nozzle(0.0);
    set_bed(24.0, 0.0);
    panel.init_subjects();
    panel.pick_heat_choice(3);
    client.force_next_gcode_dropped_response("TEMPERATURE_WAIT");
    panel.calibrate_for_run(&api, hooks());
    drain();

    CHECK(any_sent(
        sent(),
        helix::heat_wait_line("heater_bed", helix::bed_mesh::kDefaultProbeBedTempC).c_str()));
    CHECK_FALSE(any_sent(sent(), helix::heat_wait_line("heater_bed", 100).c_str()));
}

TEST_CASE_METHOD(BedMeshRunFixture, "a calibration after a cancelled run probes as usual",
                 "[bed_mesh_flow][bed_mesh_run]") {
    client.defer_next("printer.objects.query");
    panel.calibrate_for_run(&api, hooks());
    panel.end_run(BedMeshPanel::RunEnd::Cancelled);
    client.fire_deferred("printer.objects.query");
    drain();
    REQUIRE_FALSE(any_sent(sent(), "BED_MESH_CALIBRATE"));

    panel.calibrate_for_run(&api, hooks());
    drain();
    CHECK(any_sent(sent(), "BED_MESH_CALIBRATE"));
    CHECK(stored.size() == 1);
}

TEST_CASE_METHOD(LVGLTestFixture, "the mock printer's calibration runs the command it was given",
                 "[bed_mesh_flow]") {
    MoonrakerClientMock client{MoonrakerClientMock::PrinterType::VORON_24};
    helix::PrinterState state;
    state.init_subjects(false);
    MoonrakerAPIMock api(client, state);

    bool done = false;
    api.advanced().start_bed_mesh_calibrate(
        {"BED_MESH_CALIBRATE PROFILE=cold", /*self_prepares=*/false}, nullptr,
        [&done]() { done = true; }, nullptr, /*expected_probes=*/0, /*probe_samples=*/1);
    REQUIRE(advance_until([&done]() { return done; }, 20000));

    CHECK(any_sent(client.gcode_script_history(), "BED_MESH_CALIBRATE PROFILE=cold"));
    const auto& profiles = client.get_bed_mesh_profiles();
    CHECK(std::find(profiles.begin(), profiles.end(), "cold") != profiles.end());
}

TEST_CASE_METHOD(BedMeshPanelFlowFixture,
                 "only a shipped sequence is failed by a command the printer does not define",
                 "[bed_mesh_flow][cc1]") {
    SECTION("the Centauri Carbon's shipped sequence") {
        use_printer("Elegoo Centauri Carbon");
        client.force_next_gcode_console_reply("BED_MESH_CALIBRATE",
                                              "// Unknown command:\"CLEAN_NOZZLE\"");
        BedMeshPanel panel;
        panel.set_api(&api);
        panel.init_subjects();
        calibrate_as(panel, "default");
        REQUIRE(any_sent(sent(), "BED_MESH_CALIBRATE"));
        CHECK(successes.empty());
    }

    SECTION("a detected BED_MESH_CALIBRATE") {
        detect_macros({"gcode_macro BED_MESH_CALIBRATE"});
        client.force_next_gcode_console_reply("BED_MESH_CALIBRATE",
                                              "// Unknown command:\"CLEAN_NOZZLE\"");
        BedMeshPanel panel;
        panel.set_api(&api);
        panel.init_subjects();
        calibrate_as(panel, "default");
        REQUIRE(any_sent(sent(), "BED_MESH_CALIBRATE"));
        CHECK(errors.empty());
        REQUIRE(successes.size() == 1);
        CHECK(mentions(successes[0], "'default'"));
    }
}

TEST_CASE_METHOD(BedMeshPanelFlowFixture, "loading and deleting a profile quote its name",
                 "[bed_mesh_flow]") {
    BedMeshPanel panel;
    panel.set_api(&api);
    panel.init_subjects();

    SECTION("load") {
        helix::ui::BedMeshPanelTestAccess::set_profile_name(panel, 0, "PEI Sheet");
        panel.load_profile(0);
        drain();
        REQUIRE(sent().size() == 1);
        CHECK(sent()[0] == "BED_MESH_PROFILE LOAD=\"PEI Sheet\"");
    }

    SECTION("delete") {
        panel.show_delete_confirm_modal("PEI Sheet");
        panel.confirm_delete_profile();
        drain();
        REQUIRE(sent().size() == 1);
        CHECK(sent()[0] == "BED_MESH_PROFILE REMOVE=\"PEI Sheet\"");
    }
}

TEST_CASE_METHOD(BedMeshPanelFlowFixture,
                 "a name Klipper would cut short is refused before probing", "[bed_mesh_flow]") {
    BedMeshPanel panel;
    panel.set_api(&api);
    panel.init_subjects();
    panel.start_calibration();
    drain();
    panel.submit_calibration_name("cold;hot");
    drain();
    CHECK(sent().empty());
}

TEST_CASE_METHOD(BedMeshPanelFlowFixture,
                 "renaming a profile to default is refused before anything is sent",
                 "[bed_mesh_flow]") {
    BedMeshPanel panel;
    panel.set_api(&api);
    panel.init_subjects();
    panel.show_rename_modal("cold");
    panel.rename_profile_checked("default");
    drain();

    CHECK(sent().empty());
    REQUIRE(errors.size() == 1);
    CHECK(mentions(errors[0], "default"));
}

TEST_CASE_METHOD(BedMeshPanelFlowFixture,
                 "a rename whose save is refused keeps the original profile", "[bed_mesh_flow]") {
    client.force_next_gcode_console_reply(
        "BED_MESH_PROFILE SAVE=",
        "// Unable to save to profile [warm], the bed has not been probed");

    BedMeshPanel panel;
    panel.set_api(&api);
    panel.init_subjects();
    panel.show_rename_modal("cold");
    panel.rename_profile_checked("warm");
    drain();

    REQUIRE(any_sent(sent(), "BED_MESH_PROFILE SAVE=warm")); // the save was attempted
    CHECK_FALSE(any_sent(sent(), "REMOVE"));
    REQUIRE(errors.size() == 1);
    CHECK(mentions(errors[0], "warm"));
}

// Dialogs: the real calibrate and confirmation modals, built from their XML

namespace {

class BedMeshDialogFixture : public LVGLUITestFixture {
  public:
    MoonrakerClientMock client{MoonrakerClientMock::PrinterType::VORON_24};
    MoonrakerAPI api{client, get_printer_state()};
    BedMeshPanel panel;

    BedMeshDialogFixture() {
        panel.set_api(&api);
        set_moonraker_api(nullptr); // only panel.set_api() reaches the mock
        StandardMacros::instance().init(helix::PrinterDiscovery{}, "");
        // The dialog binds the panel's calibration subjects by name.
        panel.init_subjects();
        client.clear_gcode_script_history();
    }
    ~BedMeshDialogFixture() override {
        while (lv_obj_t* top = Modal::get_top()) {
            Modal::hide(top);
            settle();
        }
        settle();
    }

    /// Let a close finish: the deferred widget delete and any dismissal report.
    void settle() {
        drain();
        process_lvgl(50);
        drain();
    }

    /// The printer stores default and adaptive, as the mock starts, plus @p extra.
    void store_profiles_on_printer(std::initializer_list<const char*> extra) {
        api.execute_gcode("BED_MESH_PROFILE LOAD=default", nullptr, nullptr);
        for (const char* name : extra) {
            api.execute_gcode(std::string("BED_MESH_PROFILE SAVE=") + name, nullptr, nullptr);
        }
        settle();
        client.clear_gcode_script_history();
        const auto stored = api.advanced().get_bed_mesh_profiles();
        REQUIRE(std::find(stored.begin(), stored.end(), "default") != stored.end());
    }

    static void tap_backdrop(lv_obj_t* dialog) {
        lv_obj_t* backdrop = ModalStack::instance().backdrop_for(dialog);
        REQUIRE(backdrop != nullptr);
        lv_obj_send_event(backdrop, LV_EVENT_CLICKED, nullptr);
    }

    static void press_esc(lv_obj_t* dialog) {
        lv_obj_t* backdrop = ModalStack::instance().backdrop_for(dialog);
        REQUIRE(backdrop != nullptr);
        uint32_t key = LV_KEY_ESC;
        lv_obj_send_event(backdrop, LV_EVENT_KEY, &key);
    }

    static void click(lv_obj_t* dialog, const char* button) {
        lv_obj_t* btn = lv_obj_find_by_name(dialog, button);
        REQUIRE(btn != nullptr);
        lv_obj_send_event(btn, LV_EVENT_CLICKED, nullptr);
    }

    /// The calibrate dialog's profile name field.
    static lv_obj_t* name_field(lv_obj_t* dialog) {
        REQUIRE(dialog != nullptr);
        lv_obj_t* field = lv_obj_find_by_name(dialog, "calibrate_profile_name_input");
        REQUIRE(field != nullptr);
        return field;
    }

    const std::vector<std::string>& sent() const {
        return client.gcode_script_history();
    }
};

} // namespace

TEST_CASE_METHOD(BedMeshDialogFixture, "an open panel reads the printer it was handed",
                 "[bed_mesh_flow]") {
    store_profiles_on_printer({});
    REQUIRE(panel.create(test_screen()) != nullptr);
    auto row = [](const char* field) {
        const std::string key = std::string("bed_mesh_profile_0_") + field;
        return lv_xml_get_subject(nullptr, key.c_str());
    };
    auto name = [&] { return std::string(lv_subject_get_string(row("name"))); };

    // Opening fills the list from the panel's API, ranges included.
    CHECK(name() == api.advanced().get_bed_mesh_profiles()[0]);
    CHECK(std::string(lv_subject_get_string(row("range"))) != "0.000");

    // A printer update refills it through the panel's subscription.
    lv_subject_set_string(row("name"), "");
    api.execute_gcode("BED_MESH_PROFILE SAVE=late", nullptr, nullptr);
    settle();
    CHECK(name() == api.advanced().get_bed_mesh_profiles()[0]);

    // Coming back to the panel does too.
    lv_subject_set_string(row("name"), "");
    panel.on_activate();
    settle();
    CHECK(name() == api.advanced().get_bed_mesh_profiles()[0]);
}

TEST_CASE_METHOD(BedMeshDialogFixture, "dismissing the naming dialog leaves Probe working",
                 "[bed_mesh_flow][bed_mesh_dialog]") {
    panel.start_calibration();
    settle();
    lv_obj_t* dialog = Modal::get_top();
    REQUIRE(dialog != nullptr);

    SECTION("by a backdrop tap") {
        tap_backdrop(dialog);
    }
    SECTION("by ESC") {
        press_esc(dialog);
    }
    settle();
    REQUIRE(Modal::get_top() == nullptr);

    panel.start_calibration();
    settle();
    CHECK(Modal::get_top() != nullptr);
    CHECK(sent().empty());
}

TEST_CASE_METHOD(BedMeshDialogFixture,
                 "the name typed into the dialog is the profile the mesh is probed into",
                 "[bed_mesh_flow][bed_mesh_dialog]") {
    panel.start_calibration();
    settle();
    lv_obj_t* field = name_field(Modal::get_top());
    CHECK(std::string(lv_textarea_get_text(field)) == "default");

    lv_textarea_set_text(field, "cold");
    panel.submit_calibration_name_field();
    settle();

    const long mesh = first_sent(sent(), "BED_MESH_CALIBRATE");
    REQUIRE(mesh >= 0);
    CHECK(mentions(sent()[mesh], "PROFILE=cold"));
}

TEST_CASE_METHOD(BedMeshDialogFixture, "the naming dialog opens on default every time",
                 "[bed_mesh_flow][bed_mesh_dialog]") {
    panel.start_calibration();
    settle();
    lv_textarea_set_text(name_field(Modal::get_top()), "cold");

    // Its Cancel button.
    panel.hide_all_modals();
    settle();
    REQUIRE(Modal::get_top() == nullptr);

    panel.start_calibration();
    settle();
    CHECK(std::string(lv_textarea_get_text(name_field(Modal::get_top()))) == "default");
}

TEST_CASE_METHOD(BedMeshDialogFixture, "keeping the name default replaces that mesh without asking",
                 "[bed_mesh_flow][bed_mesh_dialog]") {
    store_profiles_on_printer({});
    panel.start_calibration();
    settle();
    lv_obj_t* naming = Modal::get_top();

    panel.submit_calibration_name("default");
    settle();

    CHECK(any_sent(sent(), "BED_MESH_CALIBRATE"));
    CHECK(Modal::get_top() != naming); // no Replace dialog in its place
}

TEST_CASE_METHOD(BedMeshDialogFixture, "replacing any other stored profile asks first",
                 "[bed_mesh_flow][bed_mesh_dialog]") {
    store_profiles_on_printer({"cold"});
    panel.start_calibration();
    settle();
    lv_obj_t* naming = Modal::get_top();
    REQUIRE(naming != nullptr);

    panel.submit_calibration_name("cold");
    settle();
    lv_obj_t* confirm = Modal::get_top();
    REQUIRE(confirm != nullptr);
    REQUIRE(confirm != naming);
    REQUIRE_FALSE(any_sent(sent(), "BED_MESH_CALIBRATE"));

    SECTION("Replace probes into it") {
        click(confirm, "btn_primary");
        settle();
        const long mesh = first_sent(sent(), "BED_MESH_CALIBRATE");
        REQUIRE(mesh >= 0);
        CHECK(mentions(sent()[mesh], "PROFILE=cold"));
    }

    SECTION("Cancel goes back to the name and forgets the replacement") {
        click(confirm, "btn_secondary");
        settle();
        CHECK(Modal::get_top() == naming);
        // Nothing is left pending for a later answer to act on.
        panel.confirm_overwrite();
        settle();
        CHECK_FALSE(any_sent(sent(), "BED_MESH_CALIBRATE"));
    }

    SECTION("a dismissal is a Cancel") {
        tap_backdrop(confirm);
        settle();
        CHECK(Modal::get_top() == naming);
        panel.confirm_overwrite();
        settle();
        CHECK_FALSE(any_sent(sent(), "BED_MESH_CALIBRATE"));
    }
}

namespace {

/// Whether any label under @p obj shows text containing @p needle.
bool shows_text(lv_obj_t* obj, const char* needle) {
    if (lv_obj_check_type(obj, &lv_label_class) &&
        std::string(lv_label_get_text(obj)).find(needle) != std::string::npos) {
        return true;
    }
    for (uint32_t i = 0; i < lv_obj_get_child_count(obj); ++i) {
        if (shows_text(lv_obj_get_child(obj, static_cast<int32_t>(i)), needle)) {
            return true;
        }
    }
    return false;
}

} // namespace

TEST_CASE_METHOD(BedMeshDialogFixture,
                 "a command that stores in default first asks before replacing default",
                 "[bed_mesh_flow][bed_mesh_dialog]") {
    store_profiles_on_printer({"cold"});
    detect_macros_in({"gcode_macro G29"});
    panel.start_calibration();
    settle();
    lv_obj_t* naming = Modal::get_top();
    REQUIRE(naming != nullptr);

    SECTION("under a new name") {
        panel.submit_calibration_name("warm");
        settle();
        lv_obj_t* confirm = Modal::get_top();
        REQUIRE(confirm != naming);
        CHECK(shows_text(confirm, "'default'"));
        CHECK_FALSE(any_sent(sent(), "G29"));

        click(confirm, "btn_primary");
        settle();
        CHECK(any_sent(sent(), "G29"));
    }

    SECTION("under a stored name, both in one question") {
        panel.submit_calibration_name("cold");
        settle();
        lv_obj_t* confirm = Modal::get_top();
        REQUIRE(confirm != naming);
        CHECK(shows_text(confirm, "'cold'"));
        CHECK(shows_text(confirm, "'default'"));
        CHECK_FALSE(any_sent(sent(), "G29"));
    }

    SECTION("as default itself") {
        panel.submit_calibration_name("default");
        settle();
        CHECK(Modal::get_top() != naming);
        CHECK(any_sent(sent(), "G29"));
    }
}

TEST_CASE_METHOD(BedMeshPanelFlowFixture,
                 "a finished standalone mesh calibration is recorded as run",
                 "[bed_mesh_flow][history]") {
    auto& history = helix::calibration::CalibrationHistory::instance();
    history.clear();
    set_bed(24.0, 0.0);

    BedMeshPanel panel;
    panel.set_api(&api);
    panel.init_subjects();
    REQUIRE(history.entry("bed_mesh") == nullptr);
    calibrate_as(panel, "cold");

    REQUIRE(successes.size() == 1); // the flow reached its end
    const auto* entry = history.entry("bed_mesh");
    REQUIRE(entry != nullptr);
    CHECK(entry->values.value("profile", "") == "cold");
    history.clear();
}
