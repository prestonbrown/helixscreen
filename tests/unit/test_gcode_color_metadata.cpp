// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "gcode_color_metadata.h"

#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "../catch_amalgamated.hpp"

using helix::gcode::classify_file_colors;
using helix::gcode::clean_color_hex;
using helix::gcode::parse_filament_color_palette;
using Palette = std::vector<std::string>;

TEST_CASE("parse_filament_color_palette - header line to tool colors", "[gcode][color_metadata]") {
    // An invalid or empty entry keeps its slot, so a tool number indexes the palette.
    struct Row {
        const char* line;
        Palette colors; ///< empty: rejected
    };
    const Row rows[] = {
        {"; extruder_colour = #FF0000", {"#FF0000"}},
        {";extruder_color=#00FF00", {"#00FF00"}},
        {"; filament_colour = #0000FF", {"#0000FF"}},
        {"; filament_color = #ABCDEF", {"#ABCDEF"}},
        {"; EXTRUDER_COLOUR = #112233", {"#112233"}},
        {"; extruder_colour = #ED1C24;#00C1AE;#F4E2C1;#000000",
         {"#ED1C24", "#00C1AE", "#F4E2C1", "#000000"}},
        {"; extruder_colour = #FF0000;;#00FF00", {"#FF0000", "", "#00FF00"}},
        {"; extruder_colour = #FF0000,,#00FF00", {"#FF0000", "", "#00FF00"}},
        {"; extruder_colour = #FF0000;#XYZ;#00FF00", {"#FF0000", "", "#00FF00"}},
        {"; extruder_colour = #800080;#63A5BB,#000000;#FFFFFF",
         {"#800080", "#63A5BB", "#000000", "#FFFFFF"}},
        {"; extruder_colour = #FF0000\r\n", {"#FF0000"}},
        {"; extruder_colour = #FF0000 ; # not a color", {"#FF0000", ""}},
        {"; filament_colour = \"#FF0000\"", {"#FF0000"}},
        {";extruder_colour=#AA0000 ; #00BB00 ;#0000CC", {"#AA0000", "#00BB00", "#0000CC"}},
        {"; extruder_colour = #11223344", {"#11223344"}},
        {"; bed_colour = #FF0000", {}},
        {"; extruder_colour", {}},
        {"; some_key = extruder_colour", {}},
        {"; extruder_colour = ", {}},
        {"; extruder_colour = ;;;", {}},
        {"not a color line", {}},
    };
    for (const auto& r : rows) {
        INFO(r.line);
        Palette palette{"#STALE"}; // cleared on every call
        CHECK(parse_filament_color_palette(r.line, palette) == !r.colors.empty());
        CHECK(palette == r.colors);
    }
}

TEST_CASE("classify_file_colors - what a file offers", "[gcode][color_metadata]") {
    // Streaming (an initial tool is passed) answers one way or the other: a 1-entry
    // palette collapses to a single color. Full load offers both, the palette first.
    struct Row {
        Palette colors;
        const char* filament_color;
        std::optional<int> initial_tool; ///< unset: full load
        Palette palette;
        const char* single;
    };
    const Row rows[] = {
        {{"#800080", "#63A5BB"}, "#800080", 0, {"#800080", "#63A5BB"}, ""},
        {{"#FF0000"}, "#FF0000", 0, {}, "#FF0000"},
        {{"#00FF00"}, "#800080", 0, {}, "#00FF00"}, // the initial tool's own entry wins
        {{}, "#800080", -1, {}, "#800080"},
        {{}, "", -1, {}, ""}, // neither: the renderer keeps its theme default
        {{"#800080", "#63A5BB"}, "#800080", std::nullopt, {"#800080", "#63A5BB"}, "#800080"},
        {{"#FF0000"}, "#FF0000", std::nullopt, {"#FF0000"}, "#FF0000"},
        {{}, "#", std::nullopt, {}, ""}, // must not become black via strtol
    };
    for (const auto& r : rows) {
        CAPTURE(r.colors, r.filament_color, r.initial_tool.value_or(-99));
        const auto d = r.initial_tool
                           ? classify_file_colors(r.colors, r.filament_color, *r.initial_tool)
                           : classify_file_colors(r.colors, r.filament_color);
        CHECK(d.palette == r.palette);
        CHECK(d.has_palette() == !r.palette.empty());
        CHECK(d.has_single_color() == !std::string(r.single).empty());
        if (d.has_single_color()) {
            CHECK(d.single_color == r.single);
        }
        if (r.initial_tool) {
            CHECK(d.initial_tool == *r.initial_tool);
        }
    }
}

TEST_CASE("clean_color_hex - standalone value validation", "[gcode][color_metadata]") {
    const std::pair<const char*, const char*> rows[] = {
        {"#FF0000", "#FF0000"},
        {"  #00FF00  ", "#00FF00"},
        {"\"#0000FF\"", "#0000FF"},
        {"#11223344", "#11223344"},
        {"", ""},
        {"FF0000", ""},
        {"#FF00", ""},
        {"#FF00000", ""},
        {"#GGGGGG", ""},
        {"red", ""},
        {"#800080,#63A5BB", ""}, // a list, not one token
    };
    for (const auto& [value, cleaned] : rows) {
        INFO(value);
        CHECK(clean_color_hex(value) == cleaned);
    }
}
