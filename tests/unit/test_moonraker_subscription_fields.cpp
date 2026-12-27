// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Locks the per-object field lists in
// MoonrakerDiscoverySequence::build_subscription_objects against parser drift.
//
// The contract under test: each Klipper object subscription must include
// every field the corresponding HelixScreen parser reads. A missing field
// leaves the value stuck at whatever the subscription response carried as
// initial state.
//
// Each test names the specific parser file it is mirroring; if you add a new
// field read in that parser, update both the subscription and this test.

#include "moonraker_discovery_sequence.h"
#include "printer_discovery.h"

#include <algorithm>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using helix::MoonrakerDiscoverySequence;
using helix::PrinterDiscovery;
using nlohmann::json;

namespace {

// The `printer.objects.list` entries of one test; PrinterDiscovery classifies them.
struct DiscoveryFixture {
    json all_objects = json::array();

    void add(const std::string& name) {
        all_objects.push_back(name);
    }

    json build() const {
        PrinterDiscovery hw;
        hw.parse_objects(all_objects);
        return build(hw);
    }

    /// For a snapshot a test finished itself, e.g. one with a status claim settled.
    json build(const PrinterDiscovery& hw) const {
        return MoonrakerDiscoverySequence::build_subscription_objects(hw);
    }
};

bool has_field(const json& subs, const std::string& obj, const std::string& field) {
    if (!subs.contains(obj))
        return false;
    const auto& fields = subs[obj];
    if (!fields.is_array())
        return false;
    return std::any_of(fields.begin(), fields.end(),
                       [&](const json& f) { return f.is_string() && f == field; });
}

} // namespace

TEST_CASE("Subscription: each discovered object is asked for the fields its parser reads",
          "[moonraker][subscription][plr][probe][zmod][enclosure_top][chamber_air]"
          "[layer_pause][standalone_dryer]") {
    // Only: exactly these fields. Has: these among others. Lacks: none of these.
    // Whole: every field (null).
    enum class Want { Only, Has, Lacks, Present, Whole, Absent };
    struct Expect {
        const char* object;
        Want want;
        std::vector<const char*> fields;
    };
    const std::vector<const char*> kExtruderFields = {"temperature",
                                                      "target",
                                                      "power",
                                                      "pressure_advance",
                                                      "pressure_advance_model",
                                                      "linear_advance",
                                                      "nonlinear_offset",
                                                      "linearization_velocity",
                                                      "time_offset",
                                                      "smooth_time",
                                                      "nozzle_diameter",
                                                      "nozzle_volume_type"};
    const std::vector<const char*> kProbeFields = {"last_query", "last_z_result", "z_offset",
                                                   "name"};
    const struct {
        const char* name;
        std::vector<const char*> objects;
        std::vector<Expect> expect;
    } rows[] = {
        {"mainline Klipper with nothing discovered",
         {},
         {{"print_stats", Want::Has, {"power_loss", "state"}},
          {"print_stats", Want::Lacks, {"exception"}},
          {"virtual_sdcard", Want::Has, {"file_path"}},
          {"virtual_sdcard", Want::Lacks, {"pl_env_valid"}},
          {"manual_probe", Want::Has, {"is_active", "z_position"}},
          {"stepper_enable", Want::Has, {"steppers"}},
          {"firmware_retraction", Want::Absent, {}},
          {"fan_feedback", Want::Absent, {}},
          {"mcu", Want::Absent, {}},
          {"save_variables", Want::Absent, {}}}},
        {"the firmware that publishes a pause cause",
         {"filament_detect"},
         {{"print_stats", Want::Has, {"exception", "state"}},
          {"virtual_sdcard", Want::Has, {"pl_env_valid", "file_path", "progress"}}}},
        // Without it the was_interrupted flag never arrives after the bootstrap query
        {"Qidi recovery macro",
         {"gcode_macro DETECT_INTERRUPTION"},
         {{"save_variables", Want::Whole, {}}}},
        {"heaters and extruders",
         {"extruder", "extruder1", "heater_bed", "heater_generic chamber"},
         {{"extruder", Want::Only, kExtruderFields},
          {"extruder1", Want::Only, kExtruderFields},
          {"heater_bed", Want::Only, {"temperature", "target", "power"}},
          {"heater_generic chamber", Want::Only, {"temperature", "target", "power"}}}},
        {"temperature sensor",
         {"temperature_sensor enclosure"},
         {{"temperature_sensor enclosure", Want::Only, {"temperature", "humidity"}}}},
        {"humidity chips (aht20_f is the QIDI box chip, #1022)",
         {"htu21d box", "bme280 chamber", "sht3x enclosure", "aht10 dryer", "aht20 box",
          "aht20_f heater_box1"},
         {{"htu21d box", Want::Has, {"temperature", "humidity"}},
          {"bme280 chamber", Want::Has, {"temperature", "humidity"}},
          {"sht3x enclosure", Want::Has, {"temperature", "humidity"}},
          {"aht10 dryer", Want::Has, {"temperature", "humidity"}},
          {"aht20 box", Want::Has, {"temperature", "humidity"}},
          {"aht20_f heater_box1", Want::Has, {"temperature", "humidity"}}}},
        {"fans by type",
         {"fan", "heater_fan hotend_fan", "fan_generic part_cooling", "controller_fan board_fan",
          "temperature_fan chamber", "output_pin fan0"},
         {{"fan", Want::Only, {"speed", "rpm"}},
          {"heater_fan hotend_fan", Want::Only, {"speed", "rpm"}},
          {"fan_generic part_cooling", Want::Only, {"speed", "rpm"}},
          {"controller_fan board_fan", Want::Only, {"speed", "rpm"}},
          {"temperature_fan chamber", Want::Has, {"temperature", "target", "speed", "rpm"}},
          {"output_pin fan0", Want::Only, {"value"}}}},
        {"LEDs by type",
         {"neopixel chamber", "dotstar accent", "led status", "output_pin lamp",
          "AFC_led lane1_led"},
         {{"neopixel chamber", Want::Only, {"color_data"}},
          {"dotstar accent", Want::Only, {"color_data"}},
          {"led status", Want::Only, {"color_data"}},
          {"output_pin lamp", Want::Only, {"value"}},
          {"AFC_led lane1_led", Want::Absent, {}}}},
        // led_effect reports every frame, so anything past {enabled} is a notification storm
        {"led_effect",
         {"led_effect breathing", "led_effect fire", "neopixel chamber"},
         {{"led_effect breathing", Want::Only, {"enabled"}},
          {"led_effect fire", Want::Only, {"enabled"}}}},
        {"firmware retraction",
         {"firmware_retraction"},
         {{"firmware_retraction",
           Want::Has,
           {"retract_length", "retract_speed", "unretract_extra_length", "unretract_speed"}}}},
        {"filament and width sensors",
         {"filament_switch_sensor runout", "filament_motion_sensor encoder",
          "hall_filament_width_sensor", "tsl1401cl_filament_width_sensor"},
         {{"filament_switch_sensor runout",
           Want::Has,
           {"filament_detected", "enabled", "detection_count"}},
          {"filament_motion_sensor encoder",
           Want::Has,
           {"filament_detected", "enabled", "detection_count"}},
          {"hall_filament_width_sensor", Want::Has, {"Diameter", "Raw"}},
          {"tsl1401cl_filament_width_sensor", Want::Has, {"Diameter", "Raw"}}}},
        {"probe", {"probe"}, {{"probe", Want::Only, kProbeFields}}},
        {"bltouch", {"bltouch"}, {{"bltouch", Want::Only, kProbeFields}}},
        {"smart_effector", {"smart_effector"}, {{"smart_effector", Want::Only, kProbeFields}}},
        {"beacon, no usable last_query",
         {"beacon"},
         {{"beacon", Want::Only, {"last_z_result", "z_offset", "name"}}}},
        {"probe_eddy_current btt, no usable last_query",
         {"probe_eddy_current btt"},
         {{"probe_eddy_current btt", Want::Only, {"last_z_result", "z_offset", "name"}}}},
        {"Cartographer reads its status from the probe object",
         {"probe", "cartographer"},
         {{"probe", Want::Only, kProbeFields}, {"cartographer", Want::Only, {"touch"}}}},
        {"the probe alias beside the specific object",
         {"bltouch", "probe"},
         {{"bltouch", Want::Only, kProbeFields}, {"probe", Want::Absent, {}}}},
        {"an eddy object beside a Cartographer",
         {"probe", "probe_eddy_current carto", "cartographer"},
         {{"probe", Want::Only, kProbeFields},
          {"cartographer", Want::Only, {"touch"}},
          {"probe_eddy_current carto", Want::Absent, {}}}},
        {"accelerometer and probe-named macro",
         {"adxl345", "gcode_macro probe_wrapper"},
         {{"adxl345", Want::Absent, {}}, {"gcode_macro probe_wrapper", Want::Absent, {}}}},
        {"idle_timeout and system_stats",
         {"idle_timeout", "system_stats"},
         {{"idle_timeout", Want::Only, {"state"}}, {"system_stats", Want::Absent, {}}}},
        {"fan_feedback",
         {"fan_feedback"},
         {{"fan_feedback",
           Want::Has,
           {"fan0_speed", "fan1_speed", "fan2_speed", "fan3_speed", "fan4_speed", "fan5_speed",
            "fan6_speed", "fan7_speed", "fan8_speed", "fan9_speed"}}}},
        // MCU reads ride this one subscription: a second subscribe would replace it
        {"MCUs beside the heaters",
         {"mcu", "mcu host", "mcu e0", "mcu e1", "extruder", "heater_bed"},
         {{"mcu", Want::Has, {"last_stats"}},
          {"mcu host", Want::Has, {"last_stats"}},
          {"mcu e0", Want::Has, {"last_stats"}},
          {"mcu e1", Want::Has, {"last_stats"}},
          {"extruder", Want::Has, {"temperature", "target"}},
          {"heater_bed", Want::Has, {"temperature", "target"}},
          {"print_stats", Want::Has, {"state"}},
          {"virtual_sdcard", Want::Has, {"progress"}}}},
        {"mains monitor", {"power_loss_check"}, {{"power_loss_check", Want::Present, {}}}},
        // Only the bare name is the mains monitor
        {"per-extruder mains siblings only",
         {"power_loss_check e0", "power_loss_check e1"},
         {{"power_loss_check", Want::Absent, {}}}},
        // Two modules read the object, so their fields are unioned
        {"enclosure top and chamber air",
         {"purifier", "fm175xx_reader"},
         {{"purifier",
           Want::Only,
           {"power_detected", "mode", "critical_chamber_temp", "inner_fan_work_time", "exhaust_fan",
            "inner_fan"}}}},
        {"no purifier",
         {"extruder"},
         {{"purifier", Want::Absent, {}},
          {"save_variables", Want::Absent, {}},
          {"ff_vds", Want::Absent, {}}}},
        {"purifier without the firmware marker", {"purifier"}, {{"purifier", Want::Absent, {}}}},
        // ZMOD keeps the real z-offset in save_variables, not in gcode_move
        {"ZMOD macro",
         {"gcode_macro SAVE_ZMOD_DATA", "gcode_macro _TEST_POINT", "extruder"},
         {{"save_variables", Want::Present, {}}}},
        {"ZMOD macro in lower case",
         {"gcode_macro save_zmod_data", "gcode_macro _test_point"},
         {{"save_variables", Want::Present, {}}}},
        {"no ZMOD macro",
         {"gcode_macro START_PRINT", "extruder"},
         {{"save_variables", Want::Absent, {}}}},
        {"layer-pause state macro without the scheduling macros",
         {"gcode_macro SET_PRINT_STATS_INFO"},
         {{"gcode_macro SET_PRINT_STATS_INFO", Want::Absent, {}}}},
        {"layer-pause macros",
         {"gcode_macro SET_PAUSE_NEXT_LAYER", "gcode_macro SET_PAUSE_AT_LAYER",
          "gcode_macro SET_PRINT_STATS_INFO"},
         {{"gcode_macro SET_PRINT_STATS_INFO",
           Want::Only,
           {"pause_next_layer", "pause_at_layer"}}}},
        {"native standalone dryer",
         {"ff_vds"},
         {{"ff_vds",
           Want::Only,
           {"connected", "error", "bootloader", "comm_fault", "max_temp", "max_minutes", "config",
            "chamber_a", "chamber_b"}}}},
    };
    for (const auto& r : rows) {
        INFO(r.name);
        DiscoveryFixture fx;
        for (const char* object : r.objects) {
            fx.add(object);
        }
        const json subs = fx.build();
        for (const auto& e : r.expect) {
            CAPTURE(e.object);
            if (e.want == Want::Absent) {
                CHECK_FALSE(subs.contains(e.object));
                continue;
            }
            REQUIRE(subs.contains(e.object));
            if (e.want == Want::Whole) {
                CHECK(subs[e.object].is_null());
            }
            for (const char* field : e.fields) {
                CAPTURE(field);
                CHECK(has_field(subs, e.object, field) == (e.want != Want::Lacks));
            }
            if (e.want == Want::Only) {
                CHECK(subs[e.object].size() == e.fields.size());
            }
        }
    }
}

TEST_CASE("Subscription: loaded leveling-skip wrappers subscribe their gates and flags",
          "[moonraker][subscription][skip_wrappers]") {
    using helix::skip_wrappers::Op;
    DiscoveryFixture fx;
    PrinterDiscovery hw;
    hw.parse_objects(json::array({"bed_mesh", "quad_gantry_level"}));

    SECTION("active wrappers") {
        hw.set_skip_wrappers({Op::BedMesh, Op::Qgl}, {Op::BedMesh, Op::Qgl});
        const json subs = fx.build(hw);
        CHECK(has_field(subs, "quad_gantry_level", "applied"));
        CHECK(has_field(subs, "gcode_macro _HELIX_PREP", "run_qgl"));
        CHECK(has_field(subs, "gcode_macro _HELIX_PREP", "run_bed_mesh"));
    }
    SECTION("wrappable but not loaded") {
        hw.set_skip_wrappers({Op::BedMesh, Op::Qgl}, {});
        const json subs = fx.build(hw);
        CHECK_FALSE(subs.contains("gcode_macro _HELIX_PREP"));
        CHECK_FALSE(subs.contains("quad_gantry_level"));
    }
}
