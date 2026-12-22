// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../helix_test_fixture.h"
#include "../test_helpers/printer_state_test_access.h"
#include "../test_helpers/sensors_forget.h"
#include "../ui_test_utils.h"
#include "app_globals.h"
#include "core/update_queue.h"
#include "moonraker_client.h"
#include "moonraker_status_notification.h"
#include "pause_descriptor.h"
#include "printer_capabilities_state.h"
#include "printer_discovery.h"
#include "printer_fan_state.h"
#include "printer_motion_state.h"
#include "printer_network_state.h"
#include "printer_print_state.h"
#include "printer_state.h"
#include "printer_temperature_state.h"
#include "settings_manager.h"
#include "temperature_sensor_manager.h"

#include <optional>
#include <string>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using helix::test::SensorsForget;

using namespace helix;
using namespace helix::ui;
using Catch::Approx;

namespace {

/// The process-wide PrinterState, reset and with its subjects initialised
/// without XML registration.
PrinterState& fresh_state() {
    lv_init_safe();
    PrinterState& state = get_printer_state();
    PrinterStateTestAccess::reset(state);
    state.init_subjects(false);
    return state;
}

} // namespace

/// The process-wide PrinterState with its subjects initialized and registered.
struct InitedPrinterState {
    PrinterState& state = (lv_init_safe(), get_printer_state());
    InitedPrinterState() {
        state.init_subjects();
    }
    // The singletons every case starts with observe this PrinterState deferred, so a
    // change the test makes leaves their updates queued; they run here, while the
    // state they read is still up.
    ~InitedPrinterState() {
        helix::ui::UpdateQueue::instance().drain_until_empty();
    }
};

// Temperature Update Tests
// Note: Subjects store temperatures in decidegrees (temp * 10) for 0.1°C resolution.

TEST_CASE("PrinterState: temperatures from status are stored in decidegrees",
          "[state][temp][edge]") {
    using Getter = lv_subject_t* (PrinterTemperatureState::*)();
    struct Row {
        const char* label;
        const char* object;
        const char* field;
        double value;
        Getter subject;
        int expected;
    };
    const Row rows[] = {
        {"extruder temperature", "extruder", "temperature", 205.3,
         &PrinterTemperatureState::get_active_extruder_temp_subject, 2053},
        {"extruder target", "extruder", "target", 210.0,
         &PrinterTemperatureState::get_active_extruder_target_subject, 2100},
        {"bed temperature", "heater_bed", "temperature", 60.5,
         &PrinterTemperatureState::get_bed_temp_subject, 605},
        {"bed target", "heater_bed", "target", 60.0,
         &PrinterTemperatureState::get_bed_target_subject, 600},
        // A tenth either side of a whole degree is kept, not rounded away.
        {"205.4", "extruder", "temperature", 205.4,
         &PrinterTemperatureState::get_active_extruder_temp_subject, 2054},
        {"205.6", "extruder", "temperature", 205.6,
         &PrinterTemperatureState::get_active_extruder_temp_subject, 2056},
        {"210.0", "extruder", "temperature", 210.0,
         &PrinterTemperatureState::get_active_extruder_temp_subject, 2100},
    };
    for (const auto& row : rows) {
        DYNAMIC_SECTION(row.label) {
            PrinterState& state = fresh_state();
            state.update_from_status(json{{row.object, {{row.field, row.value}}}});
            CHECK(lv_subject_get_int((state.temperature_state().*row.subject)()) == row.expected);
        }
    }
}

TEST_CASE("PrinterState: print_stats messages decode a firmware error envelope",
          "[state][pause][firmware_error_envelope]") {
    PrinterState& state = fresh_state();

    json status = {
        {"print_stats",
         {{"state", "error"},
          {"message",
           R"({"coded": "0003-0522-0002-0008", "msg":"Lost communication with MCU 'e0'"})"},
          {"exception",
           {{"id", 522},
            {"code", 8},
            {"message", R"(Halted: {"code":"key9001","msg":"MCU shutdown"})"}}}}}};
    state.update_from_status(status);

    REQUIRE(std::string(lv_subject_get_string(state.print_state().get_print_message_subject())) ==
            "Lost communication with MCU 'e0'");
    REQUIRE(state.print_state().get_print_exception_message() == "Halted: MCU shutdown");

    // Plain prose is untouched.
    state.update_from_status(json{{"print_stats", {{"message", "Runout Detected"}}}});
    REQUIRE(std::string(lv_subject_get_string(state.print_state().get_print_message_subject())) ==
            "Runout Detected");
}

TEST_CASE("pause_descriptor::read: silence, an empty descriptor and a populated one",
          "[state][pause]") {
    using helix::pause_descriptor::read;
    CHECK_FALSE(read(json{{"state", "paused"}}).has_value());
    CHECK_FALSE(read(json{{"exception", nullptr}}).has_value());

    auto cleared = read(json{{"exception", json::object()}});
    REQUIRE(cleared.has_value());
    CHECK(cleared->id == -1);
    CHECK(cleared->code == -1);
    CHECK(cleared->message.empty());
    CHECK_FALSE(helix::pause_descriptor::frame_carries_cause(json{{"exception", json::object()}}));

    const json populated = {
        {"exception", {{"id", 532}, {"code", 1}, {"message", "detected dirty bed"}}}};
    auto cause = read(populated);
    REQUIRE(cause.has_value());
    CHECK(cause->id == 532);
    CHECK(cause->code == 1);
    CHECK(cause->message == "detected dirty bed");
    CHECK(helix::pause_descriptor::frame_carries_cause(populated));

    auto partial = read(json{{"exception", {{"id", "x"}, {"message", 7}}}});
    REQUIRE(partial.has_value());
    CHECK(partial->id == -1);
    CHECK(partial->message.empty());
}

TEST_CASE("PrinterState: print_stats.exception belongs to the pause it explains",
          "[state][progress][pause]") {
    PrinterState& state = fresh_state();
    const json dirty_bed = {{"id", 532}, {"code", 1}, {"message", "detected dirty bed"}};
    auto frame = [&state](const json& print_stats) {
        state.update_from_status(json{{"print_stats", print_stats}});
    };
    auto id = [&state]() { return state.print_state().get_print_exception_id(); };

    // The shape a Snapmaker U1 sends on a runout (#991).
    frame({{"state", "paused"},
           {"exception",
            {{"id", 523}, {"index", 1}, {"code", 0}, {"message", "e1_filament runout"}}}});
    CHECK(id() == 523);
    CHECK(state.print_state().get_print_exception_code() == 0);
    CHECK(state.print_state().get_print_exception_message() == "e1_filament runout");

    // A frame without the key, or with a subscription null, changes nothing.
    frame({{"print_duration", 1.0}});
    frame({{"exception", nullptr}});
    CHECK(id() == 523);

    frame({{"exception", json::object()}});
    CHECK(id() == -1);
    CHECK(state.print_state().get_print_exception_code() == -1);
    CHECK(state.print_state().get_print_exception_message().empty());

    // Latched while printing and followed by other frames: the later pause is a plain one.
    frame({{"state", "printing"}});
    frame({{"exception", dirty_bed}});
    frame({{"print_duration", 12.0}});
    frame({{"print_duration", 13.0}});
    frame({{"state", "paused"}});
    CHECK(id() == -1);
    CHECK(state.print_state().get_print_exception_code() == -1);

    // It arrives after the pause, then a resume clears it.
    frame({{"exception", dirty_bed}});
    CHECK(id() == 532);
    frame({{"state", "printing"}});
    CHECK(id() == -1);

    // In the frame just before the pause.
    frame({{"exception", dirty_bed}});
    frame({{"state", "paused"}});
    CHECK(id() == 532);

    // In the pause's own frame.
    frame({{"state", "printing"}});
    frame({{"state", "paused"}, {"exception", dirty_bed}});
    CHECK(id() == 532);
}

TEST_CASE("PrinterState: navigation is enabled only when connected and Klipper is ready",
          "[characterization][network][nav_buttons][was_connected]") {
    struct Row {
        ConnectionState connection;
        KlippyState klippy;
        int enabled;
        bool ever_connected;
    };
    const Row rows[] = {
        {ConnectionState::CONNECTED, KlippyState::READY, 1, true},
        {ConnectionState::DISCONNECTED, KlippyState::READY, 0, false},
        {ConnectionState::CONNECTING, KlippyState::READY, 0, false},
        {ConnectionState::RECONNECTING, KlippyState::READY, 0, false},
        {ConnectionState::CONNECTED, KlippyState::STARTUP, 0, true},
        {ConnectionState::CONNECTED, KlippyState::SHUTDOWN, 0, true},
        {ConnectionState::CONNECTED, KlippyState::ERROR, 0, true},
    };
    for (const auto& row : rows) {
        CAPTURE(static_cast<int>(row.connection), static_cast<int>(row.klippy));
        PrinterState& state = fresh_state();
        auto& network = state.network_state();
        CHECK(std::string(lv_subject_get_string(
                  network.get_printer_connection_message_subject())) == "Disconnected");
        CHECK(lv_subject_get_int(network.get_nav_buttons_enabled_subject()) == 0);
        CHECK_FALSE(network.was_ever_connected());

        network.set_printer_connection_state_internal(static_cast<int>(row.connection), "msg");
        state.set_klippy_state_sync(row.klippy);
        CHECK(lv_subject_get_int(network.get_nav_buttons_enabled_subject()) == row.enabled);
        CHECK(network.was_ever_connected() == row.ever_connected);
    }

    // was_ever_connected outlives the connection, and a printer switch forgets it.
    PrinterState& state = fresh_state();
    auto& network = state.network_state();
    for (auto connection : {ConnectionState::CONNECTED, ConnectionState::RECONNECTING,
                            ConnectionState::FAILED, ConnectionState::DISCONNECTED}) {
        network.set_printer_connection_state_internal(static_cast<int>(connection), "msg");
        CHECK(network.was_ever_connected());
    }
    state.deinit_subjects();
    state.init_subjects(false);
    CHECK_FALSE(network.was_ever_connected());
}

TEST_CASE_METHOD(InitedPrinterState, "PrinterState: Complete printing state update",
                 "[state][integration]") {
    json notification = {
        {"method", "notify_status_update"},
        {"params",
         {{{"extruder", {{"temperature", 210.5}, {"target", 210.0}}},
           {"heater_bed", {{"temperature", 60.2}, {"target", 60.0}}},
           {"virtual_sdcard", {{"progress", 0.67}}},
           {"print_stats", {{"state", "printing"}, {"filename", "model.gcode"}}},
           {"toolhead", {{"position", {125.0, 87.0, 45.0, 1234.0}}, {"homed_axes", "xyz"}}},
           {"gcode_move", {{"speed_factor", 1.0}, {"extrude_factor", 1.0}}},
           {"fan", {{"speed", 0.5}}}},
          1234567890.0}}};

    state.update_from_status(notification["params"][0]);

    // Verify all values updated correctly (temps stored as decidegrees)
    REQUIRE(lv_subject_get_int(state.temperature_state().get_active_extruder_temp_subject()) ==
            2105);
    REQUIRE(lv_subject_get_int(state.temperature_state().get_active_extruder_target_subject()) ==
            2100);
    REQUIRE(lv_subject_get_int(state.temperature_state().get_bed_temp_subject()) == 602);
    REQUIRE(lv_subject_get_int(state.temperature_state().get_bed_target_subject()) == 600);
    REQUIRE(lv_subject_get_int(state.print_state().get_print_progress_subject()) == 67);
    REQUIRE(std::string(lv_subject_get_string(state.print_state().get_print_state_subject())) ==
            "printing");
    REQUIRE(std::string(lv_subject_get_string(state.print_state().get_print_filename_subject())) ==
            "model.gcode");
    // Positions are stored as centimillimeters (×100) for 0.01mm precision
    REQUIRE(lv_subject_get_int(state.motion_state().get_position_x_subject()) == 12500); // 125.0mm
    REQUIRE(lv_subject_get_int(state.motion_state().get_position_y_subject()) == 8700);  // 87.0mm
    REQUIRE(lv_subject_get_int(state.motion_state().get_position_z_subject()) == 4500);  // 45.0mm
    REQUIRE(std::string(lv_subject_get_string(state.motion_state().get_homed_axes_subject())) ==
            "xyz");
    REQUIRE(lv_subject_get_int(state.motion_state().get_speed_factor_subject()) == 100);
    REQUIRE(lv_subject_get_int(state.motion_state().get_flow_factor_subject()) == 100);
    REQUIRE(lv_subject_get_int(state.fan_state().get_fan_speed_subject()) == 50);
}

// PrintJobState Enum Tests

TEST_CASE("PrintJobState: Enum values match expected integers", "[state][enum]") {
    // These values are documented and must not change for backward compatibility
    REQUIRE(static_cast<int>(PrintJobState::STANDBY) == 0);
    REQUIRE(static_cast<int>(PrintJobState::PRINTING) == 1);
    REQUIRE(static_cast<int>(PrintJobState::PAUSED) == 2);
    REQUIRE(static_cast<int>(PrintJobState::COMPLETE) == 3);
    REQUIRE(static_cast<int>(PrintJobState::CANCELLED) == 4);
    REQUIRE(static_cast<int>(PrintJobState::ERROR) == 5);
}

// KlippyState Tests

TEST_CASE("PrinterState: webhooks.state drives the klippy state", "[state][klippy][webhooks]") {
    PrinterState& state = fresh_state();
    // In order: each row starts from the state the one above left.
    const std::pair<const char*, KlippyState> rows[] = {
        {"startup", KlippyState::STARTUP},     {"ready", KlippyState::READY},
        {"shutdown", KlippyState::SHUTDOWN},   {"error", KlippyState::ERROR},
        {"unknown_state", KlippyState::ERROR}, // unrecognized: left as it was
    };
    for (const auto& [wire, expected] : rows) {
        INFO(wire);
        state.update_from_status(json{{"webhooks", {{"state", wire}}}});
        CHECK(lv_subject_get_int(state.network_state().get_klippy_state_subject()) ==
              static_cast<int>(expected));
    }
}

// Kinematics / Bed Moves Tests

TEST_CASE("PrinterState: set_kinematics sets bed-moves, per-axis homing and belt compare",
          "[state][kinematics]") {
    // CoreXY without QGL carries Z on the bed; the others move the gantry or effector. A delta
    // cannot home one axis, and only a true CoreXY belt path has diagonals to compare.
    struct Row {
        const char* kinematics;
        int bed_moves;
        int xyz_homing;
        int belt_compare;
    };
    const Row rows[] = {
        {"corexy", 1, 1, 1},    {"limited_corexy", 1, 1, 1},    {"hybrid_corexy", 1, 1, 0},
        {"cartesian", 0, 1, 0}, {"limited_cartesian", 0, 1, 0}, {"corexz", 0, 1, 0},
        {"delta", 0, 0, 0},     {"rotary_delta", 0, 0, 0},
    };
    for (const auto& row : rows) {
        INFO(row.kinematics);
        PrinterState& state = fresh_state();
        auto& caps = state.capabilities_state();
        // Each starts from a kinematics with the opposite bed answer, so the setter has to move it.
        state.set_kinematics(row.bed_moves ? "delta" : "corexy");
        state.set_kinematics(row.kinematics);
        CHECK(lv_subject_get_int(caps.subject(Capability::BedMoves)) == row.bed_moves);
        CHECK(lv_subject_get_int(caps.subject(Capability::HasIndividualXyzHoming)) ==
              row.xyz_homing);
        CHECK(lv_subject_get_int(caps.subject(Capability::SupportsBeltCompare)) ==
              row.belt_compare);
    }
}

namespace {
std::string firmware_name_subject_text() {
    lv_subject_t* s = lv_xml_get_subject(nullptr, "klipper_firmware_name");
    REQUIRE(s != nullptr);
    return lv_subject_get_string(s);
}
} // namespace

TEST_CASE("PrinterState::set_hardware publishes the firmware name", "[state][hardware][firmware]") {
    SensorsForget forget;
    lv_init_safe();
    PrinterState& state = get_printer_state();
    PrinterStateTestAccess::reset(state);
    state.init_subjects(true);

    SECTION("Kalico") {
        PrinterDiscovery hw;
        hw.set_is_kalico(true);
        state.set_hardware(std::move(hw));
        REQUIRE(firmware_name_subject_text() == "Kalico");
    }

    SECTION("Klipper") {
        PrinterDiscovery hw;
        state.set_hardware(std::move(hw));
        REQUIRE(firmware_name_subject_text() == "Klipper");
    }
}

TEST_CASE("PrinterState: Kinematics update from cartesian notification",
          "[state][kinematics][ui]") {
    PrinterState& state = fresh_state();

    // First set to corexy (bed moves)
    state.set_kinematics("corexy");
    REQUIRE(lv_subject_get_int(state.capabilities_state().subject(Capability::BedMoves)) == 1);

    // Update to cartesian via notification
    nlohmann::json notification = {
        {"method", "notify_status_update"},
        {"params",
         {{{"toolhead", {{"kinematics", "cartesian"}, {"position", {0.0, 0.0, 0.0, 0.0}}}}}, 0.0}}};
    state.update_from_status(notification["params"][0]);

    // Should now be gantry-moves
    REQUIRE(lv_subject_get_int(state.capabilities_state().subject(Capability::BedMoves)) == 0);
}

// Active Extruder / toolhead.extruder Parsing Tests

TEST_CASE("PrinterState: toolhead.extruder updates active extruder subjects",
          "[state][temp][active-extruder]") {
    PrinterState& state = fresh_state();

    // Set up two extruders
    state.temperature_state().init_extruders({"extruder", "extruder1"});

    // Set initial temperatures for both extruders
    json status1 = {{"extruder", {{"temperature", 200.0}, {"target", 210.0}}},
                    {"extruder1", {{"temperature", 150.0}, {"target", 160.0}}}};
    state.update_from_status(status1);

    // Active extruder defaults to "extruder" — verify those are the active values
    REQUIRE(lv_subject_get_int(state.temperature_state().get_active_extruder_temp_subject()) ==
            2000);
    REQUIRE(lv_subject_get_int(state.temperature_state().get_active_extruder_target_subject()) ==
            2100);

    // Now switch active extruder via toolhead.extruder
    json status2 = {{"toolhead", {{"extruder", "extruder1"}}}};
    state.update_from_status(status2);

    // Active subjects should now reflect extruder1's values
    REQUIRE(state.temperature_state().active_extruder_name() == "extruder1");
    REQUIRE(lv_subject_get_int(state.temperature_state().get_active_extruder_temp_subject()) ==
            1500);
    REQUIRE(lv_subject_get_int(state.temperature_state().get_active_extruder_target_subject()) ==
            1600);
}

TEST_CASE("PrinterState: toolhead.extruder with unknown name keeps previous active",
          "[state][temp][active-extruder]") {
    PrinterState& state = fresh_state();

    state.temperature_state().init_extruders({"extruder"});

    json status = {{"extruder", {{"temperature", 205.0}, {"target", 210.0}}}};
    state.update_from_status(status);

    // Try to set unknown extruder — should be ignored
    json status2 = {{"toolhead", {{"extruder", "extruder_bogus"}}}};
    state.update_from_status(status2);

    // Active extruder should still be "extruder"
    REQUIRE(state.temperature_state().active_extruder_name() == "extruder");
    REQUIRE(lv_subject_get_int(state.temperature_state().get_active_extruder_temp_subject()) ==
            2050);
}

// set_hardware(): a chamber assignment counts only while Klipper reports the object it names

namespace {

/// Puts both chamber assignments back to "auto" however the case exits: the
/// SettingsManager singleton outlives every test in the shard.
struct ChamberAssignmentsRestore {
    ~ChamberAssignmentsRestore() {
        auto& settings = helix::SettingsManager::instance();
        settings.set_chamber_heater_assignment("auto");
        settings.set_chamber_sensor_assignment("auto");
    }
};

/// The name a model preset seeds for its family's chamber heater before the
/// wizard runs, and so before anything has checked the printer has one.
constexpr const char* kPresetChamberHeater = "heater_generic chamber_heater";

/// A chamber sensor name an older model preset seeded, still saved on a printer
/// whose configuration names its chamber sensor differently.
constexpr const char* kStaleChamberSensor = "temperature_sensor box";

/// The heaters and sensors of @p objects, plus an extruder and bed.
PrinterDiscovery discovered_objects(const std::vector<const char*>& objects) {
    nlohmann::json list = {"extruder", "heater_bed"};
    for (const char* object : objects) {
        list.push_back(object);
    }
    PrinterDiscovery hw;
    hw.parse_objects(list);
    return hw;
}

/// The PrinterState singleton as a fresh session finds it: the assignments are
/// loaded and no discovery has landed yet.
PrinterState& state_before_discovery(const char* heater_assignment,
                                     const char* sensor_assignment = "auto") {
    PrinterState& state = fresh_state();

    auto& settings = helix::SettingsManager::instance();
    settings.init_subjects();
    settings.set_chamber_sensor_assignment(sensor_assignment);
    settings.set_chamber_heater_assignment(heater_assignment);
    return state;
}

int has_chamber_heater(PrinterState& state) {
    return lv_subject_get_int(state.capabilities_state().subject(Capability::HasChamberHeater));
}

int has_chamber_sensor(PrinterState& state) {
    return lv_subject_get_int(PrinterStateTestAccess::has_chamber_sensor_subject(state));
}

/// A sensor's role, or nothing when the manager is not tracking that object.
std::optional<helix::sensors::TemperatureSensorRole>
role_of(helix::sensors::TemperatureSensorManager& sensors, const std::string& klipper_name) {
    for (const auto& sensor : sensors.get_sensors_sorted()) {
        if (sensor.klipper_name == klipper_name) {
            return std::optional<helix::sensors::TemperatureSensorRole>(sensor.role);
        }
    }
    return std::optional<helix::sensors::TemperatureSensorRole>{};
}

} // namespace

TEST_CASE("PrinterState::set_hardware resolves the chamber heater and sensor",
          "[state][hardware][chamber][regression]") {
    using helix::sensors::TemperatureSensorManager;
    using helix::sensors::TemperatureSensorRole;

    struct Row {
        const char* name;
        const char* heater_setting;
        const char* sensor_setting;
        std::vector<const char*> objects;
        const char* heater; ///< nullptr: not checked
        const char* sensor;
        const char* chamber_role; ///< holds the sensor list's chamber role afterwards, or nullptr
        const char* released;     ///< discovery classified it chamber; it must give the role up
    };
    const char* const fan = "temperature_fan chamber_exhaust_fans";
    const Row rows[] = {
        {"discovered sensor",
         "auto",
         "auto",
         {"temperature_sensor chamber"},
         "",
         "temperature_sensor chamber",
         nullptr,
         nullptr},
        {"a heater supplies the reading",
         "auto",
         "auto",
         {"heater_generic chamber", "temperature_sensor chamber"},
         "heater_generic chamber",
         "",
         nullptr,
         nullptr},
        {"'none' wins over both",
         "none",
         "none",
         {"temperature_sensor chamber", "heater_generic chamber"},
         "",
         "",
         nullptr,
         nullptr},
        {"preset heater missing: the chamber fan",
         kPresetChamberHeater,
         "auto",
         {"temperature_fan chamber_fan", "temperature_sensor chamber_temp"},
         "temperature_fan chamber_fan",
         "",
         nullptr,
         nullptr},
        {"preset heater missing, no fan: no heater",
         kPresetChamberHeater,
         "auto",
         {"temperature_sensor chamber_temp"},
         "",
         "temperature_sensor chamber_temp",
         nullptr,
         nullptr},
        {"preset heater missing: discovery's heater",
         kPresetChamberHeater,
         "auto",
         {"heater_generic chamber"},
         "heater_generic chamber",
         "",
         nullptr,
         nullptr},
        {"preset heater present",
         kPresetChamberHeater,
         "auto",
         {kPresetChamberHeater, "temperature_fan chamber_fan"},
         kPresetChamberHeater,
         "",
         nullptr,
         nullptr},
        {"a named heater no chamber keyword matches",
         "heater_generic ptc_heater",
         "auto",
         {"heater_generic ptc_heater"},
         "heater_generic ptc_heater",
         "",
         nullptr,
         nullptr},
        // An Elegoo Centauri Carbon on COSMOS: one chamber sensor, no chamber heater or fan.
        {"stale sensor name: discovery's sensor",
         "auto",
         kStaleChamberSensor,
         {"temperature_sensor chamber", "temperature_sensor mcu_toolhead",
          "temperature_fan mainboard"},
         "",
         "temperature_sensor chamber",
         "temperature_sensor chamber",
         nullptr},
        {"stale sensor name, no chamber sensor",
         "auto",
         kStaleChamberSensor,
         {"temperature_sensor mcu_toolhead", "temperature_fan mainboard"},
         "",
         "",
         nullptr,
         nullptr},
        {"stale override leaves the chamber to its heater",
         "auto",
         "temperature_sensor chamber_temp",
         {"heater_generic chamber_heater", fan, "temperature_sensor mcu_temp"},
         "heater_generic chamber_heater",
         "",
         nullptr,
         fan},
        {"auto: a chamber fan stays its own sensor",
         "auto",
         "auto",
         {"heater_generic chamber_heater", fan, "temperature_sensor mcu_temp"},
         "heater_generic chamber_heater",
         "",
         nullptr,
         fan},
        {"a reported override beats discovery",
         "auto",
         "temperature_sensor external_bme",
         {fan, "temperature_sensor external_bme"},
         nullptr,
         "temperature_sensor external_bme",
         "temperature_sensor external_bme",
         fan},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        ChamberAssignmentsRestore restore;
        SensorsForget forget;
        PrinterState& state = state_before_discovery(row.heater_setting, row.sensor_setting);
        auto& sensors = TemperatureSensorManager::instance();
        sensors.init_subjects();

        // Hardware discovery hands the manager the sensors before PrinterState sees them.
        PrinterDiscovery hw = discovered_objects(row.objects);
        sensors.discover(hw);
        if (row.released) {
            REQUIRE(role_of(sensors, row.released) == TemperatureSensorRole::CHAMBER);
        }
        state.set_hardware(std::move(hw));

        if (row.heater) {
            CHECK(state.temperature_state().chamber_heater_name() == row.heater);
            CHECK(has_chamber_heater(state) == (*row.heater ? 1 : 0));
        }
        CHECK(state.temperature_state().chamber_sensor_name() == row.sensor);
        CHECK(has_chamber_sensor(state) == (*row.sensor ? 1 : 0));
        if (row.chamber_role) {
            CHECK(role_of(sensors, row.chamber_role) == TemperatureSensorRole::CHAMBER);
        }
        if (row.released) {
            CHECK(role_of(sensors, row.released) != TemperatureSensorRole::CHAMBER);
        }
        if (std::string(row.sensor) == "temperature_sensor chamber") {
            state.update_from_status(
                json{{"temperature_sensor chamber", {{"temperature", 30.87}}}});
            // Decidegrees, truncated.
            CHECK(lv_subject_get_int(state.temperature_state().get_chamber_temp_subject()) == 308);
        }
    }
}

TEST_CASE("PrinterState: the chamber follows each discovery, never the saved assignment",
          "[state][hardware][chamber]") {
    SensorsForget forget;
    ChamberAssignmentsRestore restore;
    PrinterState& state =
        state_before_discovery(kPresetChamberHeater, "temperature_sensor external_bme");
    lv_subject_t* presence = state.capabilities_state().subject(Capability::HasChamberHeater);

    // Every value the capability takes from here on, including ones set and
    // replaced inside a single call.
    std::vector<int> seen;
    lv_observer_t* observer = lv_subject_add_observer(
        presence,
        [](lv_observer_t* obs, lv_subject_t* subject) {
            static_cast<std::vector<int>*>(lv_observer_get_user_data(obs))
                ->push_back(lv_subject_get_int(subject));
        },
        &seen);
    struct ObserverRemove {
        lv_observer_t* observer;
        ~ObserverRemove() {
            lv_observer_delete(observer);
        }
    } remove_observer{observer};

    auto discover = [&state](const std::vector<const char*>& objects) {
        state.set_hardware(discovered_objects(objects));
    };
    auto heater = [&state]() { return state.temperature_state().chamber_heater_name(); };
    auto sensor = [&state]() { return state.temperature_state().chamber_sensor_name(); };

    CHECK(heater().empty());
    CHECK(lv_subject_get_int(presence) == 0);

    // Neither saved name reported: discovery's picks stand, and no heater ever shows.
    discover({"temperature_sensor chamber"});
    CHECK(sensor() == "temperature_sensor chamber");
    CHECK(has_chamber_sensor(state) == 1);
    REQUIRE_FALSE(seen.empty()); // the observer fired, so an absent 1 means one was never set
    CHECK(std::find(seen.begin(), seen.end(), 1) == seen.end());

    discover({"temperature_fan chamber_fan", "temperature_sensor external_bme",
              "temperature_sensor chamber"});
    CHECK(heater() == "temperature_fan chamber_fan");
    CHECK(lv_subject_get_int(presence) == 1);
    CHECK(sensor() == "temperature_sensor external_bme");

    discover({kPresetChamberHeater});
    CHECK(heater() == kPresetChamberHeater);
    CHECK(lv_subject_get_int(presence) == 1);
    CHECK(sensor().empty());
    CHECK(has_chamber_sensor(state) == 0);

    discover({"temperature_sensor chamber_temp"});
    CHECK(heater().empty());
    CHECK(lv_subject_get_int(presence) == 0);
}

// Subscription-restricted-null safety
//
// Background: Moonraker delivers JSON null for subscribed fields the underlying
// Klipper object lacks (e.g. Snapmaker U1's filament_motion_sensor lacks
// detection_count). nlohmann::json::value("k", default) and unguarded .get<T>()
// throw type_error.302 on null. An uncaught throw inside a subscription
// handler unwinds out of run() into main()'s top-level catch, exiting 134
// and triggering a watchdog crash loop (#filament_motion_sensor, f75b961d8).
//
// These tests inject null for every field a parser reads and assert no
// exception escapes — converting "the next narrow-subscription rollout
// crashes Snapmaker users" into a CI failure.

TEST_CASE("parse_status_notification: only a notify_status_update yields a frame",
          "[state][regression][subscription-null]") {
    const auto params = nlohmann::json::array({nlohmann::json::object()});
    const nlohmann::json rejected[] = {
        {{"method", nullptr}, {"params", params}},
        {{"params", params}},
        {{"method", 42}, {"params", params}},
        {{"method", "notify_gcode_response"}, {"params", params}},
        {{"method", "notify_status_update"}, {"params", nlohmann::json::array()}},
        {{"method", "notify_status_update"}},
    };
    for (const auto& notification : rejected) {
        CAPTURE(notification.dump());
        CHECK_FALSE(parse_status_notification(notification));
    }
}

TEST_CASE("parse_status_notification: reads eventtime and the replay marker",
          "[state][klippy][freshness]") {
    const nlohmann::json status = {{"webhooks", {{"state", "ready"}}}};

    const nlohmann::json live_frame = {{"method", "notify_status_update"},
                                       {"params", nlohmann::json::array({status, 42.5})}};
    auto live = parse_status_notification(live_frame);
    REQUIRE(live);
    CHECK(*live->status == status);
    CHECK(live->eventtime == 42.5);
    CHECK_FALSE(live->from_cached_snapshot);

    const nlohmann::json replay_frame = {{"method", "notify_status_update"},
                                         {"params", nlohmann::json::array({status})},
                                         {kCachedSnapshotMarker, true}};
    auto replay = parse_status_notification(replay_frame);
    REQUIRE(replay);
    CHECK(replay->eventtime == 0.0);
    CHECK(replay->from_cached_snapshot);

    const nlohmann::json untimed_frame = {{"method", "notify_status_update"},
                                          {"params", nlohmann::json::array({status, "x"})}};
    auto untimed = parse_status_notification(untimed_frame);
    REQUIRE(untimed);
    CHECK(untimed->eventtime == 0.0);
}

TEST_CASE("make_status_notification round-trips through parse_status_notification",
          "[state][klippy][freshness]") {
    const nlohmann::json status = {{"print_stats", {{"state", "cancelled"}}},
                                   {"display_status", {{"message", "Print starting..."}}}};

    for (bool cached : {false, true}) {
        for (bool whole : {false, true}) {
            CAPTURE(cached, whole);
            const nlohmann::json notification = make_status_notification(status, cached, whole);
            auto frame = parse_status_notification(notification);
            REQUIRE(frame);
            CHECK(*frame->status == status);
            CHECK(frame->eventtime == 0.0);
            CHECK(frame->from_cached_snapshot == cached);
            CHECK(frame->whole_objects == whole);
            // A marker is present only when set: live frames carry neither key.
            CHECK(notification.contains(kCachedSnapshotMarker) == cached);
            CHECK(notification.contains(kWholeObjectsMarker) == whole);
        }
    }
}

TEST_CASE("PrinterPrintState: update_from_status handles null print_stats fields",
          "[state][regression][subscription-null]") {
    PrinterState& state = fresh_state();
    state.update_from_status(
        json{{"print_stats", {{"state", "printing"}, {"filename", "part.gcode"}}}});

    // A field-restricted subscription delivers null for what the Klipper object lacks, and a
    // firmware restart can deliver wrong types.
    const json frames[] = {
        {{"state", nullptr},
         {"filename", nullptr},
         {"print_duration", nullptr},
         {"total_duration", nullptr},
         {"filament_used", nullptr}},
        {{"state", 42}, {"filename", true}},
    };
    for (const auto& print_stats : frames) {
        CAPTURE(print_stats.dump());
        REQUIRE_NOTHROW(state.update_from_status(json{{"print_stats", print_stats}}));
        CHECK(state.print_state().get_print_job_state() == PrintJobState::PRINTING);
        CHECK(std::string(lv_subject_get_string(
                  state.print_state().get_print_filename_subject())) == "part.gcode");
    }
}

TEST_CASE("PrinterState tracks pause_resume.is_paused", "[printer-state][pause]") {
    PrinterState& state = fresh_state();
    REQUIRE_FALSE(state.is_paused());

    // In order; a missing or non-boolean value keeps the last one.
    const std::pair<json, bool> rows[] = {
        {{{"is_paused", 1}}, false},
        {{{"is_paused", true}}, true},
        {{{"other_field", 42}}, true},
        {{{"is_paused", false}}, false},
    };
    for (const auto& [pause_resume, paused] : rows) {
        INFO(pause_resume.dump());
        state.update_from_status(json{{"pause_resume", pause_resume}});
        CHECK(state.is_paused() == paused);
    }
}
