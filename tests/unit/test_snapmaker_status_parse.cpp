// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ams_status_json.h"
#include "snapmaker_status_parse.h"

#include "../catch_amalgamated.hpp"

using json = nlohmann::json;
using namespace helix;

TEST_CASE("Snapmaker status parse reads only the extruder fields a frame carries",
          "[snapmaker][status_parse]") {
    const auto d = snapmaker::parse_extruder_delta(json{{"temperature", 215.5}});
    CHECK_FALSE(d.park_pin);

    const auto named = snapmaker::parse_extruder_delta(
        json{{"park_pin", false}, {"extruder_offset", json::array({1.5})}});
    REQUIRE(named.park_pin);
    CHECK(*named.park_pin == false);
    REQUIRE(named.extruder_offset[0]);
    CHECK_FALSE(named.extruder_offset[1]);
}

TEST_CASE("Snapmaker status parse refuses fields of the wrong type", "[snapmaker][status_parse]") {
    const auto d = snapmaker::parse_extruder_delta(
        json{{"state", 3}, {"park_pin", "yes"}, {"switch_count", "7"}, {"extruder_offset", "x"}});
    CHECK_FALSE(d.state);
    CHECK_FALSE(d.park_pin);
    CHECK_FALSE(d.switch_count);
    CHECK_FALSE(d.extruder_offset[0]);
}

TEST_CASE("Snapmaker status parse reads print_task_config without inventing what it omits",
          "[snapmaker][status_parse]") {
    const auto none = snapmaker::parse_status(json::object());
    CHECK_FALSE(none.print_task_config);

    const auto d = snapmaker::parse_status(
        json{{"print_task_config", json{{"extruder_map_table", json::array({2, 7, "x", -1, 3})},
                                        {"extruders_used", json::array({true, 1, false})},
                                        {"filament_exist", json::array({true, false})},
                                        {"filament_type", json::array({"PLA", 5, "PETG"})},
                                        {"filament_color_rgba", json::array({"112233FF", "FFF"})},
                                        {"auto_replenish_filament", true}}}});
    REQUIRE(d.print_task_config);
    const auto& ptc = *d.print_task_config;

    // Out-of-range and non-integer heads are -1, never clamped to head 0.
    REQUIRE(ptc.extruder_map_table);
    CHECK(*ptc.extruder_map_table == std::vector<int>{2, -1, -1, -1, 3});
    REQUIRE(ptc.extruders_used);
    CHECK(*ptc.extruders_used == std::vector<bool>{true, false, false});

    CHECK(ptc.filament_exist[0] == true);
    CHECK(ptc.filament_exist[1] == false);
    CHECK_FALSE(ptc.filament_exist[2]);
    CHECK(ptc.filament_type[0] == "PLA");
    CHECK_FALSE(ptc.filament_type[1]);
    CHECK(ptc.filament_type[2] == "PETG");
    CHECK_FALSE(ptc.filament_vendor[0]);
    CHECK(ptc.preferences.auto_replenish == true);
    CHECK_FALSE(ptc.preferences.end_led_turn_off);

    CHECK_FALSE(snapmaker::parse_status(json{{"print_task_config", json::object()}})
                    .print_task_config->extruder_map_table);
}
