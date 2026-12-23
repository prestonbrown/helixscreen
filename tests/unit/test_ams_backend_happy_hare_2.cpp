// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ams_backend_happy_hare.h"
#include "ams_backend_happy_hare_split_common.h"

TEST_CASE_METHOD(HhFourGates,
                 "Happy Hare translates espooler and sync feedback into capability fields",
                 "[ams][happy_hare][v4][buffer]") {
    struct Case {
        const char* espooler;
        SpoolMotorAction action;
        const char* sync;
        std::optional<BufferMotion> motion;
        helix::BufferFeedback feedback;
    };
    using F = helix::BufferFeedback;
    const Case cases[] = {
        {"rewind", SpoolMotorAction::Rewinding, "compressed", BufferMotion::Compressed,
         F::Compressed},
        {"assist", SpoolMotorAction::Assisting, "tension", BufferMotion::Expanded, F::Expanded},
        {"wiggle", SpoolMotorAction::Other, "neutral", BufferMotion::Unknown, F::Neutral},
        {"", SpoolMotorAction::None, "disabled", std::nullopt, F::Off},
        {"", SpoolMotorAction::None, "", std::nullopt, F::None},
    };
    for (const auto& c : cases) {
        CAPTURE(c.espooler, c.sync);
        helper.test_parse_mmu_state(
            {{"espooler_active", c.espooler}, {"sync_feedback_state", c.sync}});
        const auto info = helper.get_system_info();
        CHECK(info.spool_motor == c.action);
        CHECK(info.system_buffer_motion == c.motion);
        CHECK(info.buffer_feedback == c.feedback);
    }
}

TEST_CASE("execute_device_action sends each setting's command and keeps the value",
          "[ams][happy_hare][device_actions][v4][edge]") {
    // `sent` is a fragment of the command (an exact command when `exact`); ""
    // means the action is refused. `kept` is what the settings list shows after:
    // clog detection shows the configfile's mode until the status reports the
    // encoder's, so the value is never kept here.
    using Value = std::variant<std::monostate, double, bool, std::string>;
    struct Row {
        const char* id;
        std::any value;
        const char* sent;
        bool exact;
        Value kept;
        SpoolmanMode spoolman = SpoolmanMode::OFF;
    };
    const Row rows[] = {
        {"gear_from_buffer_speed", 200.0, "GEAR_FROM_BUFFER_SPEED=200", false, 200.0},
        {"gear_from_spool_speed", 80.0, "GEAR_FROM_SPOOL_SPEED=80", false, {}},
        {"gear_unload_speed", 90.0, "GEAR_UNLOAD_SPEED=90", false, {}},
        {"selector_speed", 200.0, "SELECTOR_MOVE_SPEED=200", false, {}},
        {"extruder_load_speed", 45.0, "EXTRUDER_LOAD_SPEED=45", false, {}},
        {"extruder_unload_speed", 50.0, "EXTRUDER_UNLOAD_SPEED=50", false, {}},
        {"toolhead_sensor_to_nozzle", 58.5, "TOOLHEAD_SENSOR_TO_NOZZLE=58.5", false, 58.5},
        {"toolhead_extruder_to_nozzle", 72.3, "TOOLHEAD_EXTRUDER_TO_NOZZLE=72.3", false, {}},
        {"toolhead_entry_to_extruder", 0.0, "TOOLHEAD_ENTRY_TO_EXTRUDER=0.0", false, {}},
        {"toolhead_ooze_reduction", 2.5, "TOOLHEAD_OOZE_REDUCTION=2.5", false, {}},
        {"sync_to_extruder", true, "SYNC_TO_EXTRUDER=1", false, true},
        {"sync_to_extruder", false, "SYNC_TO_EXTRUDER=0", false, {}},
        {"clog_detection", std::string("Auto"), "MMU_TEST_CONFIG ENABLE_CLOG_DETECTION=2", true,
         std::string("Off")},
        {"clog_detection",
         std::string("Manual"),
         "MMU_TEST_CONFIG ENABLE_CLOG_DETECTION=1",
         true,
         {}},
        {"clog_detection", std::string("Off"), "MMU_TEST_CONFIG ENABLE_CLOG_DETECTION=0", true, {}},
        {"espooler_mode", std::string("rewind"), "MMU_ESPOOLER OPERATION=rewind", true, {}},
        {"espooler_mode", std::any(), "", false, {}}, // no operation named
        {"test_move", std::any(), "MMU_TEST_MOVE", true, {}},
        {"servo_up", std::any(), "MMU_SERVO POS=up", true, {}},
        {"servo_move", std::any(), "MMU_SERVO POS=move", true, {}},
        {"servo_down", std::any(), "MMU_SERVO POS=down", true, {}},
        {"gear_sync", true, "MMU_SYNC_GEAR_MOTOR SYNC=1", true, {}},
        {"gear_sync", false, "MMU_SYNC_GEAR_MOTOR SYNC=0", true, {}},
        {"servo_buzz", std::any(), "MMU_SERVO", true, {}}, // no BUZZ=1 argument
        {"calibrate_servo", std::any(), "", false, {}},    // not an action
        {"motors_toggle", true, "MMU_MOTORS_ON", true, {}},
        {"motors_toggle", false, "MMU_MOTORS_OFF", true, {}},
        {"load_extruder", std::any(), "MMU_LOAD EXTRUDER_ONLY=1", true, {}},
        {"unload_extruder", std::any(), "MMU_UNLOAD EXTRUDER_ONLY=1", true, {}},
        {"spoolman_refresh", std::any(), "", false, {}}, // HH's spoolman_support is off
        {"spoolman_refresh", std::any(), "MMU_SPOOLMAN REFRESH=1", true, {}, SpoolmanMode::PULL},
    };
    for (const auto& row : rows) {
        INFO(row.id << (row.value.has_value() ? "" : " (no value)") << " -> " << row.sent);
        helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
        AmsBackendHappyHareTestHelper& helper = *helper_reg;
        helper.set_config_defaults_for_test(); // config-backed actions are offered once it loads
        helper.initialize_test_gates(4);
        helper.set_running(true);

        helper.set_spoolman_mode(row.spoolman);
        if (std::string(row.id) == "spoolman_refresh") {
            const auto offered = helper.get_device_actions();
            const auto it = std::find_if(offered.begin(), offered.end(),
                                         [](const auto& a) { return a.id == "spoolman_refresh"; });
            REQUIRE(it != offered.end());
            CHECK(it->enabled == (*row.sent != '\0'));
        }
        const AmsError err = helper.execute_device_action(row.id, row.value);
        if (!*row.sent) {
            CHECK_FALSE(err.success());
            continue;
        }
        CHECK(err.success());
        CHECK((row.exact ? helper.has_gcode(row.sent) : helper.has_gcode_containing(row.sent)));
        CHECK_FALSE(helper.has_gcode_containing("BUZZ=1"));
        if (std::holds_alternative<std::monostate>(row.kept))
            continue;
        const auto actions = helper.get_device_actions();
        const auto it = std::find_if(actions.begin(), actions.end(),
                                     [&](const auto& a) { return a.id == row.id; });
        REQUIRE(it != actions.end());
        if (const auto* d = std::get_if<double>(&row.kept))
            CHECK(std::any_cast<double>(it->current_value) == Catch::Approx(*d));
        else if (const auto* b = std::get_if<bool>(&row.kept))
            CHECK(std::any_cast<bool>(it->current_value) == *b);
        else
            CHECK(std::any_cast<std::string>(it->current_value) == std::get<std::string>(row.kept));
    }
}

TEST_CASE_METHOD(HhFourGates,
                 "Happy Hare without drying_state has no dryer and refuses start and stop",
                 "[ams][happy_hare][v4][edge]") {
    CHECK_FALSE(helper.get_dryer_info().supported);
    const AmsError start = helper.start_drying(55.0f, 240);
    CHECK(start.result == AmsResult::NOT_SUPPORTED);
    const AmsError stop = helper.stop_drying();
    CHECK(stop.result == AmsResult::NOT_SUPPORTED);
    CHECK(helper.captured_gcodes.empty());
}

TEST_CASE("Happy Hare reads an object drying_state, defaulting fields it omits",
          "[ams][happy_hare][v4][edge]") {
    struct Row {
        const char* name;
        nlohmann::json state;
        bool active;
        float current;
        float target;
        int remaining;
        int duration;
        int fan;
    };
    const Row rows[] = {
        {"every field",
         {{"active", true},
          {"current_temp", 52.3},
          {"target_temp", 55.0},
          {"remaining_min", 120},
          {"duration_min", 240},
          {"fan_pct", 50}},
         true,
         52.3f,
         55.0f,
         120,
         240,
         50},
        {"some fields", {{"active", false}, {"current_temp", 25.0}}, false, 25.0f, 0.0f, 0, -1, -1},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
        AmsBackendHappyHareTestHelper& helper = *helper_reg;
        helper.initialize_test_gates(4);
        helper.test_parse_mmu_state({{"drying_state", row.state}});

        const auto dryer = helper.get_dryer_info();
        CHECK(dryer.supported);
        CHECK(dryer.active == row.active);
        CHECK(dryer.current_temp_c == Catch::Approx(row.current));
        CHECK(dryer.target_temp_c == Catch::Approx(row.target));
        CHECK(dryer.remaining_min == row.remaining);
        if (row.duration >= 0)
            CHECK(dryer.duration_min == row.duration);
        if (row.fan >= 0)
            CHECK(dryer.fan_pct == row.fan);
    }
}

TEST_CASE("Happy Hare drying sends MMU_HEATER with TIMER minutes, per unit on multi-unit",
          "[ams][happy_hare][v4][edge]") {
    // TIMER= is minutes; MMU_HEATER takes no fan setting, so none is ever sent.
    struct Row {
        const char* name;
        std::vector<int> units; // empty = one 4-gate unit
        int unit;
        float temp;
        int minutes;
        int fan;
        const char* start;
        const char* stop;
    };
    const Row rows[] = {
        {"one unit",
         {},
         0,
         55.0f,
         240,
         50,
         "MMU_HEATER DRY=1 TEMP=55 TIMER=240",
         "MMU_HEATER STOP=1"},
        {"no fan given",
         {},
         0,
         45.0f,
         120,
         -1,
         "MMU_HEATER DRY=1 TEMP=45 TIMER=120",
         "MMU_HEATER STOP=1"},
        {"unit 1 owns gates 4-7",
         {4, 4},
         1,
         50.0f,
         120,
         -1,
         "MMU_HEATER DRY=1 TEMP=50 TIMER=120 GATES=4,5,6,7",
         "MMU_HEATER STOP=1 GATES=4,5,6,7"},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
        AmsBackendHappyHareTestHelper& helper = *helper_reg;
        helper.test_set_clock([] { return std::time_t{1000}; });
        helper.test_parse_mmu_state({{"drying_state", {{"active", false}}}});
        if (row.units.empty())
            helper.initialize_test_gates(4);
        else
            helper.initialize_test_gates_multi(row.units);

        REQUIRE(helper.start_drying(row.temp, row.minutes, row.fan, row.unit).success());
        CHECK(helper.has_gcode(row.start));
        CHECK_FALSE(helper.has_gcode_containing("FAN="));
        if (row.units.empty())
            CHECK(helper.get_dryer_info().remaining_min == row.minutes);

        helper.clear_captured_gcodes();
        REQUIRE(helper.stop_drying(row.unit).success());
        CHECK(helper.has_gcode(row.stop));
    }
}

TEST_CASE_METHOD(HhFourGates, "Happy Hare reads its filament heater from config and live status",
                 "[ams][happy_hare][v4]") {
    helper.test_apply_heater_config(
        nlohmann::json{{"mmu_machine", {{"filament_heater", "heater_generic box1_heater"}}},
                       {"mmu", {{"heater_max_temp", 65.0}}}});
    helper.test_apply_filament_heater_status(
        {{"heater_generic box1_heater", {{"temperature", 48.5}, {"target", 55.0}}}});
    const auto d = helper.get_dryer_info();
    CHECK(d.supported);
    CHECK(d.max_temp_c == Catch::Approx(65.0f));
    CHECK(d.current_temp_c == Catch::Approx(48.5f).epsilon(0.01));
    CHECK(d.target_temp_c == Catch::Approx(55.0f).epsilon(0.01));
}

TEST_CASE("Happy Hare unit environment: heater temperature and the sensor's humidity",
          "[ams][happy_hare][v4]") {
    // The heater is named verbatim (no forced heater_generic prefix). An
    // environment_sensor alias ("temperature_sensor box") resolves to whichever
    // humidity chip backs it, including the QIDI Box's aht20_f (#1022). A sensor
    // alone still surfaces: no heater reading has to arrive first.
    using J = nlohmann::json;
    const J box_with_sensor = {{"mmu_machine",
                                {{"filament_heater", "heater_generic box1_heater"},
                                 {"environment_sensor", "temperature_sensor box"}}},
                               {"mmu", {{"heater_max_temp", 65.0}}}};
    const J drying_at_50 = {{"active", true}, {"current_temp", 50.0}};
    struct Row {
        const char* name;
        J settings;      // null = no config query
        J drying_state;  // sent as printer.mmu.drying_state
        J heater_status; // null = none
        J sensor_status; // null = none
        float temp;
        float humidity; // < 0 = no humidity shown
    };
    const Row rows[] = {
        {"a sensor and no heater", J{{"mmu_machine", {{"environment_sensor", "bme280 mmu_box"}}}},
         J::array({"", "", "", ""}), nullptr,
         J{{"bme280 mmu_box", {{"temperature", 24.5}, {"humidity", 38.0}}}}, 24.5f, 38.0f},
        {"a heater outside heater_generic",
         J{{"mmu_machine", {{"filament_heater", "my_heater chamber"}}}}, J::array({"", "", "", ""}),
         J{{"my_heater chamber", {{"temperature", 50.0}}}}, nullptr, 50.0f, -1},
        {"drying_state's own temperature", nullptr, J{{"active", true}, {"current_temp", 48.5}},
         nullptr, nullptr, 48.5f, -1},
        {"humidity from an htu21d chip", box_with_sensor, drying_at_50, nullptr,
         J{{"htu21d box", {{"temperature", 50.0}, {"humidity", 37.5}}}}, 50.0f, 37.5f},
        {"humidity from an aht20_f chip", box_with_sensor, drying_at_50, nullptr,
         J{{"aht20_f box", {{"temperature", 27.67}, {"humidity", 16.0}}}}, -1, 16.0f},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
        AmsBackendHappyHareTestHelper& helper = *helper_reg;
        helper.initialize_test_gates(4);
        REQUIRE_FALSE(helper.get_system_info().units[0].environment.has_value());

        if (!row.settings.is_null())
            helper.test_apply_heater_config(row.settings);
        helper.test_parse_mmu_state({{"drying_state", row.drying_state}});
        if (!row.heater_status.is_null())
            helper.test_apply_filament_heater_status(row.heater_status);
        if (!row.sensor_status.is_null())
            CHECK(helper.test_apply_environment_sensor_status(row.sensor_status));

        const auto info = helper.get_system_info();
        REQUIRE(info.units[0].environment.has_value());
        const auto& env = *info.units[0].environment;
        if (row.temp >= 0)
            CHECK(env.temperature_c == Catch::Approx(row.temp));
        CHECK(env.has_humidity == (row.humidity >= 0));
        if (row.humidity >= 0)
            CHECK(env.humidity_pct == Catch::Approx(row.humidity));
    }

    SECTION("a frame naming no humidity chip keeps the last reading") {
        helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
        AmsBackendHappyHareTestHelper& helper = *helper_reg;
        helper.initialize_test_gates(4);
        helper.test_apply_heater_config(box_with_sensor);
        helper.test_parse_mmu_state({{"drying_state", drying_at_50}});
        REQUIRE(helper.test_apply_environment_sensor_status(
            {{"htu21d box", {{"temperature", 50.0}, {"humidity", 37.5}}}}));
        CHECK_FALSE(helper.test_apply_environment_sensor_status(
            {{"toolhead", {{"position", {0, 0, 0, 0}}}}}));
        CHECK(helper.get_system_info().units[0].environment->humidity_pct == Catch::Approx(37.5f));
    }
}

TEST_CASE_METHOD(HhHelper, "Happy Hare per-gate sensors map to the right unit (multi-MMU)",
                 "[ams][happy_hare][v4]") {
    // Two MMU units of 2 gates each (gates 0-1 = unit 0, gates 2-3 = unit 1).
    helper.initialize_test_units({2, 2});

    // Per-gate (EMU) config: one heater + one env sensor per gate. Comma-string
    // form (as Moonraker often returns getlist values) is parsed too.
    nlohmann::json settings = {
        {"mmu_machine",
         {{"filament_heaters", "heater_generic h0, heater_generic h1, "
                               "heater_generic h2, heater_generic h3"},
          {"environment_sensors",
           nlohmann::json::array({"temperature_sensor s0", "temperature_sensor s1",
                                  "temperature_sensor s2", "temperature_sensor s3"})}}},
        {"mmu", {{"heater_max_temp", 65.0}}}};
    helper.test_apply_heater_config(settings);

    // Live readings: unit 0's first gate (gate 0) heater h0 + sensor s0;
    // unit 1's first gate (gate 2) heater h2 + sensor s2. Distinct values.
    nlohmann::json status = {{"heater_generic h0", {{"temperature", 40.0}}},
                             {"heater_generic h2", {{"temperature", 55.0}}},
                             {"htu21d s0", {{"humidity", 20.0}}},
                             {"htu21d s2", {{"humidity", 80.0}}}};
    REQUIRE(helper.test_apply_filament_heater_status(status));
    REQUIRE(helper.test_apply_environment_sensor_status(status));

    // Unit chips read the selected lane: gate 0 last used, gate 2 active.
    helper.test_parse_mmu_state({{"gate", 0}});
    helper.test_parse_mmu_state({{"gate", 2}});
    auto info = helper.get_system_info();
    REQUIRE(info.units.size() == 2);

    REQUIRE(info.units[0].environment.has_value());
    REQUIRE(info.units[0].environment->temperature_c == Catch::Approx(40.0f));
    REQUIRE(info.units[0].environment->humidity_pct == Catch::Approx(20.0f));

    REQUIRE(info.units[1].environment.has_value());
    REQUIRE(info.units[1].environment->temperature_c == Catch::Approx(55.0f));
    REQUIRE(info.units[1].environment->humidity_pct == Catch::Approx(80.0f));
}

// has_bypass: the single flag behind the whole bypass UI

TEST_CASE_METHOD(HelixTestFixture, "Happy Hare has_bypass drives supports_bypass",
                 "[ams][happy_hare][bypass]") {
    struct Frame {
        const char* has_bypass; // JSON text; nullptr = the field is absent
        bool offered;
    };
    struct Row {
        const char* name;
        std::vector<Frame> frames;
    };
    const Row row = GENERATE(
        Row{"firmware says no", {{"false", false}}}, Row{"firmware says yes", {{"true", true}}},
        // Absent assumes supported rather than removing the control.
        Row{"field absent", {{nullptr, true}}},
        Row{"selector calibrated mid-session", {{"false", false}, {"true", true}}},
        Row{"a non-boolean is ignored", {{"null", true}}});
    INFO(row.name);

    AmsBackendHappyHareTestHelper helper;
    // Off until the firmware confirms, so the UI never flickers.
    REQUIRE_FALSE(helper.get_system_info().supports_bypass);
    for (const Frame& frame : row.frames) {
        nlohmann::json mmu = {{"gate", 0}, {"filament", "Loaded"}, {"gate_status", {1, 0, 2, 1}}};
        if (frame.has_bypass) {
            mmu["has_bypass"] = nlohmann::json::parse(frame.has_bypass, nullptr, false);
        }
        helper.test_parse_mmu_state(mmu);
        CHECK(helper.get_system_info().supports_bypass == frame.offered);
    }
}

// v3+v4 mixed: some v4 fields with v3 base

TEST_CASE("Happy Hare reports the manages_active_spool the shared case table claims",
          "[ams][happy_hare][spoolman][plugin_filament]") {
    const auto rows = helix::test::ownership_rows_for("Happy Hare");
    REQUIRE(rows.size() >= 3);
    for (const auto& row : rows) {
        INFO(row["name"].get<std::string>());
        helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
        AmsBackendHappyHareTestHelper& helper = *helper_reg;
        helper.initialize_test_gates(4);
        helper.test_parse_mmu_state({{"spoolman_support", row["spoolman_mode"]}});
        CHECK(helper.manages_active_spool() == row["manages_active_spool"].get<bool>());
    }

    // Beyond the shared table: OFF before anything is reported, pull mode, and
    // a mode switched back off.
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.initialize_test_gates(4);
    CHECK_FALSE(helper.manages_active_spool());
    helper.test_parse_mmu_state({{"spoolman_support", "pull"}});
    CHECK(helper.manages_active_spool());
    helper.test_parse_mmu_state({{"spoolman_support", "off"}});
    CHECK_FALSE(helper.manages_active_spool());
}

// Live heater temp/target from Moonraker status

TEST_CASE("Happy Hare with a heater reads drying_state as an array or an object",
          "[ams][happy_hare][emu]") {
    // A drying_state array ships on every Happy Hare install, so a heater has to be
    // configured for the dryer to be supported at all; "complete" is not drying.
    struct Row {
        const char* name;
        nlohmann::json state;
        bool active;
    };
    const Row rows[] = {
        {"all empty", {"", "", "", ""}, false},
        {"one gate complete", {"complete", "", "", ""}, false},
        {"one gate active", {"", "active", "", ""}, true},
        {"object format", {{"active", true}, {"current_temp", 55.0}}, true},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
        AmsBackendHappyHareTestHelper& helper = *helper_reg;
        helper.initialize_test_gates(4);
        helper.test_apply_heater_config(
            {{"mmu_machine", {{"filament_heater", "heater_generic MMU_heater"}}}});
        helper.test_parse_mmu_state({{"drying_state", row.state}});
        CHECK(helper.get_dryer_info().supported);
        CHECK(helper.get_dryer_info().active == row.active);
    }
}

TEST_CASE("Happy Hare reads EMU's hex colours and filament names", "[ams][happy_hare][emu]") {
    AmsBackendHappyHareTestHelper helper;
    helper.initialize_test_gates(3);
    helper.test_parse_mmu_state({{"gate_color", {"ffffff", "000000", "042f56"}},
                                 {"gate_filament_name", {"Name A", "Name B", "Name C"}}});
    const auto slots = helper.get_system_info().units[0].slots;
    CHECK(slots[0].color_rgb == 0xFFFFFF);
    CHECK(slots[1].color_rgb == 0x000000);
    CHECK(slots[2].color_rgb == 0x042F56);
    CHECK(slots[0].color_name == "Name A");

    // gate_name takes priority over gate_filament_name.
    helper.test_parse_mmu_state({{"gate_name", {"Priority Name", "Other", "Third"}},
                                 {"gate_filament_name", {"Fallback", "Fallback", "Fallback"}}});
    CHECK(helper.get_system_info().units[0].slots[0].color_name == "Priority Name");
}

// EMU aggregate sensor format

TEST_CASE("Happy Hare reads gate and toolhead sensors from the sensors map",
          "[ams][happy_hare][emu][toolhead_sensor]") {
    struct Row {
        const char* name;
        const char* frame;
        int gate;      // whose pre-gate sensor is read; -1 = none
        int triggered; // -1 = not judged
        bool toolhead;
    };
    const Row row = GENERATE(
        Row{"aggregate, active gate 0",
            R"({"gate": 0, "sensors": {"mmu_pre_gate": true, "mmu_gear": true,
                                       "extruder": true, "toolhead": true}})",
            0, 1, true},
        Row{"the other gates have one too", R"({"gate": 0, "sensors": {"mmu_pre_gate": true}})", 1,
            -1, false},
        Row{"aggregate, active gate 2",
            R"({"gate": 2, "sensors": {"mmu_pre_gate": false, "mmu_gear": true}})", 2, 0, false},
        Row{"toolhead fitted", R"({"sensors": {"mmu_pre_gate_0": true, "toolhead": false}})", -1,
            -1, true},
        Row{"toolhead absent", R"({"sensors": {"mmu_pre_gate_0": true}})", -1, -1, false},
        // v4 publishes a disabled sensor as null.
        Row{"toolhead disabled", R"({"sensors": {"mmu_pre_gate_0": true, "toolhead": null}})", -1,
            -1, false});
    INFO(row.name);

    AmsBackendHappyHareTestHelper helper;
    helper.initialize_test_gates(4);
    helper.test_parse_mmu_state(nlohmann::json::parse(row.frame, nullptr, false));

    const auto info = helper.get_system_info();
    CHECK(info.units[0].has_slot_sensors);
    CHECK(info.units[0].has_toolhead_sensor == row.toolhead);
    if (row.gate >= 0) {
        const auto* sensor = helper.get_gate_sensor(row.gate);
        REQUIRE(sensor != nullptr);
        CHECK(sensor->has_pre_gate_sensor);
        if (row.triggered >= 0) {
            CHECK(sensor->pre_gate_triggered == (row.triggered == 1));
        }
    }
}

// Full EMU integration test — validates all EMU parsing fixes together
// using real data from an EMU user's Moonraker dump

TEST_CASE_METHOD(AmsBackendHappyHareTestHelper, "Full EMU status integration",
                 "[ams][happy_hare][emu]") {
    // Real data from EMU user's Moonraker dump (simplified)
    nlohmann::json mmu_data = {
        {"gate", 0},
        {"tool", 0},
        {"filament", "Loaded"},
        {"action", "Idle"},
        {"num_gates", 8},
        {"filament_pos", 10},
        {"has_bypass", true},
        {"gate_status", {2, 2, 2, 2, 2, 2, 1, 1}},
        {"gate_color_rgb",
         {{1.0, 1.0, 1.0},
          {0.0, 0.0, 0.0},
          {0.976, 0.976, 0.4},
          {0.016, 0.184, 0.337},
          {0.553, 0.784, 0.588},
          {0.0, 0.0, 0.0},
          {1.0, 1.0, 1.0},
          {0.0, 0.0, 0.0}}},
        {"gate_material", {"PLA", "PLA", "PLA", "PLA", "PLA", "ABS", "ABS", "ASA CF"}},
        {"gate_filament_name",
         {"Matte White", "Matte Black", "Matte Yellow", "Matte Navy", "Matte Green", "Black",
          "White", "Black"}},
        {"gate_temperature", {230, 230, 230, 230, 230, 260, 260, 265}},
        {"gate_name", nullptr},
        {"ttg_map", {0, 1, 2, 3, 4, 5, 6, 7}},
        {"endless_spool_groups", {0, 1, 2, 3, 4, 5, 6, 7}},
        {"bowden_progress", -1},
        {"encoder", nullptr},
        {"unit_gate_counts", nullptr},
        {"sync_drive", true},
        {"sync_feedback_state", "neutral"},
        {"clog_detection_enabled", 0},
        {"espooler_active", ""},
        {"spoolman_support", "push"},
        {"drying_state", {"", "", "", "", "", "", "", ""}},
        {"sensors",
         {{"mmu_pre_gate", true},
          {"mmu_gear", true},
          {"filament_proportional", false},
          {"extruder", true},
          {"toolhead", true}}}};
    test_parse_mmu_state(mmu_data);

    auto info = get_system_info();

    // Structure
    REQUIRE(info.total_slots == 8);
    REQUIRE(info.units.size() == 1);
    REQUIRE(info.units[0].slot_count == 8);

    // Current state
    REQUIRE(info.current_slot == 0);
    REQUIRE(info.current_tool == 0);
    REQUIRE(info.filament_loaded == true);
    REQUIRE(info.action == AmsAction::IDLE);
    REQUIRE(info.supports_bypass == true);

    // Colors (float arrays converted to 0xRRGGBB, each channel rounded)
    REQUIRE(info.units[0].slots[0].color_rgb == 0xFFFFFF); // White
    REQUIRE(info.units[0].slots[1].color_rgb == 0x000000); // Black
    REQUIRE(info.units[0].slots[2].color_rgb == 0xF9F966); // 0.976 -> 249, 0.4 -> 102
    REQUIRE(info.units[0].slots[3].color_rgb == 0x042F56); // Navy

    // Materials
    REQUIRE(info.units[0].slots[0].color_name == "Matte White");
    REQUIRE(info.units[0].slots[3].color_name == "Matte Navy");

    // Temperatures
    REQUIRE(info.units[0].has_slot_sensors == true);
}

TEST_CASE("EncoderClogInfo: clog percentage is the detection length used, clamped", "[ams][clog]") {
    struct PctRow {
        float detection_length;
        float headroom;
        int pct;
    };
    const PctRow pct_rows[] = {
        {0.0f, 5.0f, 0},     // no detection length: nothing to measure
        {12.4f, 12.4f, 0},   // full headroom
        {12.4f, 0.0f, 100},  // no headroom
        {10.0f, 3.0f, 70},   // 7mm of 10 used
        {10.0f, -1.0f, 100}, // negative headroom clamps
    };
    for (const auto& r : pct_rows) {
        INFO("length " << r.detection_length << " headroom " << r.headroom);
        EncoderClogInfo info;
        info.detection_length = r.detection_length;
        info.headroom = r.headroom;
        CHECK(info.get_clog_pct() == r.pct);
    }

    struct WarnRow {
        float desired;
        float min;
        bool warning;
    };
    const WarnRow warn_rows[] = {{5.0f, 3.0f, true}, {5.0f, 6.0f, false}, {0.0f, 0.0f, false}};
    for (const auto& r : warn_rows) {
        INFO("desired " << r.desired << " min " << r.min);
        EncoderClogInfo info;
        info.desired_headroom = r.desired;
        info.min_headroom = r.min;
        CHECK(info.is_warning() == r.warning);
    }
}

// Encoder + Flowguard JSON Parsing Tests

TEST_CASE_METHOD(HhFourGates, "Happy Hare parses the clog and sync-feedback fields",
                 "[ams][happy_hare][clog][v4][sync_feedback]") {
    helper.test_parse_mmu_state(nlohmann::json{{"action", "Idle"}});
    auto info = helper.get_system_info();
    CHECK_FALSE(info.encoder_info.enabled);
    CHECK(info.encoder_info.flow_rate == -1);
    CHECK_FALSE(info.flowguard_info.enabled);
    CHECK_FALSE(info.flowguard_info.active);
    CHECK(info.flowguard_info.trigger.empty());
    CHECK(info.flowguard_info.reason.empty());
    CHECK_FALSE(info.tangle_prevention.present);
    CHECK(info.sync_feedback_bias == Catch::Approx(-2.0f));
    CHECK(info.sync_feedback_bias_raw == Catch::Approx(-2.0f));

    // A partial encoder object defaults what it omits.
    helper.test_parse_mmu_state({{"encoder", {{"flow_rate", 92}}}});
    info = helper.get_system_info();
    CHECK(info.encoder_info.flow_rate == 92);
    CHECK_FALSE(info.encoder_info.enabled);
    CHECK(info.encoder_info.detection_length == Catch::Approx(0.0f));
    CHECK(info.encoder_info.headroom == Catch::Approx(0.0f));

    helper.test_parse_mmu_state(nlohmann::json::parse(
        R"({"clog_detection_enabled": 2,
            "encoder": {"flow_rate": 85, "desired_headroom": 5.0, "detection_length": 12.4,
                        "headroom": 8.0, "min_headroom": 4.2},
            "flowguard": {"enabled": true, "active": true, "trigger": "TANGLE",
                          "reason": "no movement", "level": 0.35, "max_clog": 0.8,
                          "max_tangle": -0.6},
            "tangle_prevention": {"enabled": true, "active": true, "boosted": true,
                                  "threshold": 0.6, "release": 0.3},
            "sync_feedback_flow_rate": 92.5,
            "sync_feedback_bias_modelled": 0.75, "sync_feedback_bias_raw": 0.82})",
        nullptr, false));
    info = helper.get_system_info();
    CHECK(info.encoder_info.enabled);
    CHECK(info.encoder_info.flow_rate == 85);
    CHECK(info.encoder_info.detection_mode == 2);
    CHECK(info.encoder_info.desired_headroom == Catch::Approx(5.0f));
    CHECK(info.encoder_info.detection_length == Catch::Approx(12.4f));
    CHECK(info.encoder_info.headroom == Catch::Approx(8.0f));
    CHECK(info.encoder_info.min_headroom == Catch::Approx(4.2f));
    CHECK(info.flowguard_info.enabled);
    CHECK(info.flowguard_info.active);
    CHECK(info.flowguard_info.trigger == "TANGLE");
    CHECK(info.flowguard_info.reason == "no movement");
    CHECK(info.flowguard_info.level == Catch::Approx(0.35f));
    CHECK(info.flowguard_info.max_clog == Catch::Approx(0.8f));
    CHECK(info.flowguard_info.max_tangle == Catch::Approx(-0.6f));
    CHECK(info.tangle_prevention.present);
    CHECK(info.tangle_prevention.enabled);
    CHECK(info.tangle_prevention.active);
    CHECK(info.tangle_prevention.boosted);
    CHECK(info.tangle_prevention.threshold == Catch::Approx(0.6f));
    CHECK(info.tangle_prevention.release == Catch::Approx(0.3f));
    CHECK(info.sync_feedback_flow_rate == Catch::Approx(92.5f));
    CHECK(info.sync_feedback_bias == Catch::Approx(0.75f));
    CHECK(info.sync_feedback_bias_raw == Catch::Approx(0.82f));

    // The reason goes with its trigger, and a null tangle_prevention retires it.
    helper.test_parse_mmu_state(nlohmann::json{{"flowguard", {{"trigger", ""}}}});
    CHECK(helper.get_system_info().flowguard_info.reason.empty());
    helper.test_parse_mmu_state({{"flowguard", {{"trigger", "CLOG"}}},
                                 {"tangle_prevention", nullptr},
                                 {"sync_feedback_bias_modelled", -0.5f},
                                 {"sync_feedback_bias_raw", -0.33f}});
    info = helper.get_system_info();
    CHECK(info.flowguard_info.reason.empty());
    CHECK_FALSE(info.tangle_prevention.present);
    CHECK(info.sync_feedback_bias == Catch::Approx(-0.5f));
    CHECK(info.sync_feedback_bias_raw == Catch::Approx(-0.33f));
}

TEST_CASE("Happy Hare: a VirtualSelector is a HUB, every other selector is LINEAR",
          "[ams][happy_hare][topology]") {
    struct Row {
        const char* selector; // "" = not reported yet
        int units;            // from a status frame; 0 = test gates
        bool late;            // the selector type arrives after the slots
    };
    const Row row = GENERATE(Row{"", 0, false}, Row{"LinearSelector", 0, false},
                             Row{"RotarySelector", 0, false}, Row{"ServoSelector", 0, false},
                             Row{"VirtualSelector", 0, false}, Row{"VirtualSelector", 1, false},
                             Row{"VirtualSelector", 2, false}, Row{"VirtualSelector", 0, true});
    CAPTURE(row.selector, row.units, row.late);
    const bool hub = std::string(row.selector) == "VirtualSelector";
    const PathTopology topology = hub ? PathTopology::HUB : PathTopology::LINEAR;

    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    if (*row.selector && !row.late) {
        helper.set_selector_type(row.selector);
        CHECK(helper.get_topology() == topology);
    }
    if (row.units == 0) {
        helper.initialize_test_gates(4);
    } else {
        nlohmann::json mmu = {{"gate_status", std::vector<int>(4 * row.units, 1)},
                              {"gate", 0},
                              {"filament", "Unloaded"}};
        if (row.units > 1) {
            mmu["num_units"] = row.units;
        }
        helper.test_parse_mmu_state(mmu);
    }
    if (row.late) {
        REQUIRE(helper.get_system_info().units[0].topology == PathTopology::LINEAR);
        helper.set_selector_type(row.selector);
        helper.apply_selector_type_update();
    }

    CHECK(helper.get_unit_topology(99) == topology);
    const auto info = helper.get_system_info();
    REQUIRE(info.units.size() == static_cast<size_t>(row.units ? row.units : 1));
    for (const auto& unit : info.units) {
        CHECK(unit.topology == topology);
        CHECK(unit.has_encoder == !hub);
    }
}
