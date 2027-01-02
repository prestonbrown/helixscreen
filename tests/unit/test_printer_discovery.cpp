// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "printer_discovery.h"

#include <algorithm>
#include <initializer_list>
#include <json.hpp> // nlohmann/json from libhv
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using json = nlohmann::json;
using namespace helix;

TEST_CASE("PrinterDiscovery handles malformed input", "[printer_discovery]") {
    PrinterDiscovery hw;

    SECTION("Non-array input - object") {
        hw.parse_objects(json::object());
        REQUIRE(hw.heaters().empty());
    }

    SECTION("Non-array input - null") {
        hw.parse_objects(nullptr);
        REQUIRE(hw.heaters().empty());
    }

    SECTION("Array with non-string elements") {
        json objects = {1, "extruder", nullptr, true, "heater_bed"};
        hw.parse_objects(objects);
        REQUIRE(hw.heaters().size() == 2);
    }

    SECTION("Empty string in array") {
        json objects = {"extruder", "", "heater_bed"};
        hw.parse_objects(objects);
        REQUIRE(hw.heaters().size() == 2);
    }
}

namespace {

using Names = std::vector<std::string>;

Names sorted(Names names) {
    std::sort(names.begin(), names.end());
    return names;
}

} // namespace

TEST_CASE("PrinterDiscovery sorts an object list into hardware lists and capability flags",
          "[printer_discovery][capabilities]") {
    using D = PrinterDiscovery;
    using Flag = bool (D::*)() const;
    const Flag flags[] = {
        &D::has_qgl,        &D::has_z_tilt, &D::has_bed_mesh,    &D::has_probe,
        &D::has_heater_bed, &D::has_led,    &D::has_screws_tilt, &D::has_firmware_retraction,
        &D::has_timelapse};
    struct Row {
        const char* label;
        Names objects;
        std::vector<Flag> set; ///< every other flag in `flags` must be clear
        Names heaters, fans, sensors, leds, steppers, filament, mcus; ///< empty: not checked
    };
    const Row rows[] = {
        {"heaters; an extruder_stepper is not one",
         {"extruder", "extruder1", "extruder2", "heater_bed", "heater_generic chamber",
          "extruder_stepper filament"},
         {&D::has_heater_bed},
         {"extruder", "extruder1", "extruder2", "heater_bed", "heater_generic chamber"}},
        // The U1's heater-shaped objects, in its objects/list order.
        {"a module object sharing the extruder prefix is not a heater",
         {"heaters", "heater_bed", "heater_fan power_fan", "heater_fan e0_nozzle_fan",
          "extruder_offset_calibration", "heater_fan e1_nozzle_fan", "heater_generic dragonbreath",
          "extruder", "extruder1", "extruder2", "extruder3"},
         {&D::has_heater_bed},
         {"heater_bed", "heater_generic dragonbreath", "extruder", "extruder1", "extruder2",
          "extruder3"}},
        {"every fan type; a temperature_fan is a sensor too",
         {"fan", "heater_fan hotend", "fan_generic aux", "controller_fan electronics",
          "temperature_fan exhaust"},
         {},
         {},
         {"fan", "heater_fan hotend", "fan_generic aux", "controller_fan electronics",
          "temperature_fan exhaust"},
         {"temperature_fan exhaust"}},
        {"temperature sensors and humidity chips",
         {"temperature_sensor a", "temperature_sensor raspberry_pi", "aht20_f heater_box1",
          "bme280 enclosure"},
         {},
         {},
         {},
         {"temperature_sensor a", "temperature_sensor raspberry_pi", "aht20_f heater_box1",
          "bme280 enclosure"}},
        {"lights",
         {"neopixel case_lights", "dotstar", "led status"},
         {&D::has_led},
         {},
         {},
         {},
         {"neopixel case_lights", "dotstar", "led status"}},
        {"an output_pin named led", {"output_pin case_led"}, {&D::has_led}},
        {"an output_pin named light", {"output_pin chamber_light"}, {&D::has_led}},
        {"other output_pins are no light",
         {"output_pin part_fan_boost", "output_pin power_relay"},
         {}},
        {"quad gantry level", {"quad_gantry_level", "bed_mesh"}, {&D::has_qgl, &D::has_bed_mesh}},
        {"z tilt", {"z_tilt"}, {&D::has_z_tilt}},
        {"bltouch", {"bltouch"}, {&D::has_probe}},
        {"probe", {"probe"}, {&D::has_probe}},
        {"eddy probe", {"probe_eddy_current btt_eddy"}, {&D::has_probe}},
        {"firmware retraction", {"firmware_retraction"}, {&D::has_firmware_retraction}},
        {"timelapse", {"timelapse"}, {&D::has_timelapse}},
        {"screws tilt", {"screws_tilt_adjust"}, {&D::has_screws_tilt}},
        {"steppers",
         {"stepper_x", "stepper_y", "stepper_z", "stepper_z1", "stepper_z2", "stepper_z3"},
         {},
         {},
         {},
         {},
         {},
         {"stepper_x", "stepper_y", "stepper_z", "stepper_z1", "stepper_z2", "stepper_z3"}},
        {"both filament sensor types",
         {"filament_switch_sensor runout", "filament_motion_sensor encoder"},
         {},
         {},
         {},
         {},
         {},
         {},
         {"filament_switch_sensor runout", "filament_motion_sensor encoder"}},
        {"every MCU object, and nothing merely starting with mcu",
         {"mcu", "mcu toolhead", "temperature_sensor mcu_temp", "mcu_stuff"},
         {},
         {},
         {},
         {},
         {},
         {},
         {},
         {"mcu", "mcu toolhead"}},
    };
    for (const Row& row : rows) {
        INFO(row.label);
        PrinterDiscovery hw;
        hw.parse_objects(json(row.objects));
        for (size_t i = 0; i < std::size(flags); ++i) {
            CAPTURE(i);
            const bool expected =
                std::find(row.set.begin(), row.set.end(), flags[i]) != row.set.end();
            CHECK((hw.*flags[i])() == expected);
        }
        CHECK(hw.supports_leveling() >= (hw.has_qgl() || hw.has_z_tilt()));
        const auto check = [](const Names& expected, const Names& got) {
            if (!expected.empty()) {
                CHECK(sorted(got) == sorted(expected));
            }
        };
        check(row.heaters, hw.heaters());
        check(row.fans, hw.fans());
        check(row.sensors, hw.sensors());
        check(row.leds, hw.leds());
        check(row.steppers, hw.steppers());
        check(row.filament, hw.filament_sensor_names());
        check(row.mcus, hw.mcus());
        CHECK(hw.has_filament_sensors() == !hw.filament_sensor_names().empty());
    }
}

// Happy Hare's [mmu] wins over the sensors and steppers other systems are recognized
// by, and AFC over a U1's own feeder. A plain runout sensor is no filament system.
TEST_CASE("PrinterDiscovery picks the filament system from the object list",
          "[printer_discovery][ams][ad5x_ifs][qidi_box]") {
    struct Row {
        const char* label;
        Names objects;
        AmsType type;
        int box_slots; ///< counted only when the QIDI Box owns filament
        size_t tools;
        bool snapmaker;
    };
    const auto box = [](int slots, Names objects) {
        for (int i = 0; i < slots; ++i) {
            objects.push_back("box_stepper slot" + std::to_string(i));
        }
        return objects;
    };
    const Row rows[] = {
        {"Happy Hare", {"mmu", "extruder", "heater_bed"}, AmsType::HAPPY_HARE, 0, 0, false},
        {"a runout sensor", {"filament_switch_sensor runout_sensor"}, AmsType::NONE, 0, 0, false},
        {"Happy Hare over IFS port sensors",
         {"mmu", "filament_switch_sensor _ifs_port_sensor_1"},
         AmsType::HAPPY_HARE,
         0,
         0,
         false},
        {"Happy Hare over a QIDI Box", box(4, {"mmu"}), AmsType::HAPPY_HARE, 0, 0, false},
        {"tool changer",
         {"toolchanger", "tool T0", "tool T1", "tool T2"},
         AmsType::TOOL_CHANGER,
         0,
         3,
         false},
        {"AFC over a tool changer",
         {"toolchanger", "tool T0", "tool T1", "AFC", "AFC_hub Turtle", "AFC_lane lane1"},
         AmsType::AFC,
         0,
         2,
         false},
        {"AFC over the U1's feeder",
         {"filament_detect", "toolchanger", "tool T0", "tool T1", "AFC", "AFC_lane lane1"},
         AmsType::AFC,
         0,
         2,
         true},
        {"a stock U1",
         {"filament_detect", "toolchanger", "tool T0", "tool T1", "tool T2", "tool T3"},
         AmsType::SNAPMAKER,
         0,
         4,
         true},
        {"AD5X IFS by its port sensors",
         {"filament_switch_sensor _ifs_port_sensor_1", "filament_switch_sensor _ifs_port_sensor_2",
          "filament_switch_sensor head_switch_sensor"},
         AmsType::AD5X_IFS,
         0,
         0,
         false},
        // Native ZMOD IFS has no per-port sensors.
        {"native ZMOD IFS by its motion sensor",
         {"filament_motion_sensor ifs_motion_sensor", "filament_switch_sensor head_switch_sensor"},
         AmsType::AD5X_IFS,
         0,
         0,
         false},
        {"one QIDI Box",
         box(4, {"box_extras", "heater_generic heater_box1", "box_rfid card_reader_1"}),
         AmsType::QIDI_BOX, 4, 0, false},
        {"four QIDI Boxes", box(16, {}), AmsType::QIDI_BOX, 16, 0, false},
    };
    for (const Row& row : rows) {
        INFO(row.label);
        PrinterDiscovery hw;
        hw.parse_objects(json(row.objects));
        // A tool changer and a U1's own feeder are picked by type, without the MMU flag.
        CHECK(hw.has_mmu() == (row.type != AmsType::NONE && row.type != AmsType::TOOL_CHANGER &&
                               row.type != AmsType::SNAPMAKER));
        CHECK(hw.mmu_type() == row.type);
        CHECK(hw.qidi_box_slot_count() == row.box_slots);
        CHECK(hw.tool_names().size() == row.tools);
        CHECK(hw.has_tool_changer() == (row.tools > 0));
        CHECK(hw.has_snapmaker() == row.snapmaker);
        if (row.type != AmsType::NONE && row.type != AmsType::HAPPY_HARE &&
            row.type != AmsType::TOOL_CHANGER) {
            REQUIRE(hw.detected_ams_systems().size() == 1);
            CHECK(hw.detected_ams_systems()[0].type == row.type);
        }
    }
}

TEST_CASE("PrinterDiscovery names Happy Hare encoders and servos", "[printer_discovery]") {
    PrinterDiscovery hw;
    hw.parse_objects(json{"mmu", "mmu_encoder toolhead", "mmu_encoder gate", "mmu_servo gate",
                          "mmu_servo selector"});
    CHECK(hw.mmu_type() == AmsType::HAPPY_HARE);
    CHECK(sorted(hw.mmu_encoder_names()) == Names{"gate", "toolhead"});
    CHECK(sorted(hw.mmu_servo_names()) == Names{"gate", "selector"});

    // Without the [mmu] object they are still listed.
    hw.parse_objects(json{"mmu_encoder toolhead", "mmu_servo gate"});
    CHECK(hw.mmu_encoder_names() == Names{"toolhead"});
    CHECK(hw.mmu_servo_names() == Names{"gate"});
}

// Accelerometers have no get_status(), so only the configfile names them.
TEST_CASE("PrinterDiscovery finds accelerometers in config sections only", "[printer_discovery]") {
    struct Row {
        json config;
        bool has;
    };
    const json empty = json::object();
    const Row rows[] = {
        {{{"adxl345", empty}}, true},
        {{{"adxl345 bed", empty}}, true},
        {{{"lis2dw", empty}}, true},
        {{{"lis3dh", empty}}, true},
        {{{"mpu9250", empty}}, true},
        {{{"icm20948", empty}}, true},
        {{{"beacon", {{"accel_scale", "16g"}}}}, true},
        {{{"beacon", {{"accel_axes_map", "x,y,z"}}}}, true},
        {{{"beacon", {{"serial", "/dev/serial/by-id/usb-beacon"}}}}, false},
        {{{"resonance_tester", {{"accel_chip", "beacon"}}}}, true},
        {{{"resonance_tester", {{"accel_chip_x", "beacon"}}}}, true},
        {{{"resonance_tester", {{"accel_chip_y", "beacon"}}}}, true},
        {{{"resonance_tester", empty}}, false},
        {{{"extruder", empty}, {"heater_bed", empty}}, false},
        {json::array(), false},
        {nullptr, false},
    };
    for (const Row& row : rows) {
        CAPTURE(row.config.dump());
        PrinterDiscovery hw;
        hw.parse_objects(json{"adxl345", "adxl345 bed", "resonance_tester"});
        CHECK_FALSE(hw.has_accelerometer());
        hw.parse_config_keys(row.config);
        CHECK(hw.has_accelerometer() == row.has);
        if (!row.has) {
            CHECK(hw.sections_of({helix::hw::ObjectKind::Accelerometer}).empty());
        }
    }
}

TEST_CASE("PrinterDiscovery: a wrapper macro's rename_existing names the builtin",
          "[printer_discovery][filament][screws_tilt]") {
    struct Row {
        const char* section;
        bool (helix::PrinterDiscovery::*parse)(const json&);
        std::string (*read)(const helix::PrinterDiscovery&);
        const char* unwrapped;
        const char* builtin;
    };
    const Row rows[] = {
        {"gcode_macro set_filament_sensor", &helix::PrinterDiscovery::parse_sensor_toggle_command,
         [](const helix::PrinterDiscovery& d) -> std::string { return d.sensor_toggle_command(); },
         "SET_FILAMENT_SENSOR", "_SET_FILAMENT_SENSOR"},
        {"gcode_macro screws_tilt_calculate", &helix::PrinterDiscovery::parse_screws_tilt_builtin,
         [](const helix::PrinterDiscovery& d) -> std::string { return d.screws_tilt_builtin(); },
         "", "SCREWS_TILT_CALCULATE_BASE"},
    };
    for (const Row& row : rows) {
        CAPTURE(row.section);
        helix::PrinterDiscovery discovery;
        const auto parse = [&](const json& settings) { return (discovery.*row.parse)(settings); };
        CHECK(row.read(discovery) == row.unwrapped);
        CHECK_FALSE(parse(json{{"gcode_macro other", {{"rename_existing", "_OTHER"}}}}));
        CHECK_FALSE(parse(json{{row.section, {{"gcode", "..."}}}}));
        CHECK_FALSE(parse(json{{row.section, {{"rename_existing", ""}}}}));
        CHECK_FALSE(parse(json{{row.section, {{"rename_existing", 3}}}}));
        CHECK(row.read(discovery) == row.unwrapped);

        REQUIRE(parse(json{{row.section, {{"rename_existing", row.builtin}}}}));
        CHECK(row.read(discovery) == row.builtin);
        discovery.clear();
        CHECK(row.read(discovery) == row.unwrapped);
    }

    // A later configfile without the wrapper drops the screws-tilt builtin.
    helix::PrinterDiscovery discovery;
    REQUIRE(discovery.parse_screws_tilt_builtin(
        json{{"gcode_macro screws_tilt_calculate", {{"rename_existing", "BASE"}}}}));
    CHECK_FALSE(discovery.parse_screws_tilt_builtin(json::object()));
    CHECK(discovery.screws_tilt_builtin().empty());
}

TEST_CASE("PrinterDiscovery: build volume carries the firmware's declared bed size",
          "[printer_discovery][build_volume][1606]") {
    // Stepper travel also covers overtravel to a purge or nozzle-clean
    // position, so a bed size the firmware's config declares is read beside it.
    // Shapes from a real K2 Plus, whose product_param macro variables reach
    // configfile.settings as strings.
    auto k2_settings = [](const json& bed_x, const json& bed_y) {
        return json{{"stepper_x", {{"position_min", -10.0}, {"position_max", 352.5}}},
                    {"stepper_y", {{"position_min", -6.2}, {"position_max", 400.0}}},
                    {"gcode_macro product_param",
                     {{"variable_bed_size_x", bed_x}, {"variable_bed_size_y", bed_y}}}};
    };

    SECTION("product_param's string variables are stored beside the stepper travel") {
        helix::PrinterDiscovery discovery;
        REQUIRE(discovery.parse_build_volume(k2_settings("350", "350")));
        CHECK(discovery.build_volume().x_max == 352.5f);
        CHECK(discovery.build_volume().declared_bed_x == 350.0f);
        CHECK(discovery.build_volume().declared_bed_y == 350.0f);
    }

    SECTION("numeric variables are read, and the bed mesh's grid and adaptive margin") {
        // probe_count is a pair or one number; a side Klipper could not probe is unknown.
        const std::vector<std::tuple<json, int, int>> counts = {
            {json::array({7, 5}), 7, 5}, {9, 9, 9}, {json::array({2, 1001}), 0, 0}};
        for (const auto& [count, x, y] : counts) {
            json settings = k2_settings(300, 300);
            settings["bed_mesh"] = {{"mesh_min", {10, 10}},
                                    {"mesh_max", {290, 290}},
                                    {"probe_count", count},
                                    {"adaptive_margin", 5}};
            helix::PrinterDiscovery discovery;
            REQUIRE(discovery.parse_build_volume(settings));
            CHECK(discovery.build_volume().declared_bed_x == 300.0f);
            CHECK(discovery.build_volume().declared_bed_y == 300.0f);
            CHECK(discovery.build_volume().mesh_x_count == x);
            CHECK(discovery.build_volume().mesh_y_count == y);
            CHECK(discovery.build_volume().mesh_adaptive_margin == 5.0f);
        }
    }

    SECTION("a size that is not a positive number on both axes declares nothing") {
        const std::vector<std::pair<json, json>> malformed = {
            {"abc", "350"}, {"350", ""},      {"350mm", "350"},
            {"0", "0"},     {nullptr, "350"}, {"350", json::array({350})}};
        for (const auto& [bed_x, bed_y] : malformed) {
            CAPTURE(bed_x.dump(), bed_y.dump());
            helix::PrinterDiscovery discovery;
            REQUIRE_NOTHROW(discovery.parse_build_volume(k2_settings(bed_x, bed_y)));
            CHECK(discovery.build_volume().x_max == 352.5f);
            CHECK(discovery.build_volume().declared_bed_x == 0.0f);
            CHECK(discovery.build_volume().declared_bed_y == 0.0f);
        }
    }

    SECTION("a config without product_param declares nothing") {
        helix::PrinterDiscovery discovery;
        json settings = k2_settings("350", "350");
        settings.erase("gcode_macro product_param");
        REQUIRE(discovery.parse_build_volume(settings));
        CHECK(discovery.build_volume().declared_bed_x == 0.0f);
        CHECK(discovery.build_volume().declared_bed_y == 0.0f);
    }
}

TEST_CASE("PrinterDiscovery fills each macro slot from the macro list", "[printer_discovery]") {
    using Get = std::string (*)(const PrinterDiscovery&);
    const Get clean = [](const PrinterDiscovery& d) -> std::string {
        return d.nozzle_clean_macro();
    };
    const Get purge = [](const PrinterDiscovery& d) -> std::string { return d.purge_line_macro(); };
    const Get soak = [](const PrinterDiscovery& d) -> std::string { return d.heat_soak_macro(); };
    struct Row {
        const char* macro;
        Get slot;
    };
    for (const Row& row : {Row{"CLEAN_NOZZLE", clean}, Row{"NOZZLE_WIPE", clean},
                           Row{"PURGE_LINE", purge}, Row{"HEAT_SOAK", soak}}) {
        CAPTURE(row.macro);
        PrinterDiscovery hw;
        hw.parse_objects(json{std::string("gcode_macro ") + row.macro});
        CHECK(row.slot(hw) == row.macro);
        CHECK(hw.macros().size() == 1);
    }
    PrinterDiscovery hw;
    hw.parse_objects(json{"gcode_macro CLEAN_NOZZLE"});
    CHECK(hw.has_macro("clean_nozzle"));
    CHECK(hw.has_macro("Clean_Nozzle"));
    CHECK_FALSE(hw.has_auto_feeding_batch());

    // The U1's batch feeding is its own macro, not AUTO_FEEDING.
    hw.parse_objects(json{"gcode_macro AUTO_FEEDING", "filament_feed left"});
    CHECK_FALSE(hw.has_auto_feeding_batch());
    hw.parse_objects(
        json{"gcode_macro AUTO_FEEDING", "gcode_macro AUTO_FEEDING_BATCH", "filament_feed left"});
    CHECK(hw.has_auto_feeding_batch());
}
