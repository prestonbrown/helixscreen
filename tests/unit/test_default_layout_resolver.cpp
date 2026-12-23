// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "default_layout_resolver.h"
#include "panel_widget_registry.h"
#include "scope_exit.h"

#include <algorithm>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using helix::layout::CapabilitySnapshot;
using helix::layout::ResolvedDefault;
using helix::layout::ResolvedPlacement;
using json = nlohmann::json;

namespace {

json parse(const char* text) {
    return json::parse(text, nullptr, false);
}

ResolvedDefault resolve(const json& table, std::string_view tier, const CapabilitySnapshot& caps,
                        int cols = 12, int rows = 8, const json* overlay = nullptr,
                        const std::vector<std::string>& chain = {}, std::string_view preset = "") {
    return helix::layout::resolve_default_layout(table, overlay, tier, cols, rows, chain, preset,
                                                 caps);
}

const ResolvedPlacement* placed_entry(const ResolvedDefault& r, const std::string& id) {
    auto it = std::find_if(r.placed.begin(), r.placed.end(),
                           [&](const ResolvedPlacement& p) { return p.id == id; });
    return it == r.placed.end() ? nullptr : &*it;
}

bool is_disabled(const ResolvedDefault& r, const std::string& id) {
    return std::find(r.disabled.begin(), r.disabled.end(), id) != r.disabled.end();
}

void require_cell(const ResolvedDefault& r, const std::string& id, int col, int row, int colspan,
                  int rowspan) {
    INFO("widget " << id);
    const auto* p = placed_entry(r, id);
    REQUIRE(p != nullptr);
    CHECK(p->col == col);
    CHECK(p->row == row);
    CHECK(p->colspan == colspan);
    CHECK(p->rowspan == rowspan);
}

// SPOOL_ENV as the spec draws it: one 4x2-track region, AMS across it, else an
// ENV cell and a FIL cell side by side.
const char* kSlotTable = R"json({
  "candidate_lists": {
    "ENV": ["dryer", "chamber_temperature", "led", "clock"],
    "FIL": ["filament", "led", {"id": "active_spool", "requires": ["printer_has_spoolman"]}, "clock"]
  },
  "anchors": [
    {"slot": "spool_env",
     "placements": {"medium": {"col": 8, "row": 0, "colspan": 4, "rowspan": 2}},
     "alternatives": [
       {"cells": [{"candidates": ["ams"], "at": [0, 0, 4, 2]}]},
       {"cells": [{"candidates": "ENV", "at": [0, 0, 2, 2]},
                  {"candidates": "FIL", "at": [2, 0, 2, 2]}]}
     ]},
    {"id": "printer_image",
     "placements": {"medium": {"col": 0, "row": 0, "colspan": 4, "rowspan": 4}}},
    {"id": "temperature",
     "config": {"style": "big"},
     "placements": {"medium": {"col": 4, "row": 0, "colspan": 2, "rowspan": 2,
                               "config": {"extra": 1}}}}
  ],
  "disabled": {"medium": ["tips"]}
})json";

} // namespace

TEST_CASE("resolver: fixed anchors land at their grid's key, else the tier's, with merged config",
          "[default_layout_resolver]") {
    const auto r = resolve(parse(kSlotTable), "medium", {});
    REQUIRE(r.ok);
    require_cell(r, "printer_image", 0, 0, 4, 4);
    require_cell(r, "temperature", 4, 0, 2, 2);
    CHECK(placed_entry(r, "temperature")->config == json{{"style", "big"}, {"extra", 1}});
    CHECK(placed_entry(r, "printer_image")->config == json::object());

    const json table = parse(R"json({"anchors": [
      {"id": "printer_image", "placements": {
         "medium": {"col": 0, "row": 0, "colspan": 4, "rowspan": 4},
         "medium@14x8": {"col": 2, "row": 0, "colspan": 4, "rowspan": 4}}}]})json");
    require_cell(resolve(table, "medium", {}, 14, 8), "printer_image", 2, 0, 4, 4);
    require_cell(resolve(table, "medium", {}, 12, 8), "printer_image", 0, 0, 4, 4);
}

TEST_CASE("resolver: a tier without placements that fit takes the nearest tier's",
          "[default_layout_resolver]") {
    // One "clock" per table; small and large are both one step from medium, and
    // xlarge is written for 16 columns, which a 14x12 grid cannot hold.
    const char* kNear = R"json({"anchors": [
      {"id": "clock", "placements": {
        "small": {"col": 0, "row": 0, "colspan": 2, "rowspan": 2},
        "large": {"col": 10, "row": 0, "colspan": 4, "rowspan": 2}}},
      {"id": "printer_image", "placements": {
        "large": {"col": 0, "row": 0, "colspan": 4, "rowspan": 4}}}],
      "disabled": {"small": ["tips"]}})json";
    const char* kWide = R"json({"anchors": [
      {"id": "clock", "placements": {
        "xlarge": {"col": 12, "row": 0, "colspan": 4, "rowspan": 2},
        "medium": {"col": 8, "row": 0, "colspan": 4, "rowspan": 2}}},
      {"id": "printer_image", "placements": {
        "xlarge": {"col": 0, "row": 0, "colspan": 4, "rowspan": 4}}}]})json";
    struct Row {
        const char* name;
        const char* table;
        const char* tier;
        int cols, rows;
        int col;        // where clock lands
        bool has_image; // printer_image comes from the same tier, or not at all
        bool tips_off;
    };
    const Row rows[] = {
        {"micro falls to tiny first",
         R"json({"anchors": [{"id": "clock", "placements": {
            "tiny": {"col": 1, "row": 0, "colspan": 4, "rowspan": 2},
            "small": {"col": 2, "row": 0, "colspan": 4, "rowspan": 2}}}]})json",
         "micro", 12, 8, 1, false, false},
        {"micro then small",
         R"json({"anchors": [{"id": "clock", "placements": {
            "small": {"col": 2, "row": 0, "colspan": 4, "rowspan": 2}}}]})json",
         "micro", 12, 8, 2, false, false},
        {"xxlarge falls to xlarge first",
         R"json({"anchors": [{"id": "clock", "placements": {
            "xlarge": {"col": 3, "row": 0, "colspan": 4, "rowspan": 2},
            "large": {"col": 4, "row": 0, "colspan": 4, "rowspan": 2}}}]})json",
         "xxlarge", 12, 8, 3, false, false},
        {"xxlarge then large",
         R"json({"anchors": [{"id": "clock", "placements": {
            "large": {"col": 4, "row": 0, "colspan": 4, "rowspan": 2}}}]})json",
         "xxlarge", 12, 8, 4, false, false},
        {"a tie goes to the smaller tier, whole", kNear, "medium", 16, 8, 0, false, true},
        {"a tier off the grid gives way to a farther one",
         R"json({"anchors": [{"id": "clock", "placements": {
            "large": {"col": 20, "row": 0, "colspan": 4, "rowspan": 2},
            "micro": {"col": 1, "row": 0, "colspan": 2, "rowspan": 2}}}]})json",
         "medium", 16, 8, 1, false, false},
        {"an authored tier off the grid", kWide, "xlarge", 14, 12, 8, false, false},
        {"an authored tier on the grid", kWide, "xlarge", 16, 10, 12, true, false},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        const auto r = resolve(parse(row.table), row.tier, {}, row.cols, row.rows);
        REQUIRE(r.ok);
        const auto* clock = placed_entry(r, "clock");
        REQUIRE(clock);
        CHECK(clock->col == row.col);
        CHECK((placed_entry(r, "printer_image") != nullptr) == row.has_image);
        CHECK(is_disabled(r, "tips") == row.tips_off);
    }
    CHECK_FALSE(resolve(parse(kNear), "medium", {}, 1, 1).ok);

    // A capability key is judged as the resolver will read it.
    const json c = parse(R"json({"anchors": [
      {"id": "clock", "placements": {
        "xlarge": {"col": 8, "row": 0, "colspan": 4, "rowspan": 2},
        "xlarge+ams_is_tool_changer": {"col": 12, "row": 0, "colspan": 4, "rowspan": 2},
        "medium": {"col": 6, "row": 0, "colspan": 4, "rowspan": 2}}}]})json");
    const auto changer = resolve(c, "xlarge", {{{"ams_is_tool_changer", 1}}}, 14, 12);
    require_cell(changer, "clock", 6, 0, 4, 2);
    CHECK(changer.signature.find("ams_is_tool_changer=1") != std::string::npos);
    require_cell(resolve(c, "xlarge", {{{"ams_is_tool_changer", 0}}}, 14, 12), "clock", 8, 0, 4, 2);
}

TEST_CASE("resolver: a null grid placement leaves a slot off that grid",
          "[default_layout_resolver]") {
    const json t = parse(R"json({"anchors": [
      {"id": "printer_image", "placements": {
        "xlarge": {"col": 0, "row": 0, "colspan": 4, "rowspan": 4}}},
      {"slot": "s", "placements": {
        "xlarge": {"col": 8, "row": 0, "colspan": 4, "rowspan": 2},
        "xlarge@14x10": null},
       "alternatives": [{"cells": [{"candidates": ["clock"], "at": [0, 0, 4, 2]}]}]}]})json");

    const auto off = resolve(t, "xlarge", {}, 14, 10);
    REQUIRE(off.ok);
    require_cell(off, "printer_image", 0, 0, 4, 4);
    CHECK(placed_entry(off, "clock") == nullptr);
    require_cell(resolve(t, "xlarge", {}, 16, 10), "clock", 8, 0, 4, 2);
}

TEST_CASE("resolver: SPOOL_ENV slot picks by capability", "[default_layout_resolver]") {
    const json table = parse(kSlotTable);

    SECTION("an AMS takes the whole region") {
        const auto r = resolve(table, "medium", {{{"ams_slot_count", 4}}});
        REQUIRE(r.ok);
        require_cell(r, "ams", 8, 0, 4, 2);
        CHECK(placed_entry(r, "filament") == nullptr);
        CHECK(placed_entry(r, "dryer") == nullptr);
    }
    SECTION("no AMS: ENV then FIL, each on its own cell") {
        const auto r = resolve(
            table, "medium",
            {{{"ams_slot_count", 0}, {"home_dryer_available", 1}, {"filament_sensor_count", 1}}});
        require_cell(r, "dryer", 8, 0, 2, 2);
        require_cell(r, "filament", 10, 0, 2, 2);
        CHECK(placed_entry(r, "ams") == nullptr);
    }
    SECTION("a closed gate skips to the next candidate") {
        const auto r =
            resolve(table, "medium", {{{"printer_has_chamber", 1}, {"led_controllable", 1}}});
        require_cell(r, "chamber_temperature", 8, 0, 2, 2);
        // filament's gate is closed and LED is free, so FIL takes it.
        require_cell(r, "led", 10, 0, 2, 2);
    }
    SECTION("requires printer_has_spoolman=0 skips active_spool") {
        // ENV takes led, FIL has no filament sensor and no LED left.
        const auto r =
            resolve(table, "medium", {{{"led_controllable", 1}, {"printer_has_spoolman", 0}}});
        require_cell(r, "led", 8, 0, 2, 2);
        CHECK(placed_entry(r, "active_spool") == nullptr);
        require_cell(r, "clock", 10, 0, 2, 2);
    }
    SECTION("requires printer_has_spoolman=1 admits active_spool") {
        const auto r =
            resolve(table, "medium", {{{"led_controllable", 1}, {"printer_has_spoolman", 1}}});
        require_cell(r, "active_spool", 10, 0, 2, 2);
    }
}

TEST_CASE("resolver: a widget already placed is skipped by a later cell",
          "[default_layout_resolver]") {
    SECTION("placed by a fixed anchor") {
        const json table = parse(R"json({"anchors": [
          {"slot": "s", "placements": {"medium": {"col": 0, "row": 0, "colspan": 2, "rowspan": 2}},
           "alternatives": [{"cells": [{"candidates": ["led", "clock"], "at": [0, 0, 2, 2]}]}]},
          {"id": "led", "placements": {"medium": {"col": 4, "row": 0, "colspan": 2, "rowspan": 2}}}
        ]})json");
        const auto r = resolve(table, "medium", {{{"led_controllable", 1}}});
        require_cell(r, "led", 4, 0, 2, 2);
        require_cell(r, "clock", 0, 0, 2, 2);
        CHECK(std::count_if(r.placed.begin(), r.placed.end(),
                            [](const ResolvedPlacement& p) { return p.id == "led"; }) == 1);
    }
    SECTION("placed by an earlier slot") {
        const json table = parse(R"json({"anchors": [
          {"slot": "a", "placements": {"medium": {"col": 0, "row": 0, "colspan": 2, "rowspan": 2}},
           "alternatives": [{"cells": [{"candidates": ["led", "clock"], "at": [0, 0, 2, 2]}]}]},
          {"slot": "b", "placements": {"medium": {"col": 2, "row": 0, "colspan": 2, "rowspan": 2}},
           "alternatives": [{"cells": [{"candidates": ["led", "notifications"], "at": [0, 0, 2, 2]}]}]}
        ]})json");
        const auto r = resolve(table, "medium", {{{"led_controllable", 1}}});
        require_cell(r, "led", 0, 0, 2, 2);
        require_cell(r, "notifications", 2, 0, 2, 2);
    }
    SECTION("a lead already placed does not win its alternative") {
        const json table = parse(R"json({"anchors": [
          {"id": "clock", "placements": {"medium": {"col": 4, "row": 0, "colspan": 2, "rowspan": 2}}},
          {"slot": "s", "placements": {"medium": {"col": 0, "row": 0, "colspan": 2, "rowspan": 2}},
           "alternatives": [
             {"cells": [{"candidates": ["clock"], "at": [0, 0, 2, 2]}]},
             {"cells": [{"candidates": ["notifications"], "at": [0, 0, 2, 2]}]}]}
        ]})json");
        const auto r = resolve(table, "medium", {});
        require_cell(r, "notifications", 0, 0, 2, 2);
        require_cell(r, "clock", 4, 0, 2, 2);
    }
}

TEST_CASE("resolver: losers and tier disabled ids are disabled", "[default_layout_resolver]") {
    const json table = parse(kSlotTable);
    const auto r = resolve(table, "medium", {{{"ams_slot_count", 4}}});
    for (const char* loser :
         {"dryer", "chamber_temperature", "led", "clock", "filament", "active_spool"}) {
        INFO(loser);
        CHECK(is_disabled(r, loser));
    }
    CHECK(is_disabled(r, "tips"));
    CHECK_FALSE(is_disabled(r, "ams"));
    CHECK_FALSE(is_disabled(r, "printer_image"));
    CHECK(std::is_sorted(r.disabled.begin(), r.disabled.end()));

    SECTION("a tier-disabled widget is neither anchored nor a candidate") {
        const json t = parse(R"json({"anchors": [
          {"id": "tips", "placements": {"medium": {"col": 0, "row": 0, "colspan": 8, "rowspan": 2}}},
          {"slot": "s", "placements": {"medium": {"col": 0, "row": 2, "colspan": 2, "rowspan": 2}},
           "alternatives": [{"cells": [{"candidates": ["led", "clock"], "at": [0, 0, 2, 2]}]}]}],
          "disabled": {"medium": ["tips", "led"]}})json");
        const auto r2 = resolve(t, "medium", {{{"led_controllable", 1}}});
        CHECK(placed_entry(r2, "tips") == nullptr);
        require_cell(r2, "clock", 0, 2, 2, 2);
        CHECK(is_disabled(r2, "tips"));
        CHECK(is_disabled(r2, "led"));
    }
}

TEST_CASE("resolver: a grid-qualified disabled list beats the bare tier list",
          "[default_layout_resolver]") {
    // A grid too small for a tier's anchors switches some of them off without
    // touching the tier's other grids, the same way a grid-qualified placement
    // moves them.
    const json table = parse(R"json({"anchors": [
      {"id": "fan_stack", "placements": {"micro": {"col": 6, "row": 2, "colspan": 2, "rowspan": 2}}},
      {"id": "tips", "placements": {"micro": {"col": 0, "row": 0, "colspan": 6, "rowspan": 2}}}],
      "disabled": {"micro": ["tips"], "micro@8x6": ["tips", "fan_stack"]}})json");

    const auto small_grid = resolve(table, "micro", {}, 8, 6);
    CHECK(placed_entry(small_grid, "fan_stack") == nullptr);
    CHECK(is_disabled(small_grid, "fan_stack"));
    CHECK(is_disabled(small_grid, "tips"));

    const auto tier_grid = resolve(table, "micro", {}, 12, 8);
    require_cell(tier_grid, "fan_stack", 6, 2, 2, 2);
    CHECK_FALSE(is_disabled(tier_grid, "fan_stack"));
    CHECK(is_disabled(tier_grid, "tips"));
}

TEST_CASE("resolver: a capability-qualified key replaces its key while the subject is on",
          "[default_layout_resolver]") {
    // One tier, two arrangements: the qualified placements, slot region and
    // disabled list all switch together on the one subject.
    const json table = parse(R"json({"anchors": [
      {"id": "printer_image", "placements": {
         "medium": {"col": 0, "row": 0, "colspan": 4, "rowspan": 4},
         "medium+ams_is_tool_changer": {"col": 0, "row": 0, "colspan": 6, "rowspan": 4}}},
      {"id": "temperature", "placements": {"medium": {"col": 4, "row": 0, "colspan": 2, "rowspan": 2}}},
      {"slot": "s", "placements": {
         "medium": {"col": 4, "row": 2, "colspan": 4, "rowspan": 2},
         "medium+ams_is_tool_changer": {"col": 8, "row": 2, "colspan": 4, "rowspan": 2}},
       "alternatives": [{"cells": [{"candidates": [{"id": "tool_switcher", "requires": ["ams_is_tool_changer"]}],
                                    "at": [0, 0, 4, 2]}]}]}],
      "disabled": {"medium": ["tips"], "medium+ams_is_tool_changer": ["tips", "temperature"]}})json");

    const auto tc = resolve(table, "medium", {{{"ams_is_tool_changer", 1}}});
    require_cell(tc, "printer_image", 0, 0, 6, 4);
    require_cell(tc, "tool_switcher", 8, 2, 4, 2);
    CHECK(placed_entry(tc, "temperature") == nullptr);
    CHECK(is_disabled(tc, "temperature"));
    CHECK(tc.signature.find("ams_is_tool_changer=1") != std::string::npos);

    const auto plain = resolve(table, "medium", {{{"ams_is_tool_changer", 0}}});
    require_cell(plain, "printer_image", 0, 0, 4, 4);
    require_cell(plain, "temperature", 4, 0, 2, 2);
    CHECK(placed_entry(plain, "tool_switcher") == nullptr);
    CHECK(tc.signature != plain.signature);
}

TEST_CASE("choose_placement_key takes the first capability key whose subject is on",
          "[default_layout_resolver]") {
    const json by_bp = parse(R"json({"medium": {}, "medium+a_on": {}, "medium+b_on": {}})json");
    std::vector<std::string> read;
    const auto key = helix::layout::choose_placement_key(by_bp, helix::UiBreakpoint::Medium, 0, 0,
                                                         [&read](const std::string& name) {
                                                             read.push_back(name);
                                                             return 1;
                                                         });
    CHECK(key == "medium+a_on");
    // A subject past the match is never read, so it never enters the signature.
    CHECK(read == std::vector<std::string>{"a_on"});
}

TEST_CASE("resolver: the slot takes the first alternative that fits its region and the grid",
          "[default_layout_resolver]") {
    const char* kByRegion = R"json({"anchors": [
      {"slot": "s", "placements": {
         "medium": {"col": 0, "row": 0, "colspan": 4, "rowspan": 2},
         "tiny": {"col": 0, "row": 0, "colspan": 2, "rowspan": 2}},
       "alternatives": [
         {"cells": [{"candidates": ["clock"], "at": [0, 0, 4, 2]}]},
         {"cells": [{"candidates": ["notifications"], "at": [0, 0, 2, 2]}]}]}]})json";
    const char* kByGrid = R"json({"anchors": [
      {"slot": "s", "placements": {"medium": {"col": 8, "row": 0, "colspan": 4, "rowspan": 2}},
       "alternatives": [
         {"cells": [{"candidates": ["ams"], "at": [0, 0, 4, 2]}]},
         {"cells": [{"candidates": ["notifications"], "at": [0, 0, 2, 2]}]}]}]})json";
    struct Row {
        const char* name;
        const char* table;
        const char* tier;
        int cols, rows;
        const char* winner;
        int col, colspan;
        const char* disabled; // the loser, or nullptr
    };
    const Row rows[] = {
        {"a wide region", kByRegion, "medium", 12, 8, "clock", 0, 4, "notifications"},
        {"a narrow region", kByRegion, "tiny", 12, 8, "notifications", 0, 2, "clock"},
        {"a grid that holds it", kByGrid, "medium", 12, 8, "ams", 8, 4, "notifications"},
        {"a grid that cuts it", kByGrid, "medium", 10, 8, "notifications", 8, 2, "ams"},
        {"an unknown grid", kByGrid, "medium", 0, 0, "ams", 8, 4, "notifications"},
        // The caller auto-places a winner it cannot seat; resolving nothing
        // would disable every candidate instead.
        {"nothing fits", kSlotTable, "medium", 10, 8, "ams", 8, 4, nullptr},
    };
    CapabilitySnapshot caps;
    caps.subjects["ams_slot_count"] = 4;
    for (const Row& row : rows) {
        INFO(row.name);
        const auto r = resolve(parse(row.table), row.tier, caps, row.cols, row.rows);
        require_cell(r, row.winner, row.col, 0, row.colspan, 2);
        CHECK_FALSE(is_disabled(r, row.winner));
        if (row.disabled) {
            CHECK(placed_entry(r, row.disabled) == nullptr);
            CHECK(is_disabled(r, row.disabled));
        }
    }
}

TEST_CASE("resolver: a slot's cells fill in order, led by any qualifying candidate",
          "[default_layout_resolver]") {
    const char* kLastAlternative = R"json({"anchors": [
      {"slot": "s", "placements": {"medium": {"col": 2, "row": 2, "colspan": 4, "rowspan": 2}},
       "alternatives": [
         {"cells": [{"candidates": ["ams"], "at": [0, 0, 4, 2]}]},
         {"cells": [{"candidates": ["dryer", "notifications"], "at": [0, 0, 2, 2]},
                    {"candidates": ["dryer", "clock"], "at": [2, 0, 2, 2]}]}]}]})json";
    // The pair is not last, and its lead list opens with a closed gate.
    const char* kPair = R"json({"anchors": [
      {"slot": "s", "placements": {"medium": {"col": 2, "row": 2, "colspan": 4, "rowspan": 2}},
       "alternatives": [
         {"cells": [{"candidates": ["dryer", "led", "filament"], "at": [0, 0, 2, 2]},
                    {"candidates": ["dryer", "led", "filament"], "at": [2, 0, 2, 2]}]},
         {"cells": [{"candidates": ["notifications"], "at": [0, 0, 2, 2]}]}]}]})json";
    const char* kSharedList = R"json({
      "candidate_lists": {"R": ["filament", "dryer", "led"]},
      "anchors": [
      {"slot": "s", "placements": {"medium": {"col": 0, "row": 0, "colspan": 4, "rowspan": 2}},
       "alternatives": [
         {"cells": [{"candidates": "R", "at": [2, 0, 2, 2]},
                    {"candidates": "R", "at": [0, 0, 2, 2]}]}]}]})json";
    struct At {
        const char* id;
        int col, row;
    };
    struct Row {
        const char* name;
        const char* table;
        int readouts; // LED and filament sensor
        std::vector<At> placed;
    };
    const Row rows[] = {
        {"the last alternative needs no lead",
         kLastAlternative,
         0,
         {{"notifications", 2, 2}, {"clock", 4, 2}}},
        {"a later lead candidate qualifies", kPair, 1, {{"led", 2, 2}, {"filament", 4, 2}}},
        {"no lead candidate qualifies", kPair, 0, {{"notifications", 2, 2}}},
        {"one candidate for two cells", kSharedList, 0, {{"filament", 2, 0}}},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        CapabilitySnapshot caps;
        caps.subjects["home_dryer_available"] = 0;
        caps.subjects["led_controllable"] = row.readouts;
        caps.subjects["filament_sensor_count"] = row.table == kSharedList ? 1 : row.readouts;
        const auto r = resolve(parse(row.table), "medium", caps);
        REQUIRE(r.placed.size() == row.placed.size());
        for (const At& at : row.placed) {
            require_cell(r, at.id, at.col, at.row, 2, 2);
        }
    }
}

TEST_CASE("resolver: overlay replaces and removes anchors, slots and candidate lists",
          "[default_layout_resolver]") {
    const json table = parse(kSlotTable);
    const json overlay = parse(R"json({"anchors": [
      {"id": "printer_image", "remove": true},
      {"id": "temperature", "placements": {"medium": {"col": 6, "row": 2, "colspan": 2, "rowspan": 2}}},
      {"slot": "spool_env", "placements": {"medium": {"col": 0, "row": 4, "colspan": 2, "rowspan": 2}},
       "alternatives": [{"cells": [{"candidates": ["notifications"], "at": [0, 0, 2, 2]}]}]},
      {"id": "clock", "placements": {"medium": {"col": 8, "row": 4, "colspan": 4, "rowspan": 2}}}
    ]})json");
    const auto r = resolve(table, "medium", {{{"ams_slot_count", 4}}}, 12, 8, &overlay);
    REQUIRE(r.ok);
    CHECK(placed_entry(r, "printer_image") == nullptr);
    require_cell(r, "temperature", 6, 2, 2, 2);
    // The replaced anchor's config goes with it.
    CHECK(placed_entry(r, "temperature")->config == json::object());
    require_cell(r, "notifications", 0, 4, 2, 2);
    CHECK(placed_entry(r, "ams") == nullptr);
    require_cell(r, "clock", 8, 4, 4, 2);

    const json lists = parse(R"json({"candidate_lists": {"FIL": ["notifications", "clock"]}})json");
    const auto l = resolve(table, "medium", {{{"filament_sensor_count", 1}}}, 12, 8, &lists);
    // ENV ends in clock and FIL now leads with notifications, not filament.
    require_cell(l, "clock", 8, 0, 2, 2);
    require_cell(l, "notifications", 10, 0, 2, 2);
    CHECK(placed_entry(l, "filament") == nullptr);
    CHECK(is_disabled(l, "dryer"));
}

TEST_CASE("resolver: the variant chain picks the table, and an overlay merges into it",
          "[default_layout_resolver]") {
    const json table = parse(R"json({
      "anchors": [{"id": "clock", "placements": {"medium": {"col": 0, "row": 0, "colspan": 4, "rowspan": 2}}}],
      "disabled": {"medium": ["tips"]},
      "variants": {
        "portrait": {"anchors": [
            {"id": "clock", "placements": {"medium": {"col": 0, "row": 6, "colspan": 4, "rowspan": 2}}},
            {"id": "notifications", "placements": {"medium": {"col": 4, "row": 6, "colspan": 2, "rowspan": 2}}}],
          "disabled": {"medium": ["led"]}},
        "ultrawide": [
            {"id": "clock", "placements": {"medium": {"col": 9, "row": 0, "colspan": 4, "rowspan": 2}}},
            {"id": "notifications", "placements": {"medium": {"col": 13, "row": 0, "colspan": 2, "rowspan": 2}}}]
      }})json");
    struct At {
        const char* id;
        int col, row;
    };
    struct Row {
        const char* name;
        const char* overlay; // nullptr: none
        std::vector<std::string> chain;
        std::vector<At> placed; // the whole result
        std::vector<const char*> off;
        std::vector<const char*> on;
    };
    const Row rows[] = {
        {"the most specific variant present",
         nullptr,
         {"tiny_portrait", "portrait"},
         {{"clock", 0, 6}, {"notifications", 4, 6}},
         {"led"},
         {"tips"}},
        {"a bare-array variant",
         nullptr,
         {"ultrawide"},
         {{"clock", 9, 0}, {"notifications", 13, 0}},
         {},
         {}},
        {"no variant matches: the base",
         nullptr,
         {"tiny_portrait"},
         {{"clock", 0, 0}},
         {"tips"},
         {}},
        {"object overlay on an object variant",
         R"json({"variants": {"portrait": {
            "anchors": [
              {"id": "clock", "placements": {"medium": {"col": 2, "row": 8, "colspan": 4, "rowspan": 2}}},
              {"id": "notifications", "remove": true}],
            "disabled": {"medium": ["tips"]}}}})json",
         {"portrait"},
         {{"clock", 2, 8}},
         {"tips"},
         {"led"}},
        {"array overlay on an object variant",
         R"json({"variants": {"portrait": [
            {"id": "temperature", "placements": {"medium": {"col": 6, "row": 6, "colspan": 2, "rowspan": 2}}}]}})json",
         {"portrait"},
         {{"clock", 0, 6}, {"notifications", 4, 6}, {"temperature", 6, 6}},
         {"led"},
         {}},
        {"object overlay on an array variant",
         R"json({"variants": {"ultrawide": {
            "anchors": [{"id": "clock", "placements": {"medium": {"col": 20, "row": 0, "colspan": 4, "rowspan": 2}}}],
            "disabled": {"medium": ["tips"]}}}})json",
         {"ultrawide"},
         {{"clock", 20, 0}, {"notifications", 13, 0}},
         {"tips"},
         {}},
        {"an overlay adds a variant",
         R"json({"variants": {"tiny_portrait": [
            {"id": "notifications", "placements": {"medium": {"col": 0, "row": 0, "colspan": 2, "rowspan": 2}}}]}})json",
         {"tiny_portrait", "portrait"},
         {{"notifications", 0, 0}},
         {},
         {}},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        const json overlay = row.overlay ? parse(row.overlay) : json();
        const auto r =
            resolve(table, "medium", {}, 36, 16, row.overlay ? &overlay : nullptr, row.chain);
        CHECK(r.placed.size() == row.placed.size());
        for (const At& at : row.placed) {
            INFO(at.id);
            const auto* p = placed_entry(r, at.id);
            REQUIRE(p);
            CHECK(p->col == at.col);
            CHECK(p->row == at.row);
        }
        for (const char* id : row.off) {
            CHECK(is_disabled(r, id));
        }
        for (const char* id : row.on) {
            CHECK_FALSE(is_disabled(r, id));
        }
    }
}

TEST_CASE("resolver: signature tracks exactly the consulted subjects",
          "[default_layout_resolver]") {
    const json table = parse(kSlotTable);
    const CapabilitySnapshot base{{{"ams_slot_count", 4}}};
    const auto a = resolve(table, "medium", base);

    CHECK(a.signature.rfind("medium|12|8||", 0) == 0);
    CHECK(a.signature.find("ams_slot_count=4") != std::string::npos);

    SECTION("a consulted subject changing changes it") {
        const auto b = resolve(table, "medium", {{{"ams_slot_count", 0}}});
        CHECK(a.signature != b.signature);
    }
    SECTION("an unconsulted subject changing does not") {
        // With an AMS the ENV/FIL alternative is never read.
        const auto b =
            resolve(table, "medium", {{{"ams_slot_count", 4}, {"home_dryer_available", 1}}});
        CHECK(a.signature == b.signature);
        const auto c = resolve(table, "medium", {{{"ams_slot_count", 4}, {"unrelated", 7}}});
        CHECK(a.signature == c.signature);
    }
    SECTION("tier, grid, variant chain and preset are part of it") {
        CHECK(resolve(table, "medium", base, 14, 8).signature != a.signature);
        CHECK(resolve(table, "medium", base, 12, 8, nullptr, {"portrait"}).signature !=
              a.signature);
        CHECK(resolve(table, "medium", base, 12, 8, nullptr, {}, "ad5x").signature != a.signature);
    }
    SECTION("a requires subject is consulted") {
        const CapabilitySnapshot s0{{{"led_controllable", 1}, {"printer_has_spoolman", 0}}};
        const CapabilitySnapshot s1{{{"led_controllable", 1}, {"printer_has_spoolman", 1}}};
        CHECK(resolve(table, "medium", s0).signature != resolve(table, "medium", s1).signature);
    }
}

TEST_CASE("resolver: unknown ids are ignored and malformed tables are not ok",
          "[default_layout_resolver]") {
    const json table = parse(R"json({"anchors": [
      {"id": "no_such_widget", "placements": {"medium": {"col": 0, "row": 0, "colspan": 2, "rowspan": 2}}},
      {"slot": "s", "placements": {"medium": {"col": 2, "row": 0, "colspan": 2, "rowspan": 2}},
       "alternatives": [{"cells": [{"candidates": ["bogus", "clock"], "at": [0, 0, 2, 2]}]}]}]})json");
    const auto r = resolve(table, "medium", {});
    REQUIRE(r.ok);
    CHECK(placed_entry(r, "no_such_widget") == nullptr);
    CHECK(placed_entry(r, "bogus") == nullptr);
    CHECK_FALSE(is_disabled(r, "bogus"));
    require_cell(r, "clock", 2, 0, 2, 2);

    struct Row {
        const char* table;
        const char* tier;
        int cols, rows;
    };
    const Row rows[] = {
        {"{\"anchors\": [ oops", "medium", 12, 8},
        {"[1, 2]", "medium", 12, 8},
        {R"({"anchors": {"id": "clock"}})", "medium", 12, 8},
        {kSlotTable, "gigantic", 12, 8},
        {kSlotTable, "large", 6, 4}, // no authored tier fits the grid
    };
    for (const Row& row : rows) {
        CAPTURE(row.table, row.tier);
        CHECK_FALSE(resolve(parse(row.table), row.tier, {}, row.cols, row.rows).ok);
    }
}

TEST_CASE("resolver: subjects_named_by lists gates, requires and capability-key subjects",
          "[default_layout_resolver]") {
    const json table = parse(R"json({
      "candidate_lists": {"FIL": ["filament", {"id": "active_spool", "requires": ["printer_has_spoolman"]}, "clock"]},
      "anchors": [
        {"id": "printer_image", "placements": {}},
        {"slot": "s", "placements": {}, "alternatives": [
          {"cells": [{"candidates": ["ams"], "at": [0, 0, 4, 2]}]},
          {"cells": [{"candidates": "FIL", "at": [0, 0, 2, 2]}]}]}],
      "disabled": {"medium+printer_is_enclosed": []},
      "variants": {"portrait": {"anchors": [{"id": "led", "placements": {
                                   "small+printer_has_bed_mesh": {}}}]},
                   "ultrawide": [{"id": "dryer", "placements": {}}]}})json");
    const std::vector<std::string> expected = {
        "ams_slot_count",       "filament_sensor_count", "home_dryer_available", "led_controllable",
        "printer_has_bed_mesh", "printer_has_spoolman",  "printer_is_enclosed"};
    CHECK(helix::layout::subjects_named_by(table) == expected);
    CHECK(helix::layout::subjects_named_by(parse("not json")).empty());
}

TEST_CASE("resolver: arrangement_hash covers the arrangement only", "[default_layout_resolver]") {
    const json pages = parse(R"json({"pages": [{"id": "main", "widgets": [
        {"id": "clock", "enabled": true, "col": 0, "row": 0, "colspan": 4, "rowspan": 2},
        {"id": "led", "enabled": true, "col": 4, "row": 0, "colspan": 2, "rowspan": 2,
         "config": {"strip": "a"}},
        {"id": "plugin_thing", "enabled": true, "col": 6, "row": 0, "colspan": 2, "rowspan": 2}
      ]}], "main_page_index": 0, "next_page_id": 1})json");
    const std::string h = helix::layout::arrangement_hash(pages);
    CHECK_FALSE(h.empty());

    struct Row {
        const char* name;
        void (*edit)(json&);
        bool changes;
    };
    const Row rows[] = {
        {"config edits",
         [](json& p) {
             p["pages"][0]["widgets"][1]["config"]["strip"] = "b";
             p["pages"][0]["widgets"][0]["config"] = {{"x", 1}};
         },
         false},
        {"enabled but unplaced entries appended",
         [](json& p) {
             p["pages"][0]["widgets"].push_back({{"id", "fan_stack"},
                                                 {"enabled", true},
                                                 {"col", -1},
                                                 {"row", -1},
                                                 {"colspan", 2},
                                                 {"rowspan", 2}});
             p["pages"][0]["widgets"].push_back({{"id", "macros"}, {"enabled", true}});
         },
         false},
        {"a disabled entry with a stale position",
         [](json& p) {
             p["pages"][0]["widgets"].push_back({{"id", "motion"},
                                                 {"enabled", false},
                                                 {"col", 8},
                                                 {"row", 0},
                                                 {"colspan", 2},
                                                 {"rowspan", 2}});
         },
         false},
        {"a placed plugin entry moved", [](json& p) { p["pages"][0]["widgets"][2]["col"] = 9; },
         true},
        {"a move", [](json& p) { p["pages"][0]["widgets"][0]["row"] = 2; }, true},
        {"a resize", [](json& p) { p["pages"][0]["widgets"][1]["colspan"] = 4; }, true},
        {"an enable flip", [](json& p) { p["pages"][0]["widgets"][1]["enabled"] = false; }, true},
        {"a page added",
         [](json& p) { p["pages"].push_back({{"id", "page_1"}, {"widgets", json::array()}}); },
         true},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        json p = pages;
        row.edit(p);
        CHECK((helix::layout::arrangement_hash(p) != h) == row.changes);
    }

    // A widget moved to another page changes it.
    json two = pages;
    two["pages"].push_back({{"id", "page_1"}, {"widgets", json::array()}});
    json moved = two;
    moved["pages"][1]["widgets"].push_back(moved["pages"][0]["widgets"][1]);
    moved["pages"][0]["widgets"].erase(1);
    CHECK(helix::layout::arrangement_hash(moved) != helix::layout::arrangement_hash(two));

    // An unplaced plugin id whose definition registers later does not change it.
    json p = pages;
    p["pages"][0]["widgets"].push_back({{"id", "resolver_test_plugin"}, {"enabled", true}});
    REQUIRE(helix::find_widget_def("resolver_test_plugin") == nullptr);
    CHECK(helix::layout::arrangement_hash(p) == h);
    helix::RuntimeWidgetDef def;
    def.id = "resolver_test_plugin";
    def.display_name = "Resolver Test";
    helix::ScopeExit cleanup([] { helix::unregister_runtime_widget_def("resolver_test_plugin"); });
    REQUIRE(helix::register_runtime_widget_def(def));
    REQUIRE(helix::find_widget_def("resolver_test_plugin") != nullptr);
    CHECK(helix::layout::arrangement_hash(p) == h);
}
