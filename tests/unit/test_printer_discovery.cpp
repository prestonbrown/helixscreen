// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "printer_discovery.h"

#include <algorithm>
#include <initializer_list>
#include <json.hpp> // nlohmann/json from libhv
#include <optional>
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

// Neither screws_tilt module has a get_status(), so on a real printer only the
// configfile keys name it. SCREWS_TILT_CALCULATE is the simpler path, so upstream
// wins when a U1 config carries both.
TEST_CASE("PrinterDiscovery detects screws tilt and its command dialect",
          "[printer_discovery][screws_tilt]") {
    const json snapmaker = {{"screw1", "15,15"}, {"screw1_name", "front left screw"}};
    struct Row {
        json objects;
        json config;
        bool has;
        ScrewsTiltDialect dialect;
    };
    const auto kStandard = ScrewsTiltDialect::Standard;
    const auto kSnapmaker = ScrewsTiltDialect::SnapmakerAuto;
    const Row rows[] = {
        {{"screws_tilt_adjust"}, json::object(), true, kStandard},
        {{"extruder"}, {{"screws_tilt_adjust", json::object()}}, true, kStandard},
        {{"auto_screws_tilt_adjust"}, json::object(), true, kSnapmaker},
        {{"extruder"}, {{"auto_screws_tilt_adjust", snapmaker}}, true, kSnapmaker},
        {{"screws_tilt_adjust", "auto_screws_tilt_adjust"}, json::object(), true, kStandard},
        {json::array(),
         {{"screws_tilt_adjust", json::object()}, {"auto_screws_tilt_adjust", snapmaker}},
         true,
         kStandard},
        // No module: the default must not claim the Snapmaker dialect.
        {{"bed_mesh"}, {{"extruder", json::object()}}, false, kStandard},
    };
    for (const Row& row : rows) {
        CAPTURE(row.objects.dump(), row.config.dump());
        PrinterDiscovery hw;
        hw.parse_objects(row.objects);
        hw.parse_config_keys(row.config);
        CHECK(hw.has_screws_tilt() == row.has);
        CHECK(hw.screws_tilt_dialect() == row.dialect);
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

// AFC_lane objects are the lanes; an AFC_stepper is one only if it is named like a
// lane (Box Turtle), so ViViD's drive and selector motors are not.
TEST_CASE("PrinterDiscovery reads AFC lanes, hubs, units and buffers", "[printer_discovery][afc]") {
    struct Row {
        const char* label;
        Names objects;                     ///< beside "AFC"
        Names lanes, hubs, units, buffers; ///< lanes and buffers in natural order
    };
    const Row rows[] = {
        {"Box Turtle steppers are the lanes",
         {"AFC_stepper lane2", "AFC_stepper lane1", "AFC_hub Turtle_1"},
         {"lane1", "lane2"},
         {"Turtle_1"},
         {},
         {}},
        {"a real ViViD",
         {"AFC_vivid Vivid_1", "AFC_stepper Vivid_1_drive", "AFC_stepper Vivid_1_selector",
          "AFC_lane lane1", "AFC_lane lane2", "AFC_lane lane3", "AFC_lane lane4", "AFC_hub Vivid_1",
          "AFC_buffer Vivid_1_buffer", "AFC_extruder extruder", "AFC_led AFC_Indicator_1",
          "AFC_led AFC_Indicator_2"},
         {"lane1", "lane2", "lane3", "lane4"},
         {"Vivid_1"},
         {"AFC_vivid Vivid_1"},
         {"Vivid_1_buffer"}},
        {"Box Turtle steppers merge with OpenAMS lanes",
         {"AFC_stepper lane0", "AFC_stepper lane1", "AFC_lane lane2", "AFC_lane lane3"},
         {"lane0", "lane1", "lane2", "lane3"},
         {},
         {},
         {}},
        {"mixed units, a type nobody knows included",
         {"AFC_BoxTurtle Turtle_1", "AFC_OpenAMS AMS_1", "AFC_OpenAMS AMS_2", "AFC_NightOwl Owl_1",
          "AFC_extruder extruder1", "AFC_hub Hub_1", "AFC_hub Hub_2"},
         {},
         {"Hub_1", "Hub_2"},
         {"AFC_BoxTurtle Turtle_1", "AFC_NightOwl Owl_1", "AFC_OpenAMS AMS_1", "AFC_OpenAMS AMS_2"},
         {}},
        {"natural order, not alphabetical",
         {"AFC_lane lane10", "AFC_lane lane2", "AFC_lane lane9", "AFC_lane lane1",
          "AFC_buffer TN10", "AFC_buffer TN2", "AFC_buffer TN", "AFC_buffer TN1"},
         {"lane1", "lane2", "lane9", "lane10"},
         {},
         {},
         {"TN", "TN1", "TN2", "TN10"}},
        {"a suffix too long for an int sorts last",
         {"AFC_lane lane2", "AFC_lane lane99999999999", "AFC_lane lane1"},
         {"lane1", "lane2", "lane99999999999"},
         {},
         {},
         {}},
    };
    for (const Row& row : rows) {
        INFO(row.label);
        Names objects = row.objects;
        objects.insert(objects.begin(), "AFC");
        PrinterDiscovery hw;
        hw.parse_objects(json(objects));
        CHECK(hw.has_mmu());
        CHECK(hw.mmu_type() == AmsType::AFC);
        CHECK(hw.afc_lane_names() == row.lanes);
        CHECK(sorted(hw.afc_hub_names()) == row.hubs);
        CHECK(sorted(hw.afc_unit_object_names()) == row.units);
        CHECK(hw.afc_buffer_names() == row.buffers);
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

// The keyword in a name picks the chamber: chamber > enclosure > cavity > box,
// air-quality names demoted, and a settable heater_generic over a temperature_fan
// of the same keyword whatever Moonraker's order (#947, K2 Plus).
TEST_CASE("PrinterDiscovery picks the chamber heater and sensor by name",
          "[printer_discovery][chamber][issue947][k2]") {
    struct Row {
        Names objects;
        const char* heater;                ///< "" for none
        std::optional<std::string> sensor; ///< "" for none, unset: not checked
    };
    const Row rows[] = {
        {{"heater_generic chamber"}, "heater_generic chamber", ""},
        {{"temperature_sensor chamber"}, "", "temperature_sensor chamber"},
        // The heater measures its own chamber, so the probe keeps its own role.
        {{"heater_generic chamber", "temperature_sensor chamber_temp"},
         "heater_generic chamber",
         ""},
        {{"temperature_sensor cavity"}, "", "temperature_sensor cavity"},
        {{"heater_generic cavity"}, "heater_generic cavity", {}},
        {{"temperature_fan cavity_fan"}, "temperature_fan cavity_fan", {}},
        {{"temperature_sensor box"}, "", "temperature_sensor box"},
        {{"temperature_sensor enclosure"}, "", "temperature_sensor enclosure"},
        {{"heater_generic enclosure_heater"}, "heater_generic enclosure_heater", {}},
        {{"temperature_fan box_fan"}, "temperature_fan box_fan", {}},
        {{"temperature_sensor Box", "temperature_sensor ENCLOSURE_top",
          "heater_generic Chamber_primary", "temperature_fan Cavity"},
         "heater_generic Chamber_primary",
         {}},
        // A chamber fan drives air temperature, so it takes the heater slot.
        {{"temperature_fan chamber_exhaust_fans", "temperature_sensor mcu_temp"},
         "temperature_fan chamber_exhaust_fans",
         ""},
        {{"temperature_fan chamber", "temperature_sensor chamber"}, "temperature_fan chamber", ""},
        {{"temperature_sensor chamber", "temperature_fan chamber"}, "temperature_fan chamber", ""},
        {{"temperature_fan chamber", "temperature_sensor enclosure"},
         "temperature_fan chamber",
         ""},
        {{"temperature_fan chamber", "temperature_sensor chamber_aux"},
         "temperature_fan chamber",
         {}},
        {{"temperature_fan chamber_fan", "heater_fan chamber_fan",
          "temperature_sensor chamber_temp", "heater_generic chamber_heater"},
         "heater_generic chamber_heater",
         {}},
        {{"heater_generic chamber_heater", "temperature_fan chamber_fan"},
         "heater_generic chamber_heater",
         {}},
        // QIDI Q2: the box dryers must not win in either order.
        {{"heater_generic box1_heater", "temperature_sensor box1_env",
          "temperature_sensor Box1_STM32", "heater_generic chamber",
          "temperature_sensor Chamber_Thermal_Protection_Sensor"},
         "heater_generic chamber",
         ""},
        {{"heater_generic chamber", "temperature_sensor Chamber_Thermal_Protection_Sensor",
          "heater_generic box1_heater", "temperature_sensor box1_env",
          "temperature_sensor Box1_STM32"},
         "heater_generic chamber",
         ""},
        {{"heater_generic box1_heater", "temperature_sensor box1_env",
          "temperature_sensor box1_heater_temp_a", "temperature_sensor Box1_STM32"},
         "",
         ""},
        {{"box_stepper slot0", "heater_generic heater_box1", "aht20_f heater_box1",
          "heater_generic heater_box2", "aht20_f heater_box2"},
         "",
         {}},
        {{"heater_generic heater_box1", "heater_generic chamber", "heater_generic heater_box2",
          "box_stepper slot0"},
         "heater_generic chamber",
         {}},
        {{"temperature_sensor box", "temperature_sensor enclosure"},
         "",
         "temperature_sensor enclosure"},
        {{"temperature_sensor enclosure", "temperature_sensor chamber"},
         "",
         "temperature_sensor chamber"},
        {{"temperature_sensor chamber_tvoc", "temperature_sensor chamber"},
         "",
         "temperature_sensor chamber"},
        {{"temperature_sensor chamber_tvoc", "temperature_sensor enclosure"},
         "",
         "temperature_sensor enclosure"},
        {{"temperature_sensor chamber_tvoc"}, "", "temperature_sensor chamber_tvoc"},
        {{"temperature_sensor chamber_temp"}, "", "temperature_sensor chamber_temp"},
    };
    for (const Row& row : rows) {
        const json objects(row.objects);
        CAPTURE(objects.dump());
        PrinterDiscovery hw;
        hw.parse_objects(objects);
        CHECK(hw.chamber_heater_name() == row.heater);
        CHECK(hw.has_chamber_heater() == (*row.heater != '\0'));
        if (row.sensor) {
            CHECK(hw.chamber_sensor_name() == *row.sensor);
            CHECK(hw.has_chamber_sensor() == !row.sensor->empty());
        }
        if (*row.heater) {
            CHECK(hw.supports_chamber());
        }
    }
    PrinterDiscovery hw;
    hw.parse_objects(json{"heater_generic chamber_heater"});
    CHECK(hw.chamber_heater_object_name() == "chamber_heater");
}

namespace {
PrinterDiscovery chamber_parse(std::initializer_list<std::string> objs) {
    PrinterDiscovery d;
    json arr = json::array();
    for (const auto& o : objs)
        arr.push_back(o);
    d.parse_objects(arr);
    return d;
}

// Object names spanning the keyword tiers, both penalties, case handling and
// the separator rules (whitespace splits tokens, hyphen does not).
const std::vector<std::string> kChamberKeywordNames = {
    "chamber",          // 100 exact keyword
    "ChAmBeR",          // 100 case-insensitive
    "chamber_temp",     // 99 compound penalty
    "my chamber",       // 99 whitespace-separated compound
    "chamber-tvoc",     // 99 hyphen is not a separator: no air-quality penalty
    "enclosure",        // 90
    "enclosure_tvoc",   // 49 air-quality penalty
    "cavity",           // 85
    "cavity_pressure",  // 44
    "box",              // 60 standalone token
    "box_fan",          // 59
    "box_gas",          // 19
    "chamber_humidity", // 59
};

// Which of the two candidate object names a recorded full name kept.
std::string picked_chamber_name(const std::string& full, const std::string& prefix,
                                const std::string& first, const std::string& second) {
    return full == prefix + first ? first : second;
}
} // namespace

TEST_CASE("printer-native chamber wins over appliance name", "[chamber][discovery]") {
    auto d =
        chamber_parse({"heater_generic chamber", "heater_generic dragonbreath", "dragonbreath"});
    CHECK(d.chamber_heater_name() == "heater_generic chamber");
    CHECK(d.chamber_heater_backend_id() == "generic");
    CHECK(d.chamber_diagnostics_object().empty());
}

TEST_CASE("keyword-matched chamber heater uses the generic backend", "[chamber][discovery]") {
    auto d = chamber_parse({"heater_generic chamber_heater", "temperature_fan chamber_fan"});
    CHECK(d.chamber_heater_name() == "heater_generic chamber_heater");
    CHECK(d.chamber_heater_backend_id() == "generic");
    CHECK(d.chamber_cooling_fan_name() == "temperature_fan chamber_fan");
    auto none = chamber_parse({"heater_bed", "extruder"});
    CHECK_FALSE(none.has_chamber_heater());
    CHECK(none.chamber_heater_backend_id().empty());
}

TEST_CASE("all three chamber paths rank the same names identically", "[chamber][discovery]") {
    for (const auto& first : kChamberKeywordNames) {
        for (const auto& second : kChamberKeywordNames) {
            if (first == second) {
                continue;
            }
            auto heater = chamber_parse({"heater_generic " + first, "heater_generic " + second});
            auto sensor =
                chamber_parse({"temperature_sensor " + first, "temperature_sensor " + second});
            auto fan = chamber_parse({"temperature_fan " + first, "temperature_fan " + second});
            // Every path scores the object NAME with the same keyword rule, so
            // the winner must be path-independent, including on equal scores,
            // where all three keep whichever object was listed first.
            std::string heater_pick =
                picked_chamber_name(heater.chamber_heater_name(), "heater_generic ", first, second);
            std::string sensor_pick = picked_chamber_name(sensor.chamber_sensor_name(),
                                                          "temperature_sensor ", first, second);
            std::string fan_pick = picked_chamber_name(fan.chamber_cooling_fan_name(),
                                                       "temperature_fan ", first, second);
            INFO("first=" << first << " second=" << second);
            CHECK(heater_pick == sensor_pick);
            CHECK(heater_pick == fan_pick);
        }
    }
}

TEST_CASE("sensor and cooling-fan paths score keywords only", "[chamber][discovery]") {
    // No chamber keyword: never a sensor or cooling-fan candidate.
    auto numbered_box = chamber_parse({"temperature_sensor box1_heater"});
    CHECK_FALSE(numbered_box.has_chamber_sensor());
    CHECK(numbered_box.chamber_sensor_name().empty());
    CHECK(chamber_parse({"temperature_fan boxx"}).chamber_cooling_fan_name().empty());

    // Appliance names are match()-only (heater slot). The sensor and
    // cooling-fan slots are decided by keyword score alone, so an appliance
    // name never claims them even though match() gives it 95.
    CHECK_FALSE(chamber_parse({"temperature_sensor dragonbreath"}).has_chamber_sensor());
    CHECK(chamber_parse({"temperature_fan panda_breath"}).chamber_cooling_fan_name().empty());

    // A floored air-quality chamber sensor stays detectable.
    CHECK(chamber_parse({"temperature_sensor chamber_humidity"}).has_chamber_sensor());
}

TEST_CASE("PrinterDiscovery clear resets all state", "[printer_discovery]") {
    PrinterDiscovery hw;

    // First populate with data
    json objects = {"extruder", "heater_bed",      "quad_gantry_level", "bed_mesh",
                    "probe",    "neopixel lights", "gcode_macro FOO"};
    hw.parse_objects(objects);
    hw.parse_fit_limits(json{{"printer", {{"kinematics", "corexy"}}},
                             {"stepper_x", {{"position_min", 0}, {"position_max", 120}}}});

    REQUIRE(hw.has_qgl());
    REQUIRE(hw.heaters().size() == 2);
    REQUIRE(hw.fit_machine().has_value());

    // Clear should reset everything
    hw.clear();

    // Another printer's limits would judge every file against the wrong travel.
    REQUIRE_FALSE(hw.fit_machine().has_value());

    REQUIRE_FALSE(hw.has_qgl());
    REQUIRE_FALSE(hw.has_bed_mesh());
    REQUIRE_FALSE(hw.has_probe());
    REQUIRE(hw.heaters().empty());
    REQUIRE(hw.leds().empty());
    REQUIRE(hw.macros().empty());
}

TEST_CASE("PrinterDiscovery: build volume parsed from configfile.settings steppers",
          "[printer_discovery][build_volume]") {
    helix::PrinterDiscovery discovery;
    REQUIRE(discovery.build_volume().x_max == 0.0f);

    // Voron-style configs park X/Y off the bed, so position_min is negative and the
    // span, not the max alone, is what build_volume_range windows compare.
    json settings = {{"stepper_x", {{"position_min", -5.0}, {"position_max", 355.0}}},
                     {"stepper_y", {{"position_min", -2.5}, {"position_max", 357.5}}},
                     {"stepper_z", {{"position_min", 0.0}, {"position_max", 340.0}}}};
    REQUIRE(discovery.parse_build_volume(settings));
    CHECK(discovery.build_volume().x_min == -5.0f);
    CHECK(discovery.build_volume().x_max == 355.0f);
    CHECK(discovery.build_volume().y_min == -2.5f);
    CHECK(discovery.build_volume().y_max == 357.5f);
    CHECK(discovery.build_volume().z_max == 340.0f);
}

TEST_CASE("PrinterDiscovery: bed_mesh mesh_min/max declares the plate",
          "[printer_discovery][build_volume]") {
    helix::PrinterDiscovery discovery;
    json settings = {{"stepper_x", {{"position_min", 0.0}, {"position_max", 271.0}}},
                     {"stepper_y", {{"position_min", 0.0}, {"position_max", 335.0}}},
                     {"bed_mesh", {{"mesh_min", {3.0, 3.0}}, {"mesh_max", {267.0, 267.0}}}}};
    REQUIRE(discovery.parse_build_volume(settings));
    CHECK(discovery.build_volume().y_max == 335.0f);
    CHECK(discovery.build_volume().plate_x_min == 3.0f);
    CHECK(discovery.build_volume().plate_x_max == 267.0f);
    CHECK(discovery.build_volume().plate_y_min == 3.0f);
    CHECK(discovery.build_volume().plate_y_max == 267.0f);

    // A round bed's mesh is mesh_radius, and a malformed mesh_min is ignored.
    json delta = {{"stepper_x", {{"position_min", -100.0}, {"position_max", 100.0}}},
                  {"stepper_y", {{"position_min", -100.0}, {"position_max", 100.0}}},
                  {"bed_mesh", {{"mesh_radius", 90.0}, {"mesh_min", "3,3"}}}};
    helix::PrinterDiscovery round;
    REQUIRE(round.parse_build_volume(delta));
    CHECK(round.build_volume().plate_x_max == 0.0f);
    CHECK(round.build_volume().plate_y_max == 0.0f);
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

TEST_CASE("PrinterDiscovery: filament diameter comes from the extruder section",
          "[printer_discovery][filament_diameter]") {
    helix::PrinterDiscovery discovery;
    REQUIRE(discovery.filament_diameter_mm() == Catch::Approx(1.75f));

    SECTION("a 2.85 mm extruder is read") {
        discovery.parse_extruder_dimensions(json{{"extruder", {{"filament_diameter", 2.85}}}});
        CHECK(discovery.filament_diameter_mm() == Catch::Approx(2.85f));

        discovery.clear();
        CHECK(discovery.filament_diameter_mm() == Catch::Approx(1.75f));
    }

    SECTION("a missing, null or non-positive value keeps the default") {
        discovery.parse_extruder_dimensions(json{{"heater_bed", {{"max_temp", 120}}}});
        discovery.parse_extruder_dimensions(json{{"extruder", {{"filament_diameter", nullptr}}}});
        discovery.parse_extruder_dimensions(json{{"extruder", {{"filament_diameter", 0}}}});
        CHECK(discovery.filament_diameter_mm() == Catch::Approx(1.75f));
    }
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

    SECTION("numeric variables are read too") {
        helix::PrinterDiscovery discovery;
        REQUIRE(discovery.parse_build_volume(k2_settings(300, 300)));
        CHECK(discovery.build_volume().declared_bed_x == 300.0f);
        CHECK(discovery.build_volume().declared_bed_y == 300.0f);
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

TEST_CASE("PrinterDiscovery: build volume rejects unusable payloads",
          "[printer_discovery][build_volume]") {
    SECTION("Non-object settings is ignored") {
        helix::PrinterDiscovery discovery;
        REQUIRE_FALSE(discovery.parse_build_volume(json("not an object")));
        REQUIRE(discovery.build_volume().x_max == 0.0f);
    }

    SECTION("Settings with no stepper sections is ignored") {
        helix::PrinterDiscovery discovery;
        json settings = {{"printer", {{"kinematics", "cartesian"}}}};
        REQUIRE_FALSE(discovery.parse_build_volume(settings));
        REQUIRE(discovery.build_volume().x_max == 0.0f);
    }

    SECTION("Null position values do not throw and are skipped") {
        helix::PrinterDiscovery discovery;
        json settings = {{"stepper_x", {{"position_min", nullptr}, {"position_max", nullptr}}},
                         {"stepper_y", {{"position_max", nullptr}}}};
        REQUIRE_NOTHROW(discovery.parse_build_volume(settings));
        REQUIRE_FALSE(discovery.parse_build_volume(settings));
        REQUIRE(discovery.build_volume().x_max == 0.0f);
    }

    SECTION("An all-zero extent is not stored") {
        // Scoring a zero-sized volume against every printer's window is worse
        // than having no volume at all, so the setter is left untouched.
        helix::PrinterDiscovery discovery;
        json settings = {{"stepper_x", {{"position_min", 0.0}, {"position_max", 0.0}}},
                         {"stepper_y", {{"position_min", 0.0}, {"position_max", 0.0}}}};
        REQUIRE_FALSE(discovery.parse_build_volume(settings));
        REQUIRE(discovery.build_volume().x_max == 0.0f);
    }

    SECTION("A partial config with only X still stores what it found") {
        helix::PrinterDiscovery discovery;
        json settings = {{"stepper_x", {{"position_min", 0.0}, {"position_max", 180.0}}}};
        REQUIRE(discovery.parse_build_volume(settings));
        REQUIRE(discovery.build_volume().x_max == 180.0f);
        REQUIRE(discovery.build_volume().y_max == 0.0f);
    }
}

// Stored classes: objects_of / sections_of / section / mcus

TEST_CASE("PrinterDiscovery objects_of returns objects of the asked kinds in discovery order",
          "[printer_discovery]") {
    using helix::hw::ObjectKind;
    PrinterDiscovery hw;
    hw.parse_objects(json{"extruder", "temperature_sensor chamber", "fan",
                          "temperature_fan exhaust", "temperature_sensor mcu_temp",
                          "heater_generic bed2"});

    CHECK(hw.objects_of({ObjectKind::TemperatureSensor}) ==
          std::vector<std::string>{"temperature_sensor chamber", "temperature_sensor mcu_temp"});
    CHECK(hw.objects_of({ObjectKind::TemperatureSensor, ObjectKind::TemperatureFan}) ==
          std::vector<std::string>{"temperature_sensor chamber", "temperature_fan exhaust",
                                   "temperature_sensor mcu_temp"});
    CHECK(hw.objects_of({ObjectKind::Probe}).empty());
}

TEST_CASE("PrinterDiscovery sections_of and section read the classified config",
          "[printer_discovery]") {
    using helix::hw::ObjectKind;
    PrinterDiscovery hw;
    hw.parse_config_keys(json{{"adxl345", {{"cs_pin", "PA1"}}},
                              {"lis2dw toolhead", json::object()},
                              {"stepper_x", json::object()}});

    CHECK(hw.sections_of({ObjectKind::Accelerometer}) ==
          std::vector<std::string>{"adxl345", "lis2dw toolhead"});
    REQUIRE(hw.section("adxl345") != nullptr);
    CHECK((*hw.section("adxl345"))["cs_pin"] == "PA1");
    CHECK(hw.section("not_a_section") == nullptr);
}

TEST_CASE("PrinterDiscovery probe XY offset reads every probe kind's section",
          "[printer_discovery][probe]") {
    for (const char* name : {"load_cell_probe", "dockable_probe", "cartographer", "beacon"}) {
        DYNAMIC_SECTION(name) {
            PrinterDiscovery hw;
            hw.parse_probe_xy_offset(json{{name, {{"x_offset", -12.0}, {"y_offset", 3.5}}}});
            REQUIRE(hw.probe_xy_offset().has_value());
            CHECK(hw.probe_xy_offset()->x == -12.0);
            CHECK(hw.probe_xy_offset()->y == 3.5);
        }
    }
}

TEST_CASE("PrinterDiscovery reads stepper_z position_endstop only where Z homes on a switch",
          "[printer_discovery][zoffset_strategy]") {
    struct Row {
        json config;
        std::optional<double> endstop;
    };
    const Row rows[] = {
        // Voron 2.4 or Klicky with a homing_override: a switch and a number.
        {{{"homing_override", {{"axes", "xyz"}}},
          {"stepper_z", {{"endstop_pin", "^PG10"}, {"position_endstop", 0.5}}}},
         0.5},
        {{{"stepper_z", {{"position_endstop", 0.0}}}}, 0.0},
        // A probe as the virtual endstop, and a delta with no stepper_z.
        {{{"stepper_z", {{"endstop_pin", "probe:z_virtual_endstop"}}}}, {}},
        {{{"stepper_z", {{"position_endstop", nullptr}}}}, {}},
        {{{"stepper_a", {{"position_endstop", 300.0}}}}, {}},
    };
    for (const Row& row : rows) {
        CAPTURE(row.config.dump());
        PrinterDiscovery hw;
        hw.parse_z_position_endstop(row.config);
        CHECK(hw.z_position_endstop() == row.endstop);
        hw.clear();
        CHECK_FALSE(hw.z_position_endstop().has_value());
    }
}
