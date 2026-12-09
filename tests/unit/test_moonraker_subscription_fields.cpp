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

TEST_CASE("Subscription: core motion objects subscribe every field their parsers read",
          "[moonraker][subscription]") {
    DiscoveryFixture fx;
    json subs = fx.build();

    SECTION("toolhead — printer_motion_state.cpp lines 70-107") {
        // Parser reads: position, max_velocity, homed_axes,
        //               axis_minimum, axis_maximum (kinematic envelope)
        REQUIRE(has_field(subs, "toolhead", "position"));
        REQUIRE(has_field(subs, "toolhead", "max_velocity"));
        REQUIRE(has_field(subs, "toolhead", "homed_axes"));
        REQUIRE(has_field(subs, "toolhead", "axis_minimum"));
        REQUIRE(has_field(subs, "toolhead", "axis_maximum"));
    }

    SECTION("gcode_move — printer_motion_state.cpp lines 117-167") {
        // Parser reads: gcode_position, speed, speed_factor, extrude_factor, homing_origin
        REQUIRE(has_field(subs, "gcode_move", "gcode_position"));
        REQUIRE(has_field(subs, "gcode_move", "speed"));
        REQUIRE(has_field(subs, "gcode_move", "speed_factor"));
        REQUIRE(has_field(subs, "gcode_move", "extrude_factor"));
        REQUIRE(has_field(subs, "gcode_move", "homing_origin"));
    }

    SECTION("motion_report - PrinterMotionState motion_report parser") {
        REQUIRE(has_field(subs, "motion_report", "live_position"));
        REQUIRE(has_field(subs, "motion_report", "live_velocity"));
        REQUIRE(has_field(subs, "motion_report", "live_extruder_velocity"));
    }

    SECTION("webhooks — printer_state.cpp lines 441-463") {
        REQUIRE(has_field(subs, "webhooks", "state"));
        REQUIRE(has_field(subs, "webhooks", "state_message"));
    }

    SECTION("display_status — printer_print_state.cpp + print_start_collector.cpp") {
        REQUIRE(has_field(subs, "display_status", "message"));
        REQUIRE(has_field(subs, "display_status", "progress"));
    }
}

TEST_CASE("Subscription: print_stats fields cover printer_print_state reads",
          "[moonraker][subscription]") {
    DiscoveryFixture fx;
    json subs = fx.build();

    // printer_print_state reads: state, filename, info, estimated_time,
    //   filament_used, print_duration, total_duration
    REQUIRE(has_field(subs, "print_stats", "state"));
    REQUIRE(has_field(subs, "print_stats", "filename"));
    REQUIRE(has_field(subs, "print_stats", "info"));
    REQUIRE(has_field(subs, "print_stats", "estimated_time"));
    REQUIRE(has_field(subs, "print_stats", "filament_used"));
    REQUIRE(has_field(subs, "print_stats", "print_duration"));
    REQUIRE(has_field(subs, "print_stats", "total_duration"));
}

TEST_CASE("Subscription: virtual_sdcard fields cover printer_print_state reads",
          "[moonraker][subscription]") {
    DiscoveryFixture fx;
    json subs = fx.build();

    // virtual_sdcard provides: progress (always), layer / layer_count
    // (fallback for SET_PRINT_STATS_INFO-less slicers — see
    // PrinterPrintState::update_from_status precedence logic), and
    // is_active (drives Resume vs Restart UX when SD playback is
    // deactivated by a firmware exception).
    REQUIRE(has_field(subs, "virtual_sdcard", "progress"));
    REQUIRE(has_field(subs, "virtual_sdcard", "layer"));
    REQUIRE(has_field(subs, "virtual_sdcard", "layer_count"));
    REQUIRE(has_field(subs, "virtual_sdcard", "is_active"));
}

TEST_CASE("Subscription: power-loss recovery and pause-cause fields follow the firmware",
          "[moonraker][subscription][plr]") {
    SECTION("mainline Klipper gets the probe marker and recovery file only") {
        DiscoveryFixture fx;
        json subs = fx.build();
        CHECK(has_field(subs, "print_stats", "power_loss"));
        CHECK(has_field(subs, "virtual_sdcard", "file_path"));
        CHECK_FALSE(has_field(subs, "print_stats", "exception"));
        CHECK_FALSE(has_field(subs, "virtual_sdcard", "pl_env_valid"));
    }

    SECTION("the firmware that publishes them gets the pause cause and snapshot flag") {
        // The structured pause cause feeds defect detection and the resume
        // classifier; the snapshot flag is that firmware's recovery offer.
        DiscoveryFixture fx;
        fx.add("filament_detect");
        json subs = fx.build();
        CHECK(has_field(subs, "print_stats", "exception"));
        CHECK(has_field(subs, "virtual_sdcard", "pl_env_valid"));
        CHECK(has_field(subs, "virtual_sdcard", "file_path"));
        CHECK(has_field(subs, "print_stats", "state"));
        CHECK(has_field(subs, "virtual_sdcard", "progress"));
    }

    SECTION("the recovery macro adds save_variables with every field") {
        DiscoveryFixture fx;
        fx.add("gcode_macro DETECT_INTERRUPTION");
        json subs = fx.build();
        REQUIRE(subs.contains("save_variables"));
        CHECK(subs["save_variables"].is_null());
    }
}

TEST_CASE("Subscription: heaters narrow to {temperature, target, power}, extruders add "
          "pressure advance and the fitted nozzle",
          "[moonraker][subscription]") {
    DiscoveryFixture fx;
    fx.add("extruder");
    fx.add("extruder1");
    fx.add("heater_bed");
    fx.add("heater_generic chamber");

    json subs = fx.build();

    for (const auto& heater : {"extruder", "extruder1", "heater_bed", "heater_generic chamber"}) {
        CAPTURE(heater);
        REQUIRE(has_field(subs, heater, "temperature"));
        REQUIRE(has_field(subs, heater, "target"));
        // Duty distinguishes an element working flat out from one ticking over
        // at the same temperature, which is what the power readouts render.
        REQUIRE(has_field(subs, heater, "power"));
        // An extruder also carries its pressure advance and the model it runs
        // under, the readback the PA tuning screens display, and the nozzle the
        // firmware reports fitted, which the fit check reads; nothing else is
        // subscribed.
        const bool extruder = std::string(heater).rfind("extruder", 0) == 0;
        if (extruder) {
            for (const char* field :
                 {"pressure_advance", "pressure_advance_model", "linear_advance",
                  "nonlinear_offset", "linearization_velocity", "time_offset", "smooth_time",
                  "nozzle_diameter", "nozzle_volume_type"}) {
                CAPTURE(field);
                REQUIRE(has_field(subs, heater, field));
            }
        }
        REQUIRE(subs[heater].size() == (extruder ? 12u : 3u));
    }
}

TEST_CASE("Subscription: temp sensors narrow to {temperature, humidity}",
          "[moonraker][subscription]") {
    DiscoveryFixture fx;
    fx.add("temperature_sensor enclosure");

    json subs = fx.build();

    // "humidity" is requested alongside "temperature" so humidity-capable env
    // sensors (Happy Hare filament dryer) stream %RH; temperature-only sensors
    // simply have Moonraker omit the absent field. Narrowing contract: no MORE
    // than these two fields stream back.
    REQUIRE(has_field(subs, "temperature_sensor enclosure", "temperature"));
    REQUIRE(has_field(subs, "temperature_sensor enclosure", "humidity"));
    REQUIRE(subs["temperature_sensor enclosure"].size() == 2);
}

TEST_CASE("Subscription: humidity sensor chips are subscribed with humidity",
          "[moonraker][subscription]") {
    DiscoveryFixture fx;
    fx.add("htu21d box");
    fx.add("bme280 chamber");
    fx.add("sht3x enclosure");
    fx.add("aht10 dryer");
    fx.add("aht20 box");
    // QIDI's box temp/humidity chip ("aht20_f heater_box1" → {temperature,
    // humidity}); confirmed on a stock Q2 (#1022). Without humidity in its
    // subscription the dryer overlay never gets box humidity.
    fx.add("aht20_f heater_box1");

    json subs = fx.build();

    for (const auto& s : {"htu21d box", "bme280 chamber", "sht3x enclosure", "aht10 dryer",
                          "aht20 box", "aht20_f heater_box1"}) {
        CAPTURE(s);
        REQUIRE(has_field(subs, s, "temperature"));
        REQUIRE(has_field(subs, s, "humidity"));
    }
}

TEST_CASE("Subscription: fan field shape varies by object type", "[moonraker][subscription]") {
    DiscoveryFixture fx;
    fx.add("fan");
    fx.add("heater_fan hotend_fan");
    fx.add("fan_generic part_cooling");
    fx.add("controller_fan board_fan");
    fx.add("temperature_fan chamber");
    fx.add("output_pin fan0");

    json subs = fx.build();

    SECTION("standard fans: {speed, rpm}") {
        for (const auto& f : {"fan", "heater_fan hotend_fan", "fan_generic part_cooling",
                              "controller_fan board_fan"}) {
            CAPTURE(f);
            REQUIRE(has_field(subs, f, "speed"));
            REQUIRE(has_field(subs, f, "rpm"));
            REQUIRE(subs[f].size() == 2);
        }
    }

    SECTION("temperature_fan: {temperature, target, speed, rpm} (sensor + fan union)") {
        REQUIRE(has_field(subs, "temperature_fan chamber", "temperature"));
        REQUIRE(has_field(subs, "temperature_fan chamber", "target"));
        REQUIRE(has_field(subs, "temperature_fan chamber", "speed"));
        REQUIRE(has_field(subs, "temperature_fan chamber", "rpm"));
    }

    SECTION("output_pin fan: {value} (Creality-style)") {
        REQUIRE(has_field(subs, "output_pin fan0", "value"));
        REQUIRE(subs["output_pin fan0"].size() == 1);
    }
}

TEST_CASE("Subscription: LEDs narrow by type", "[moonraker][subscription]") {
    DiscoveryFixture fx;
    fx.add("neopixel chamber");
    fx.add("dotstar accent");
    fx.add("led status");
    fx.add("output_pin lamp");

    json subs = fx.build();

    SECTION("native LEDs: {color_data}") {
        for (const auto& led : {"neopixel chamber", "dotstar accent", "led status"}) {
            CAPTURE(led);
            REQUIRE(has_field(subs, led, "color_data"));
            REQUIRE(subs[led].size() == 1);
        }
    }

    SECTION("output_pin LEDs: {value}") {
        REQUIRE(has_field(subs, "output_pin lamp", "value"));
        REQUIRE(subs["output_pin lamp"].size() == 1);
    }
}

TEST_CASE("Subscription: led_effect objects narrow to {enabled} (per-frame storm)",
          "[moonraker][subscription]") {
    DiscoveryFixture fx;
    fx.add("led_effect breathing");
    fx.add("led_effect fire");
    fx.add("neopixel chamber");

    json subs = fx.build();

    REQUIRE(has_field(subs, "led_effect breathing", "enabled"));
    REQUIRE(has_field(subs, "led_effect fire", "enabled"));
    // Must be exactly {enabled} — anything else burns the per-frame win
    REQUIRE(subs["led_effect breathing"].size() == 1);
    REQUIRE(subs["led_effect fire"].size() == 1);
}

TEST_CASE("Subscription: AFC objects narrow per type", "[moonraker][subscription]") {
    DiscoveryFixture fx;
    fx.add("AFC");
    fx.add("AFC_stepper lane1");
    fx.add("AFC_lane lane2");
    fx.add("AFC_hub turtle1");
    fx.add("AFC_buffer buffer1");
    fx.add("AFC_extruder extruder");
    fx.add("AFC_BoxTurtle turtle1");
    fx.add("AFC_led lane1_led");

    json subs = fx.build();

    SECTION("AFC top-level reads ams_backend_afc.cpp apply_afc_state") {
        REQUIRE(has_field(subs, "AFC", "current_load"));
        REQUIRE(has_field(subs, "AFC", "current_lane"));
        REQUIRE(has_field(subs, "AFC", "current_state"));
        REQUIRE(has_field(subs, "AFC", "filament_loaded"));
        REQUIRE(has_field(subs, "AFC", "lane_loaded"));
        REQUIRE(has_field(subs, "AFC", "system"));
        REQUIRE(has_field(subs, "AFC", "units"));
        REQUIRE(has_field(subs, "AFC", "next_lane"));
    }

    SECTION("AFC_stepper / AFC_lane: apply_lane_status fields") {
        for (const auto& obj : {"AFC_stepper lane1", "AFC_lane lane2"}) {
            CAPTURE(obj);
            REQUIRE(has_field(subs, obj, "prep"));
            REQUIRE(has_field(subs, obj, "load"));
            REQUIRE(has_field(subs, obj, "color"));
            REQUIRE(has_field(subs, obj, "material"));
            REQUIRE(has_field(subs, obj, "spool_id"));
            REQUIRE(has_field(subs, obj, "tool_loaded"));
            REQUIRE(has_field(subs, obj, "weight"));
            REQUIRE(has_field(subs, obj, "buffer_status"));
            REQUIRE(has_field(subs, obj, "filament_status"));
        }
    }

    SECTION("AFC_hub: apply_hub fields") {
        REQUIRE(has_field(subs, "AFC_hub turtle1", "state"));
        REQUIRE(has_field(subs, "AFC_hub turtle1", "afc_bowden_length"));
        REQUIRE(has_field(subs, "AFC_hub turtle1", "cut"));
    }

    SECTION("AFC_buffer: apply_buffer fields") {
        REQUIRE(has_field(subs, "AFC_buffer buffer1", "state"));
        REQUIRE(has_field(subs, "AFC_buffer buffer1", "distance_to_fault"));
        REQUIRE(has_field(subs, "AFC_buffer buffer1", "error_sensitivity"));
        REQUIRE(has_field(subs, "AFC_buffer buffer1", "fault_detection_enabled"));
        REQUIRE(has_field(subs, "AFC_buffer buffer1", "lanes"));
    }

    SECTION("AFC_extruder: apply_extruder_object fields") {
        REQUIRE(has_field(subs, "AFC_extruder extruder", "lane_loaded"));
        REQUIRE(has_field(subs, "AFC_extruder extruder", "tool_end_status"));
        REQUIRE(has_field(subs, "AFC_extruder extruder", "tool_start_status"));
        // The mounted head on a toolchanger (#2191), and its swap state.
        REQUIRE(has_field(subs, "AFC_extruder extruder", "on_shuttle"));
        REQUIRE(has_field(subs, "AFC_extruder extruder", "status"));
        REQUIRE(has_field(subs, "AFC_extruder extruder", "next_pickup"));
        REQUIRE(has_field(subs, "AFC_extruder extruder", "is_standalone"));
        REQUIRE(has_field(subs, "AFC_extruder extruder", "extruder_name"));
    }

    SECTION("Unit-level (AFC_BoxTurtle): apply_unit_object fields") {
        REQUIRE(has_field(subs, "AFC_BoxTurtle turtle1", "lanes"));
        REQUIRE(has_field(subs, "AFC_BoxTurtle turtle1", "extruders"));
        REQUIRE(has_field(subs, "AFC_BoxTurtle turtle1", "hubs"));
        REQUIRE(has_field(subs, "AFC_BoxTurtle turtle1", "buffers"));
    }

    SECTION("AFC_led: dropped entirely (no parser)") {
        REQUIRE_FALSE(subs.contains("AFC_led lane1_led"));
    }
}

// The subscription is a strict allowlist, so a field dropped from these lists
// silently never reaches the AFC parsers. Pin the lists exactly.
TEST_CASE("Subscription: AFC field lists are exactly the parsers' inputs",
          "[moonraker][subscription][afc]") {
    DiscoveryFixture fx;
    fx.add("AFC");
    fx.add("AFC_stepper lane1");
    fx.add("AFC_lane lane2");
    fx.add("AFC_hub turtle1");
    fx.add("AFC_buffer buffer1");
    fx.add("AFC_extruder extruder");
    fx.add("AFC_BoxTurtle turtle1");
    json subs = fx.build();

    const json state = json::array({"connected",
                                    "bypass_state",
                                    "quiet_mode",
                                    "current_load",
                                    "current_lane",
                                    "current_state",
                                    "current_tool",
                                    "current_toolchange",
                                    "error_state",
                                    "filament_loaded",
                                    "lane_loaded",
                                    "led_state",
                                    "message",
                                    "name",
                                    "number_of_toolchanges",
                                    "num_extruders",
                                    "status",
                                    "system",
                                    "tool_sensor_after_extruder",
                                    "tool_stn",
                                    "tool_stn_unload",
                                    "type",
                                    "units",
                                    "lanes",
                                    "hubs",
                                    "extruders",
                                    "buffers",
                                    "maps",
                                    "next_lane",
                                    "multiple_tool_mapping",
                                    "position_saved",
                                    "spoolman",
                                    "version"});
    const json stepper = json::array({"bed_temp",
                                      "buffer_status",
                                      "color",
                                      "current_map",
                                      "dist_hub",
                                      "endstops",
                                      "extruder",
                                      "extruder_temp",
                                      "filament_name",
                                      "filament_status",
                                      "filament_status_led",
                                      "hub",
                                      "initial_weight",
                                      "lane",
                                      "load",
                                      "loaded_to_hub",
                                      "map",
                                      "material",
                                      "multi_color_hexes",
                                      "prep",
                                      "remember_spool",
                                      "runout_lane",
                                      "selector",
                                      "spool_id",
                                      "spool_vendor",
                                      "status",
                                      "td1_color",
                                      "td1_scan_time",
                                      "td1_td",
                                      "tool_loaded",
                                      "vendor_name",
                                      "weight"});

    CHECK(subs["AFC"] == state);
    CHECK(subs["AFC_stepper lane1"] == stepper);
    CHECK(subs["AFC_lane lane2"] == stepper);
    CHECK(subs["AFC_hub turtle1"] == json::array({"state", "afc_bowden_length", "cut"}));
    CHECK(subs["AFC_buffer buffer1"] ==
          json::array({"state", "distance_to_fault", "error_sensitivity", "fault_detection_enabled",
                       "lanes", "active_lane", "fault_timer", "multiplier", "multiplier_high",
                       "multiplier_low", "rotation_distance", "set_point", "smoothed_fps"}));
    CHECK(
        subs["AFC_extruder extruder"] ==
        json::array({"extruder_name", "is_standalone", "lane_loaded", "next_pickup", "on_shuttle",
                     "status", "tool_end", "tool_end_status", "tool_start", "tool_start_status"}));
    // A unit object also carries an ACE's dryer, climate and what it is doing, and a CFS unit's
    // lane tags.
    CHECK(subs["AFC_BoxTurtle turtle1"] ==
          json::array({"lanes", "extruders", "hubs", "buffers", "cfs", "ace_dryer",
                       "ace_dryer_target", "ace_dryer_remain", "ace_dryer_duration", "ace_temp",
                       "ace_humidity", "ace_slots", "ace_status", "ace_action"}));
}

TEST_CASE("Subscription: bed_mesh covers moonraker_advanced_api parser",
          "[moonraker][subscription]") {
    DiscoveryFixture fx;
    json subs = fx.build();

    REQUIRE(has_field(subs, "bed_mesh", "profile_name"));
    REQUIRE(has_field(subs, "bed_mesh", "probed_matrix"));
    REQUIRE(has_field(subs, "bed_mesh", "mesh_min"));
    REQUIRE(has_field(subs, "bed_mesh", "mesh_max"));
    REQUIRE(has_field(subs, "bed_mesh", "mesh_params"));
    REQUIRE(has_field(subs, "bed_mesh", "profiles"));
}

TEST_CASE("Subscription: exclude_object covers printer_state reads", "[moonraker][subscription]") {
    DiscoveryFixture fx;
    json subs = fx.build();

    REQUIRE(has_field(subs, "exclude_object", "objects"));
    REQUIRE(has_field(subs, "exclude_object", "excluded_objects"));
    REQUIRE(has_field(subs, "exclude_object", "current_object"));
}

TEST_CASE("Subscription: calibration objects narrow to read fields", "[moonraker][subscription]") {
    DiscoveryFixture fx;
    json subs = fx.build();

    SECTION("manual_probe — printer_calibration_state.cpp lines 61-89") {
        REQUIRE(has_field(subs, "manual_probe", "is_active"));
        REQUIRE(has_field(subs, "manual_probe", "z_position"));
    }

    SECTION("stepper_enable — printer_calibration_state.cpp lines 107-128") {
        REQUIRE(has_field(subs, "stepper_enable", "steppers"));
    }
}

TEST_CASE("Subscription: firmware_retraction subscribed only when discovered",
          "[moonraker][subscription]") {
    SECTION("absent when no firmware_retraction in objects list") {
        DiscoveryFixture fx;
        json subs = fx.build();
        REQUIRE_FALSE(subs.contains("firmware_retraction"));
    }

    SECTION("present with all four tunables when discovered") {
        DiscoveryFixture fx;
        fx.add("firmware_retraction");
        json subs = fx.build();
        REQUIRE(has_field(subs, "firmware_retraction", "retract_length"));
        REQUIRE(has_field(subs, "firmware_retraction", "retract_speed"));
        REQUIRE(has_field(subs, "firmware_retraction", "unretract_extra_length"));
        REQUIRE(has_field(subs, "firmware_retraction", "unretract_speed"));
    }
}

TEST_CASE("Subscription: filament + width sensors narrow correctly", "[moonraker][subscription]") {
    DiscoveryFixture fx;
    fx.add("filament_switch_sensor runout");
    fx.add("filament_motion_sensor encoder");
    fx.add("hall_filament_width_sensor");
    fx.add("tsl1401cl_filament_width_sensor");

    json subs = fx.build();

    SECTION("filament sensors: {filament_detected, enabled, detection_count}") {
        for (const auto& s : {"filament_switch_sensor runout", "filament_motion_sensor encoder"}) {
            CAPTURE(s);
            REQUIRE(has_field(subs, s, "filament_detected"));
            REQUIRE(has_field(subs, s, "enabled"));
            REQUIRE(has_field(subs, s, "detection_count"));
        }
    }

    SECTION("width sensors: {Diameter, Raw}") {
        for (const auto& s : {"hall_filament_width_sensor", "tsl1401cl_filament_width_sensor"}) {
            CAPTURE(s);
            REQUIRE(has_field(subs, s, "Diameter"));
            REQUIRE(has_field(subs, s, "Raw"));
        }
    }
}

TEST_CASE("Subscription: probe objects narrow to ProbeSensorManager reads",
          "[moonraker][subscription][probe]") {
    const auto build_with = [](std::initializer_list<const char*> names) {
        DiscoveryFixture fx;
        for (const auto& name : names) {
            fx.add(name);
        }
        return fx.build();
    };
    const auto requires_fields = [](const json& subs, const char* obj,
                                    std::initializer_list<const char*> fields) {
        CAPTURE(obj);
        REQUIRE(subs.contains(obj));
        for (const auto* f : fields) {
            CAPTURE(f);
            REQUIRE(has_field(subs, obj, f));
        }
        REQUIRE(subs[obj].size() == fields.size());
    };

    // z_offset is requested everywhere: the Creality and QIDI forks publish it
    // on their probe, and Klipper answers a module without it with null. name
    // says which folded section a multi-coil probe is using.
    SECTION("ProbeCommandHelper objects: last_query + last_z_result + z_offset + name") {
        for (const auto* name : {"probe", "bltouch", "smart_effector"}) {
            requires_fields(build_with({name}), name,
                            {"last_query", "last_z_result", "z_offset", "name"});
        }
    }

    SECTION("objects with no usable last_query: last_z_result + z_offset + name") {
        requires_fields(build_with({"beacon"}), "beacon", {"last_z_result", "z_offset", "name"});
        requires_fields(build_with({"probe_eddy_current btt"}), "probe_eddy_current btt",
                        {"last_z_result", "z_offset", "name"});
    }

    SECTION("Cartographer reads its status from the probe object it registers") {
        json subs = build_with({"probe", "cartographer"});
        requires_fields(subs, "probe", {"last_query", "last_z_result", "z_offset", "name"});
        // Only its touch setup comes from its own object.
        requires_fields(subs, "cartographer", {"touch"});
    }

    SECTION("the [probe] alias is not subscribed beside the specific object") {
        json subs = build_with({"bltouch", "probe"});
        requires_fields(subs, "bltouch", {"last_query", "last_z_result", "z_offset", "name"});
        REQUIRE_FALSE(subs.contains("probe"));
    }

    SECTION("an eddy object beside a Cartographer is not subscribed") {
        json subs = build_with({"probe", "probe_eddy_current carto", "cartographer"});
        requires_fields(subs, "probe", {"last_query", "last_z_result", "z_offset", "name"});
        requires_fields(subs, "cartographer", {"touch"});
        REQUIRE_FALSE(subs.contains("probe_eddy_current carto"));
    }

    SECTION("accelerometers and probe-named macros are not probes") {
        json subs = build_with({"adxl345", "gcode_macro probe_wrapper"});
        REQUIRE_FALSE(subs.contains("adxl345"));
        REQUIRE_FALSE(subs.contains("gcode_macro probe_wrapper"));
    }
}

TEST_CASE("Subscription: toolchanger + per-tool fields cover ToolState reads",
          "[moonraker][subscription]") {
    DiscoveryFixture fx;
    fx.add("toolchanger");
    fx.add("tool T0");
    fx.add("tool T1");
    json subs = fx.build();

    SECTION("toolchanger reads status, tool_number, tool_numbers, tool_names") {
        REQUIRE(has_field(subs, "toolchanger", "status"));
        REQUIRE(has_field(subs, "toolchanger", "tool_number"));
        REQUIRE(has_field(subs, "toolchanger", "tool_numbers"));
        REQUIRE(has_field(subs, "toolchanger", "tool_names"));
    }

    SECTION("per-tool reads active/mounted/detect_state/offsets/extruder/fan") {
        for (const auto& tool : {"tool T0", "tool T1"}) {
            CAPTURE(tool);
            REQUIRE(has_field(subs, tool, "active"));
            REQUIRE(has_field(subs, tool, "mounted"));
            REQUIRE(has_field(subs, tool, "detect_state"));
            REQUIRE(has_field(subs, tool, "gcode_x_offset"));
            REQUIRE(has_field(subs, tool, "gcode_y_offset"));
            REQUIRE(has_field(subs, tool, "gcode_z_offset"));
            REQUIRE(has_field(subs, tool, "extruder"));
            REQUIRE(has_field(subs, tool, "fan"));
        }
    }
}

TEST_CASE("Subscription: print-start macros narrow to boolean flags", "[moonraker][subscription]") {
    DiscoveryFixture fx;
    json subs = fx.build();

    REQUIRE(has_field(subs, "gcode_macro _START_PRINT", "print_started"));
    REQUIRE(has_field(subs, "gcode_macro START_PRINT", "preparation_done"));
    REQUIRE(has_field(subs, "gcode_macro _HELIX_STATE", "print_started"));
}

TEST_CASE("Subscription: system_stats dropped; idle_timeout narrowed to state",
          "[moonraker][subscription]") {
    DiscoveryFixture fx;
    fx.add("idle_timeout");
    fx.add("system_stats");
    json subs = fx.build();

    // system_stats is unread by any production parser; subscription must skip it.
    REQUIRE_FALSE(subs.contains("system_stats"));

    // idle_timeout IS subscribed — its state is Klipper's canonical busy flag,
    // read by PrinterCalibrationState to drive the blocking-non-print-operation
    // signal. Narrowed to the single "state" field to limit notifications.
    REQUIRE(subs.contains("idle_timeout"));
    REQUIRE(has_field(subs, "idle_timeout", "state"));
}

TEST_CASE("Subscription: fan_feedback subscribed only when present", "[moonraker][subscription]") {
    SECTION("absent on hardware without fan_feedback") {
        DiscoveryFixture fx;
        json subs = fx.build();
        REQUIRE_FALSE(subs.contains("fan_feedback"));
    }

    SECTION("present with fan0..fan9_speed when discovered") {
        DiscoveryFixture fx;
        fx.add("fan_feedback");
        json subs = fx.build();
        for (int i = 0; i < 10; ++i) {
            std::string field = "fan" + std::to_string(i) + "_speed";
            CAPTURE(field);
            REQUIRE(has_field(subs, "fan_feedback", field));
        }
    }
}

// Only the Happy Hare backend reads `mmu`; other filament systems never publish it.
TEST_CASE("Subscription: mmu subscribed only for Happy Hare", "[moonraker][subscription]") {
    SECTION("Happy Hare subscribes mmu") {
        DiscoveryFixture fx;
        fx.add("mmu");
        json subs = fx.build();
        REQUIRE(has_field(subs, "mmu", "gate"));
    }

    SECTION("CFS does not subscribe mmu") {
        DiscoveryFixture fx;
        fx.add("box");
        json subs = fx.build();
        REQUIRE_FALSE(subs.contains("mmu"));
    }
}

// MCU subscriptions cover MoonrakerPerformanceSource's reads. These MUST ride
// the single union subscription built here — Moonraker docs:
// "A new request will override a previous request." A separate
// printer.objects.subscribe call from PerformanceSource would wipe the entire
// subscription, severing notify_status_update for heaters / print_stats /
// fans / AFC. Breaking this guard freezes the core UI.
TEST_CASE("Subscription: MCU objects narrow to PerformanceSource reads",
          "[moonraker][subscription]") {
    SECTION("none subscribed when no MCU objects discovered") {
        DiscoveryFixture fx;
        // No MCU added — this is the "before discovery" / mock-printer case.
        json subs = fx.build();
        REQUIRE_FALSE(subs.contains("mcu"));
    }

    SECTION("primary mcu subscribes last_stats") {
        DiscoveryFixture fx;
        fx.add("mcu");
        json subs = fx.build();

        // on_mcu_status_update reads last_stats.mcu_awake and
        // last_stats.bytes_retransmit — both arrive in the same last_stats
        // dict (Klipper Status_Reference.html#mcu). Top-level
        // bytes_retransmit does NOT exist; subscribing to it was a no-op.
        REQUIRE(has_field(subs, "mcu", "last_stats"));
    }

    SECTION("secondary MCUs (host + per-toolhead) each subscribe last_stats") {
        DiscoveryFixture fx;
        fx.add("mcu");
        fx.add("mcu host");
        fx.add("mcu e0");
        fx.add("mcu e1");
        json subs = fx.build();

        for (const char* name : {"mcu", "mcu host", "mcu e0", "mcu e1"}) {
            CAPTURE(name);
            REQUIRE(has_field(subs, name, "last_stats"));
        }
    }

    SECTION("MCU subscription coexists with heater/print_stats — the v0.99.68 outage was about "
            "replacement") {
        DiscoveryFixture fx;
        fx.add("mcu");
        fx.add("mcu host");
        fx.add("extruder");
        fx.add("heater_bed");
        json subs = fx.build();

        // The point of the union subscription: adding MCU objects must NOT
        // wipe the heaters that v0.99.68's separate subscribe call clobbered.
        REQUIRE(has_field(subs, "mcu", "last_stats"));
        REQUIRE(has_field(subs, "mcu host", "last_stats"));
        REQUIRE(has_field(subs, "extruder", "temperature"));
        REQUIRE(has_field(subs, "extruder", "target"));
        REQUIRE(has_field(subs, "heater_bed", "temperature"));
        REQUIRE(has_field(subs, "heater_bed", "target"));
        // print_stats and virtual_sdcard are core; should always be present.
        REQUIRE(has_field(subs, "print_stats", "state"));
        REQUIRE(has_field(subs, "virtual_sdcard", "progress"));
    }
}

TEST_CASE("Subscription: fault-code firmware subscribes its standing-fault object",
          "[moonraker][subscription]") {
    SECTION("exception_manager discovered -> subscribed") {
        // A fault that survived a restart is never printed to the console
        // again, so the exceptions array in this object is the only channel
        // that carries it.
        DiscoveryFixture fx;
        fx.add("exception_manager");
        json subs = fx.build();

        REQUIRE(subs.contains("exception_manager"));
    }

    SECTION("no fault-code object -> not subscribed") {
        // Printers whose firmware does not report structured faults must not
        // subscribe an object nothing reads.
        DiscoveryFixture fx;
        fx.add("gcode_macro START_PRINT");
        fx.add("extruder");
        json subs = fx.build();

        REQUIRE_FALSE(subs.contains("exception_manager"));
    }
}

TEST_CASE("Subscription: a service-zone guard is subscribed for its print-area limit",
          "[moonraker][subscription][bounds]") {
    SECTION("extended_zone_transform discovered -> subscribed") {
        // Its standard_y_max caps whole-bed motion; axis_maximum alone reads
        // the widened service-zone envelope after a trip to the brush.
        DiscoveryFixture fx;
        fx.add("extended_zone_transform");
        json subs = fx.build();

        REQUIRE(subs.contains("extended_zone_transform"));
    }

    SECTION("no guard -> not subscribed") {
        DiscoveryFixture fx;
        fx.add("extruder");
        json subs = fx.build();

        REQUIRE_FALSE(subs.contains("extended_zone_transform"));
    }
}

TEST_CASE("Subscription: mains-monitor firmware subscribes its power-loss object",
          "[moonraker][subscription]") {
    SECTION("power_loss_check discovered -> subscribed") {
        // The debug bundle's printer-state query reads this object, so the
        // subscription keeps it arriving in status frames too.
        DiscoveryFixture fx;
        fx.add("power_loss_check");
        json subs = fx.build();

        REQUIRE(subs.contains("power_loss_check"));
    }

    SECTION("per-extruder siblings alone -> not subscribed") {
        // The firmware also publishes power_loss_check e0..e3, all
        // uninitialised. Only the bare name is the mains monitor; a prefix
        // match would subscribe a sibling that never takes a reading.
        DiscoveryFixture fx;
        fx.add("power_loss_check e0");
        fx.add("power_loss_check e1");
        json subs = fx.build();

        REQUIRE_FALSE(subs.contains("power_loss_check"));
    }
}

TEST_CASE("Subscription: enclosure-top firmware subscribes the fields it reads",
          "[moonraker][subscription][enclosure_top][chamber_air]") {
    SECTION("purifier discovered -> enclosure-top and chamber-air fields, unioned") {
        // Two modules read the object; a plain assignment would keep only the
        // later one's fields. The tachometer reading changes every tick and is
        // never subscribed.
        DiscoveryFixture fx;
        fx.add("purifier");
        fx.add("fm175xx_reader");
        json subs = fx.build();

        REQUIRE(subs.contains("purifier"));
        CHECK(subs["purifier"] == json::array({"power_detected", "mode", "critical_chamber_temp",
                                               "inner_fan_work_time", "exhaust_fan", "inner_fan"}));
    }

    SECTION("no purifier -> not subscribed") {
        DiscoveryFixture fx;
        fx.add("extruder");
        json subs = fx.build();

        REQUIRE_FALSE(subs.contains("purifier"));
    }

    SECTION("a purifier without the firmware's marker -> not subscribed") {
        DiscoveryFixture fx;
        fx.add("purifier");
        json subs = fx.build();

        REQUIRE_FALSE(subs.contains("purifier"));
    }
}

TEST_CASE("Subscription: ZMOD printers subscribe save_variables for the persisted z-offset",
          "[moonraker][subscription][zmod]") {
    SECTION("SAVE_ZMOD_DATA present -> save_variables subscribed") {
        // ZMOD zeroes gcode_move's live offset outside a print and keeps the real
        // one in save_variables' gcode_offsets. Without this subscription the
        // Z-offset row reads 0.000 whenever the printer is idle.
        DiscoveryFixture fx;
        fx.add("gcode_macro SAVE_ZMOD_DATA");
        fx.add("extruder");
        json subs = fx.build();

        REQUIRE(subs.contains("save_variables"));
    }

    SECTION("no ZMOD macro -> save_variables not subscribed") {
        // Every non-ZMOD printer must not pay for an object nothing reads.
        DiscoveryFixture fx;
        fx.add("gcode_macro START_PRINT");
        fx.add("extruder");
        json subs = fx.build();

        REQUIRE_FALSE(subs.contains("save_variables"));
    }

    SECTION("detection is case-insensitive like every other macro gate") {
        DiscoveryFixture fx;
        fx.add("gcode_macro save_zmod_data");
        json subs = fx.build();

        REQUIRE(subs.contains("save_variables"));
    }
}

TEST_CASE("Subscription: Qidi PLR subscribes save_variables when the recovery macro exists",
          "[moonraker][subscription]") {
    // Without this the was_interrupted flag never arrives past the initial
    // bootstrap query, so a power loss recovered on the reconnect goes
    // unnoticed. The not-subscribed-by-default half is pinned by the ZMOD
    // case above.
    DiscoveryFixture fx;
    fx.add("gcode_macro DETECT_INTERRUPTION");
    json subs = fx.build();

    REQUIRE(subs.contains("save_variables"));
}

TEST_CASE("Subscription: the U1 batch macro subscribes under its config-case key",
          "[moonraker][subscription]") {
    SECTION("uppercase config subscribes the uppercase object") {
        DiscoveryFixture fx;
        fx.add("filament_detect");
        fx.add("gcode_macro AUTO_FEEDING_BATCH");
        json subs = fx.build();

        REQUIRE(subs.contains("gcode_macro AUTO_FEEDING_BATCH"));
    }

    SECTION("lowercase config subscribes the lowercase object, not a guessed caps key") {
        // Klipper keeps the config's case in status object keys, so a
        // subscription spelled in caps never matches — and an object Moonraker
        // does not know rejects the WHOLE subscription (blank printer state).
        DiscoveryFixture fx;
        fx.add("filament_detect");
        fx.add("gcode_macro auto_feeding_batch");
        json subs = fx.build();

        REQUIRE(subs.contains("gcode_macro auto_feeding_batch"));
        REQUIRE_FALSE(subs.contains("gcode_macro AUTO_FEEDING_BATCH"));
    }

    SECTION("no batch macro -> no batch object subscribed") {
        DiscoveryFixture fx;
        fx.add("filament_detect");
        json subs = fx.build();

        REQUIRE_FALSE(subs.contains("gcode_macro AUTO_FEEDING_BATCH"));
        REQUIRE_FALSE(subs.contains("gcode_macro auto_feeding_batch"));
    }
}

TEST_CASE("Subscription: OpenAMS subscribes every oams_manager field its backend reads",
          "[moonraker][subscription][openams]") {
    // Mirrors ams_backend_openams.cpp#parse_snapshot_locked.
    DiscoveryFixture fx;
    fx.add("oams_manager");
    fx.add("extruder");

    SECTION("a settled v1 claim subscribes them") {
        PrinterDiscovery hw;
        hw.parse_objects(fx.all_objects);
        hw.settle_status_claims(
            json{{"oams_manager", {{"api_version", 1}, {"schema", "openams.manager"}}}});
        json subs = fx.build(hw);

        for (const char* field : {"api_version", "schema", "ready", "commands", "lanes", "units",
                                  "groups", "devices", "lanes_by_fps"}) {
            INFO(field);
            CHECK(has_field(subs, "oams_manager", field));
        }
    }

    SECTION("the name alone subscribes nothing") {
        json subs = fx.build();

        CHECK_FALSE(subs.contains("oams_manager"));
    }
}

TEST_CASE("Subscription: a firmware that stores pre-print settings gets its store subscribed",
          "[moonraker][subscription][firmware_seeded]") {
    SECTION("from the provider table, whatever the AMS type") {
        DiscoveryFixture fx;
        fx.add("print_task_config");
        PrinterDiscovery hw;
        hw.parse_objects(fx.all_objects);
        REQUIRE(hw.mmu_type() != helix::AmsType::SNAPMAKER);

        json subs = fx.build(hw);
        REQUIRE(subs.contains("print_task_config"));
        CHECK(subs["print_task_config"].is_null()); // every field
    }

    SECTION("not for a printer without one") {
        DiscoveryFixture fx;
        json subs = fx.build();
        CHECK_FALSE(subs.contains("print_task_config"));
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

TEST_CASE("Subscription: layer-pause state macro subscribed only with the macros",
          "[moonraker][subscription][layer_pause]") {
    SECTION("absent without the scheduling macros") {
        DiscoveryFixture fx;
        fx.add("gcode_macro SET_PRINT_STATS_INFO");
        REQUIRE_FALSE(fx.build().contains("gcode_macro SET_PRINT_STATS_INFO"));
    }

    SECTION("narrowed to the two schedule variables when offered") {
        DiscoveryFixture fx;
        fx.add("gcode_macro SET_PAUSE_NEXT_LAYER");
        fx.add("gcode_macro SET_PAUSE_AT_LAYER");
        fx.add("gcode_macro SET_PRINT_STATS_INFO");
        json subs = fx.build();
        REQUIRE(has_field(subs, "gcode_macro SET_PRINT_STATS_INFO", "pause_next_layer"));
        REQUIRE(has_field(subs, "gcode_macro SET_PRINT_STATS_INFO", "pause_at_layer"));
        REQUIRE(subs["gcode_macro SET_PRINT_STATS_INFO"].size() == 2);
    }
}

TEST_CASE("Subscription: a printer with a native standalone dryer subscribes its field list",
          "[moonraker][subscription][standalone_dryer]") {
    SECTION("absent without the object") {
        DiscoveryFixture fx;
        fx.add("extruder");
        REQUIRE_FALSE(fx.build().contains("ff_vds"));
    }

    SECTION("the status fields the registry reads, and none of the per-poll ones") {
        DiscoveryFixture fx;
        fx.add("ff_vds");
        const json subs = fx.build();
        for (const char* field : {"connected", "error", "bootloader", "comm_fault", "max_temp",
                                  "max_minutes", "config", "chamber_a", "chamber_b"}) {
            INFO(field);
            REQUIRE(has_field(subs, "ff_vds", field));
        }
        REQUIRE(subs["ff_vds"].size() == 9);
    }
}
