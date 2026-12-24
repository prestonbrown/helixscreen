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

TEST_CASE("lane_label with a unit prefixes the unit name", "[numbering]") {
    CHECK(lane_label(LaneNoun::Slot, "Turtle 1", 1) == "Turtle 1 \xc2\xb7 Slot 2");
    // An empty unit name degrades to the single-unit form rather than emitting
    // a leading separator.
    CHECK(lane_label(LaneNoun::Slot, "", 1) == "Slot 2");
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
