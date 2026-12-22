// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_display_numbering.cpp
 * @brief Unit tests for display_numbering - the single home of index-to-label conversion
 */

#include "display_numbering.h"
#include "lane_count_label.h"
#include "lvgl.h"
#include "lvgl/src/others/translation/lv_translation.h"
#include "test_helpers/zero_lane_numbering.h"
#include "tool_state.h"

#include <optional>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix::ui;

TEST_CASE("tool_label spells a gcode tool 0-based", "[numbering]") {
    CHECK(tool_label(0) == "T0");
    CHECK(tool_label(1) == "T1");
    CHECK(tool_label(15) == "T15");
}

TEST_CASE("lane_number is the only + 1", "[numbering]") {
    CHECK(lane_number(0) == 1);
    CHECK(lane_number(3) == 4);
    CHECK(lane_number_text(0) == "1");
    CHECK(lane_number_text(3) == "4");
}

TEST_CASE("every LaneNoun has its own words, counted from 1", "[numbering]") {
    // Literals because lv_tr() returns the key with no translation loaded. A position is
    // physical for every noun, Tool included; T<n> belongs to the gcode domain only.
    struct Row {
        LaneNoun noun;
        const char* word;
        const char* label;  // index 3
        const char* backup; // the Endless Spool field
        const char* range;  // indices 4..7
        const char* one;    // a count of 1
        const char* many;   // a count of 12
    };
    const Row rows[] = {
        {LaneNoun::Slot, "Slot", "Slot 4", "Backup Slot", "Slots 5-8", "1 slot", "12 slots"},
        {LaneNoun::Lane, "Lane", "Lane 4", "Backup Lane", "Lanes 5-8", "1 lane", "12 lanes"},
        {LaneNoun::Gate, "Gate", "Gate 4", "Backup Gate", "Gates 5-8", "1 gate", "12 gates"},
        {LaneNoun::Tool, "Tool", "Tool 4", "Backup Tool", "Tools 5-8", "1 tool", "12 tools"},
        {LaneNoun::Feeder, "Feeder", "Feeder 4", "Backup Feeder", "Feeders 5-8", "1 feeder",
         "12 feeders"},
        {LaneNoun::Toolhead, "Toolhead", "Toolhead 4", "Backup Toolhead", "Toolheads 5-8",
         "1 toolhead", "12 toolheads"},
    };
    for (const Row& row : rows) {
        INFO(row.word);
        CHECK(noun_text(row.noun) == row.word);
        CHECK(lane_label(row.noun, 3) == row.label);
        CHECK(backup_lane_text(row.noun) == row.backup);
        CHECK(lane_range_label(row.noun, 4, 7) == row.range);
        CHECK(lane_count_label(row.noun, 1) == row.one);
        CHECK(lane_count_label(row.noun, 12) == row.many);
    }
    CHECK(lane_count_label(LaneNoun::Lane, 0) == "0 lanes");
    CHECK(lane_count_label(LaneNoun::Lane, 2) == "2 lanes");
    // One fixed plural whatever the span: a range agrees with neither of its ends in
    // languages with several plural forms.
    CHECK(lane_range_label(LaneNoun::Slot, 0, 1) == "Slots 1-2");
    CHECK(lane_range_label(LaneNoun::Slot, 0, 9) == "Slots 1-10");
}

TEST_CASE("lane_label with a unit prefixes the unit name", "[numbering]") {
    CHECK(lane_label(LaneNoun::Slot, "Turtle 1", 1) == "Turtle 1 \xc2\xb7 Slot 2");
    // An empty unit name degrades to the single-unit form rather than emitting
    // a leading separator.
    CHECK(lane_label(LaneNoun::Slot, "", 1) == "Slot 2");
}

TEST_CASE("out-of-range indices do not produce a label", "[numbering]") {
    // A negative index means "no lane". Callers must not paint "Slot 0".
    CHECK(lane_number(-1) == -1);
    CHECK(lane_number_text(-1).empty());
    CHECK(lane_label(LaneNoun::Slot, -1).empty());
    CHECK(lane_label(LaneNoun::Slot, "Turtle 1", -1).empty());
    CHECK(tool_label(-1).empty());
}

TEST_CASE("a range with a missing or reversed end has no label, and one position is singular",
          "[numbering]") {
    struct Row {
        LaneNoun noun;
        int first, last;
        const char* want;
    };
    const Row rows[] = {
        {LaneNoun::Slot, -1, 3, ""},         {LaneNoun::Slot, 0, -1, ""},
        {LaneNoun::Slot, 5, 2, ""},          {LaneNoun::Gate, 1, 0, ""},
        {LaneNoun::Gate, 0, 1, "Gates 1-2"}, {LaneNoun::Slot, 2, 2, "Slot 3"},
        {LaneNoun::Lane, 0, 0, "Lane 1"},    {LaneNoun::Toolhead, 3, 3, "Toolhead 4"},
    };
    for (const Row& row : rows) {
        CAPTURE(static_cast<int>(row.noun), row.first, row.last);
        CHECK(lane_range_label(row.noun, row.first, row.last) == row.want);
    }
}

TEST_CASE("is_generated_tool_name separates a gcode identity from a chosen name", "[numbering]") {
    // The T<n> form tool_label() produces may be renumbered for display; a name
    // its owner wrote into printer.cfg is what the machine is labeled with.
    CHECK(is_generated_tool_name("T0"));
    CHECK(is_generated_tool_name("T15"));
    CHECK(is_generated_tool_name(tool_label(7)));
    CHECK_FALSE(is_generated_tool_name("Left"));
    CHECK_FALSE(is_generated_tool_name("T"));
    CHECK_FALSE(is_generated_tool_name(""));
    CHECK_FALSE(is_generated_tool_name("t0"));
    CHECK_FALSE(is_generated_tool_name("T0a"));
    CHECK_FALSE(is_generated_tool_name("Tool 1"));
}

TEST_CASE("tool badges show unless every tool feeds the lane of its own number",
          "[numbering][tool_badge]") {
    struct Row {
        const char* name;
        std::vector<int> tool_to_slot;
        int slots;
        bool shown;
    };
    const Row rows[] = {
        {"identity, though slot 0 displays as lane 1", {0, 1, 2, 3}, 4, false},
        {"identity of 8", {0, 1, 2, 3, 4, 5, 6, 7}, 8, false},
        {"spare lanes carry no tool", {0, 1}, 4, false},
        {"swapped", {1, 0, 2, 3}, 4, true},
        {"shifted by one", {1, 2, 3, 0}, 4, true},
        {"two tools on one lane", {0, 1, 2, 2}, 4, true},
        {"only the last moved", {0, 1, 2, 3, 4, 5, 6, 0}, 8, true},
        {"a tool with no lane", {0, -1, 2, 3}, 4, true},
        {"a lane the system does not have", {0, 1, 2, 3, 4}, 4, true},
        {"empty map is no proof", {}, 4, true},
        {"empty map, no lanes", {}, 0, true},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        CHECK(tool_badges_add_information(row.tool_to_slot, row.slots) == row.shown);
    }
}

// Full / Short / Code are tool_label_in_form(); name, number and badge are the three
// single-part spellings.
TEST_CASE("each tool spelling follows the noun, the style and the configured name",
          "[numbering][1769][tool_style][2030]") {
    constexpr auto Phys = ToolNumberStyle::Physical;
    constexpr auto Gcode = ToolNumberStyle::Gcode;
    constexpr auto Tool = LaneNoun::Tool;
    constexpr auto Head = LaneNoun::Toolhead;
    struct Row {
        LaneNoun noun;
        ToolNumberStyle style;
        const char* name;
        int index;
        const char* full;
        const char* brief;
        const char* code;
        const char* label; // tool_name_label
        const char* number;
        const char* badge;
    };
    const Row rows[] = {
        // Klipper and the slicer say T1 for the second tool; the machine says Tool 2.
        {Tool, Phys, "T0", 0, "Tool 1 (T0)", "1", "T0", "Tool 1", "1", "1"},
        {Tool, Phys, "T1", 1, "Tool 2 (T1)", "2", "T1", "Tool 2", "2", "2"},
        {Tool, Phys, "T11", 11, "Tool 12 (T11)", "12", "T11", "Tool 12", "12", "12"},
        {Head, Phys, "T2", 2, "Toolhead 3 (T2)", "3", "T2", "Toolhead 3", "3", "3"},
        // A configured name is what the machine is labeled with; it replaces the noun.
        {Tool, Phys, "Left", 0, "Left (T0)", "1", "T0", "Left", "1", "Left"},
        {Head, Phys, "Left", 0, "Left (T0)", "1", "T0", "Left", "1", "Left"},
        {Tool, Phys, "Right", 1, "Right (T1)", "2", "T1", "Right", "2", "Right"},
        // Not the generated spelling: lowercase, or a T with no digits.
        {Tool, Phys, "t0", 0, "t0 (T0)", "1", "T0", "t0", "1", "t0"},
        {Tool, Phys, "T", 0, "T (T0)", "1", "T0", "T", "1", "T"},
        // Gcode style: the section name the owner wrote, even with a gap in the numbering.
        {Tool, Gcode, "T0", 0, "T0", "T0", "T0", "T0", "T0", "T0"},
        {Tool, Gcode, "T5", 2, "T5", "T5", "T5", "T5", "T5", "T5"},
        {Tool, Gcode, "Left", 1, "Left (T1)", "T1", "T1", "Left", "T1", "Left"},
        // No position, no text.
        {Tool, Phys, "T0", -1, "", "", "", "", "", ""},
        {Tool, Phys, "Left", -1, "", "", "", "", "", ""},
        {Tool, Gcode, "T0", -1, "", "", "", "", "", ""},
    };
    for (const Row& row : rows) {
        CAPTURE(static_cast<int>(row.noun), static_cast<int>(row.style), row.name, row.index);
        const auto in_form = [&row](ToolLabelForm form) {
            return tool_label_in_form(row.noun, row.style, row.name, row.index, form);
        };
        CHECK(in_form(ToolLabelForm::Full) == row.full);
        CHECK(in_form(ToolLabelForm::Short) == row.brief);
        CHECK(in_form(ToolLabelForm::Code) == row.code);
        CHECK(tool_name_label(row.noun, row.style, row.name, row.index) == row.label);
        CHECK(tool_number_text(row.style, row.name, row.index) == row.number);
        CHECK(tool_badge_label(row.style, row.name, row.index) == row.badge);
    }
}

TEST_CASE("a lane rig's toolhead badge keeps its extruder letter",
          "[numbering][tool_style][2030]") {
    // A head with no G-code name (tools name lanes): "E2" in either style.
    const helix::HeadIdentity lane_head{{}, 1, {}};
    for (const ToolNumberStyle style : {ToolNumberStyle::Physical, ToolNumberStyle::Gcode}) {
        CHECK(head_toolhead_badge_label(style, lane_head) == extruder_label(1));
    }
    // A tool changer's head stays the narrow-cell number ("2"), or its T name.
    const helix::HeadIdentity changer_head{"T1", 1, {}};
    CHECK(head_toolhead_badge_label(ToolNumberStyle::Physical, changer_head) == "2");
    CHECK(head_toolhead_badge_label(ToolNumberStyle::Gcode, changer_head) == "T1");
    CHECK(head_toolhead_badge_label(ToolNumberStyle::Physical, helix::HeadIdentity{}).empty());
}

TEST_CASE("the tool number setting overrides the backend only when not Auto",
          "[numbering][tool_style]") {
    CHECK(resolve_tool_number_style(ToolNumberStyleSetting::Auto, ToolNumberStyle::Gcode) ==
          ToolNumberStyle::Gcode);
    CHECK(resolve_tool_number_style(ToolNumberStyleSetting::Auto, ToolNumberStyle::Physical) ==
          ToolNumberStyle::Physical);
    CHECK(resolve_tool_number_style(ToolNumberStyleSetting::Physical, ToolNumberStyle::Gcode) ==
          ToolNumberStyle::Physical);
    CHECK(resolve_tool_number_style(ToolNumberStyleSetting::Gcode, ToolNumberStyle::Physical) ==
          ToolNumberStyle::Gcode);
}

TEST_CASE("pick_tool_label_form takes the most informative form that fits", "[numbering][1769]") {
    std::vector<ToolLabelForm> asked;
    auto fits_only = [&asked](std::optional<ToolLabelForm> accepted) {
        asked.clear();
        return [&asked, accepted](ToolLabelForm f) {
            asked.push_back(f);
            return accepted && f == *accepted;
        };
    };

    SECTION("room for the full label") {
        CHECK(pick_tool_label_form([](ToolLabelForm) { return true; }) == ToolLabelForm::Full);
    }
    SECTION("only the number fits") {
        CHECK(pick_tool_label_form(fits_only(ToolLabelForm::Short)) == ToolLabelForm::Short);
        // Full was tried first and refused; Short was then asked, and Code never is.
        CHECK(asked == std::vector<ToolLabelForm>{ToolLabelForm::Full, ToolLabelForm::Short});
    }
    SECTION("nothing fits: the shortest form, never nothing") {
        CHECK(pick_tool_label_form(fits_only(std::nullopt)) == ToolLabelForm::Short);
    }
    SECTION("the first accepted form wins without asking the rest") {
        CHECK(pick_tool_label_form(fits_only(ToolLabelForm::Full)) == ToolLabelForm::Full);
        CHECK(asked == std::vector<ToolLabelForm>{ToolLabelForm::Full});
    }
}

TEST_CASE("counting from 0 changes positions, never G-code names or ordinals", "[numbering]") {
    CHECK_FALSE(lane_numbering_from_zero());
    ScopedZeroLaneNumbering zero;

    CHECK(lane_number(0) == 0);
    CHECK(lane_number(3) == 3);
    CHECK(lane_number_text(0) == "0");
    CHECK(lane_label(LaneNoun::Gate, 0) == "Gate 0");
    CHECK(lane_label(LaneNoun::Slot, "Turtle 1", 2) ==
          std::string("Turtle 1 ") + kUnitSeparator + " Slot 2");
    CHECK(lane_range_label(LaneNoun::Gate, 0, 3) == "Gates 0-3");
    CHECK(lane_range_label(LaneNoun::Gate, 2, 2) == "Gate 2");

    CHECK(lane_number(-1) == -1);
    CHECK(lane_number_text(-1).empty());
    CHECK(lane_label(LaneNoun::Slot, -1).empty());

    CHECK(tool_label(0) == "T0");
    CHECK(tool_label(2) == "T2");
    CHECK(display_ordinal(0) == 1);
    CHECK(display_ordinal(-1) == -1);

    // The tool labels: the position recounts, and Full does not repeat its own number.
    const auto in_form = [](LaneNoun noun, const char* name, int index, ToolLabelForm form) {
        return tool_label_in_form(noun, ToolNumberStyle::Physical, name, index, form);
    };
    CHECK(in_form(LaneNoun::Tool, "T0", 0, ToolLabelForm::Full) == "Tool 0");
    CHECK(in_form(LaneNoun::Tool, "T3", 3, ToolLabelForm::Full) == "Tool 3");
    CHECK(in_form(LaneNoun::Toolhead, "T2", 2, ToolLabelForm::Full) == "Toolhead 2");
    CHECK(in_form(LaneNoun::Tool, "T0", 0, ToolLabelForm::Short) == "0");
    CHECK(in_form(LaneNoun::Tool, "T1", 1, ToolLabelForm::Code) == "T1");
    CHECK(in_form(LaneNoun::Tool, "Left", 0, ToolLabelForm::Full) == "Left (T0)");
}

TEST_CASE("active_tool_name_label names a tool the way the screen numbers lanes",
          "[numbering][target_tool]") {
    CHECK(active_tool_name_label("T0", 0) == "Tool 1");
    CHECK(active_tool_name_label("T3", 3) == "Tool 4");
    // A configured name is what the machine is labeled with: shown as is.
    CHECK(active_tool_name_label("Left", 0) == "Left");
    ScopedZeroLaneNumbering zero;
    CHECK(active_tool_name_label("T0", 0) == "Tool 0");
}
