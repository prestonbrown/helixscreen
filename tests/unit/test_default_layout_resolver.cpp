// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "default_layout_resolver.h"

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
        "xlarge+ams_is_tool_changer+tool_heads_many": {"col": 1, "row": 0, "colspan": 4, "rowspan": 2},
        "medium": {"col": 6, "row": 0, "colspan": 4, "rowspan": 2}}}]})json");
    const auto changer = resolve(c, "xlarge", {{{"ams_is_tool_changer", 1}}}, 14, 12);
    require_cell(changer, "clock", 6, 0, 4, 2);
    CHECK(changer.signature.find("ams_is_tool_changer=1") != std::string::npos);
    require_cell(resolve(c, "xlarge", {{{"ams_is_tool_changer", 0}}}, 14, 12), "clock", 8, 0, 4, 2);
    // A key joining subjects needs all of them, and beats the key naming fewer.
    const auto joined = [&c](int changer_on) {
        return resolve(c, "xlarge", {{{"ams_is_tool_changer", changer_on}, {"tool_heads_many", 1}}},
                       14, 12);
    };
    require_cell(joined(1), "clock", 1, 0, 4, 2);
    require_cell(joined(0), "clock", 8, 0, 4, 2);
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
