// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "afc_status_parse.h"

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using json = nlohmann::json;
using namespace helix;

TEST_CASE("AFC lane status parse reads the sensor and spool fields a frame carries",
          "[afc][status_parse]") {
    const auto d = afc::parse_lane_status(json{{"prep", true},
                                               {"buffer_status", "Advancing"},
                                               {"dist_hub", 200.0},
                                               {"selector", false},
                                               {"td1_td", ""},
                                               {"multi_color_hexes", {"FF0000", "", "#00FF00"}},
                                               {"bed_temp", 59.6},
                                               {"extruder_temp", nullptr},
                                               {"weight", 931.7},
                                               {"runout_lane", nullptr}});
    CHECK(d.prep == true);
    CHECK_FALSE(d.load);
    CHECK(d.buffer_status == "Advancing");
    CHECK(d.dist_hub == Catch::Approx(200.0f));
    CHECK(d.selector == false);
    CHECK(d.td1_td == -1.0f);
    CHECK(d.multi_color_hexes == "#FF0000,#00FF00");
    REQUIRE(d.bed_temp);
    CHECK(*d.bed_temp == 60);
    REQUIRE(d.extruder_temp);
    CHECK_FALSE(d.extruder_temp->has_value());
    CHECK(d.weight == Catch::Approx(931.7f));
    REQUIRE(d.runout_lane);
    CHECK_FALSE(d.runout_lane->has_value());
    CHECK_FALSE(d.map);
    CHECK(d.presence_reading);

    // A weight-only delta says nothing about presence, a prep key of any type does.
    CHECK_FALSE(afc::parse_lane_status(json{{"weight", 10}}).presence_reading);
    CHECK(afc::parse_lane_status(json{{"load", nullptr}}).presence_reading);
    CHECK(afc::parse_lane_status(json{{"status", "None"}}).presence_reading);
}

TEST_CASE("AFC lane status vocabulary maps to slot status", "[afc][status_parse]") {
    CHECK(afc::lane_slot_status(true, "", false, false) == SlotStatus::LOADED);
    CHECK(afc::lane_slot_status(false, "Tooled", false, false) == SlotStatus::LOADED);
    CHECK(afc::lane_slot_status(false, "Tool Loaded", false, false) == SlotStatus::LOADED);
    // "Loaded" is hub-loaded.
    CHECK(afc::lane_slot_status(false, "Loaded", false, false) == SlotStatus::AVAILABLE);
    CHECK(afc::lane_slot_status(false, "", true, false) == SlotStatus::AVAILABLE);
    CHECK(afc::lane_slot_status(false, "", false, true) == SlotStatus::AVAILABLE);
    CHECK(afc::lane_slot_status(false, "None", false, false) == SlotStatus::EMPTY);
    CHECK(afc::lane_slot_status(false, "Error", false, false) == SlotStatus::EMPTY);
}

TEST_CASE("AFC lane_data parse keeps object records and reads only stated presence",
          "[afc][status_parse][lane_data]") {
    const auto records = afc::parse_lane_data(json{
        // AFC's real record shape: metadata only, no presence keys.
        {"lane1", {{"color", "#000000"}, {"material", "ASA"}, {"bed_temp", nullptr}}},
        {"lane2", {{"empty", true}}},
        {"lane3", {{"available", true}}},
        {"lane4", {{"loaded", true}}},
        {"T5", {{"tool_loaded", true}}},
        {"junk", "not a record"},
    });
    REQUIRE(records.size() == 5);
    CHECK(records[0].key == "T5");
    CHECK(records[0].tool == 5);
    CHECK(records[0].status == SlotStatus::LOADED);
    CHECK(records[1].key == "lane1");
    CHECK(records[1].tool == -1);
    CHECK_FALSE(records[1].status);
    CHECK(records[1].identity.material == "ASA");
    CHECK(records[2].status == SlotStatus::EMPTY);
    CHECK(records[3].status == SlotStatus::AVAILABLE);
    CHECK(records[4].status == SlotStatus::AVAILABLE);

    CHECK(afc::lane_data_tool_key("T0") == 0);
    CHECK(afc::lane_data_tool_key("T64") == 64);
    CHECK(afc::lane_data_tool_key("T65") == -1);
    CHECK(afc::lane_data_tool_key("T1a") == -1);
    CHECK(afc::lane_data_tool_key("lane1") == -1);
    CHECK(afc::parse_lane_data(json::array()).empty());
}

TEST_CASE("AFC state parse reads units, system extruders and name lists", "[afc][status_parse]") {
    const auto d = afc::parse_state(
        json{{"units",
              {"Box_Turtle Turtle_1",
               "ViViD V1",
               "nospace",
               {{"name", "AMS_1"}, {"lanes", {"lane5"}}, {"connected", true}}}},
             {"hubs", {"Turtle_1", 3}},
             {"system",
              {{"num_extruders", 2},
               {"extruders",
                {{"extruder1", {{"lane_loaded", nullptr}, {"tool_stn", 42.0}}},
                 {"extruder", {{"lane_loaded", "lane1"}, {"lanes", {"lane1", "lane2"}}}}}}}}});
    REQUIRE(d.units);
    REQUIRE(d.units->refs.size() == 2);
    CHECK(d.units->refs[0].klipper_key == "AFC_BoxTurtle Turtle_1");
    CHECK(d.units->refs[1].klipper_key == "AFC_vivid V1");
    REQUIRE(d.units->entries.size() == 4);
    CHECK_FALSE(d.units->entries[0]);
    REQUIRE(d.units->entries[3]);
    CHECK(d.units->entries[3]->connected == true);
    CHECK(d.units->lane_map.at("AMS_1") == std::vector<std::string>{"lane5"});
    CHECK(d.hubs == std::vector<std::string>{"Turtle_1"});
    CHECK(d.num_extruders == 2);
    REQUIRE(d.system_extruders);
    REQUIRE(d.system_extruders->size() == 2);
    CHECK((*d.system_extruders)[0].name == "extruder");
    CHECK((*d.system_extruders)[0].available_lanes.size() == 2);
    CHECK((*d.system_extruders)[1].lane_loaded.empty());
    CHECK((*d.system_extruders)[1].tool_stn == Catch::Approx(42.0f));
}

TEST_CASE("AFC buffer parse reads an FPS_PSF frame into a pressure reading",
          "[afc][status_parse][buffer]") {
    // Built from AFCFPSBuffer.get_status() in AFC-Klipper-Add-On v1.2.0 (a06f14d):
    // the base AFCBuffer keys plus fps_value, smoothed_fps (both rounded to 3
    // places) and set_point. distance_to_fault is None until a fault is tracked.
    const json frame{{"state", "Neutral"},
                     {"lanes", {"lane1", "lane2"}},
                     {"enabled", true},
                     {"rotation_distance", 22.678},
                     {"active_lane", "lane1"},
                     {"multiplier_high", 1.1},
                     {"multiplier_low", 0.9},
                     {"multiplier", 1.0},
                     {"fault_detection_enabled", false},
                     {"error_sensitivity", 0.0},
                     {"fault_timer", nullptr},
                     {"distance_to_fault", nullptr},
                     {"fps_value", 0.512},
                     {"smoothed_fps", -0.004},
                     {"set_point", 0.5}};
    BufferHealth health;
    afc::apply_buffer_delta(health, afc::parse_buffer(frame));
    CHECK(health.has_fps());
    CHECK(health.fps_reported);
    // Slightly below zero is max tension, still a reading.
    CHECK(health.smoothed_fps == Catch::Approx(-0.004f));
    CHECK(health.fps_value == Catch::Approx(0.512f));
    CHECK(health.fps_set_point == Catch::Approx(0.5f));
    CHECK(health.motion == BufferMotion::Unknown);
    CHECK(health.active_lane == "lane1");
    CHECK(health.distance_to_fault == -1.0f);
}

TEST_CASE("AFC buffer delta overlays what it carries and clears what goes null",
          "[afc][status_parse][buffer][1149]") {
    BufferHealth health;
    afc::apply_buffer_delta(health, afc::parse_buffer(json{{"state", "Trailing"},
                                                           {"active_lane", "lane2"},
                                                           {"rotation_distance", 22.678},
                                                           {"multiplier", 1},
                                                           {"multiplier_low", 0.9},
                                                           {"error_sensitivity", 7},
                                                           {"fault_timer", 1.5},
                                                           {"distance_to_fault", 25.5}}));
    CHECK(health.motion == BufferMotion::Compressed);
    CHECK(health.multiplier == Catch::Approx(1.0f));
    CHECK_FALSE(health.has_fps());

    // A state-only delta leaves the rest standing.
    afc::apply_buffer_delta(health, afc::parse_buffer(json{{"state", "Advancing"}}));
    CHECK(health.motion == BufferMotion::Expanded);
    CHECK(health.active_lane == "lane2");
    CHECK(health.multiplier_low == Catch::Approx(0.9f));
    CHECK(health.error_sensitivity == Catch::Approx(7.0f));
    CHECK(health.distance_to_fault == Catch::Approx(25.5f));

    // AFC nulls these while the buffer is idle: the not-reported sentinel.
    afc::apply_buffer_delta(health, afc::parse_buffer(json{{"active_lane", nullptr},
                                                           {"rotation_distance", nullptr},
                                                           {"fault_timer", nullptr}}));
    CHECK(health.active_lane.empty());
    CHECK(health.rotation_distance == -1.0f);
    CHECK(health.fault_timer == -1.0f);
}
