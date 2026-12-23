// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "gcode_geometry_builder.h"
#include "gcode_parser.h"

#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix::gcode;

TEST_CASE("MultiColor - colour headers fill the tool palette", "[gcode][multicolor][parser]") {
    struct Row {
        const char* name;
        std::vector<std::string> header;
        std::vector<std::string> palette;
    };
    const Row rows[] = {
        {"OrcaSlicer extruder_colour",
         {"; extruder_colour = #ED1C24;#00C1AE;#F4E2C1;#000000"},
         {"#ED1C24", "#00C1AE", "#F4E2C1", "#000000"}},
        {"uneven whitespace",
         {";extruder_colour=#AA0000 ; #00BB00 ;#0000CC"},
         {"#AA0000", "#00BB00", "#0000CC"}},
        {"filament_colour as fallback",
         {"; filament_colour = #FF0000;#00FF00;#0000FF"},
         {"#FF0000", "#00FF00", "#0000FF"}},
        {"extruder_colour replaces filament_colour",
         {"; filament_colour = #111111;#222222", "; extruder_colour = #AA0000;#00BB00"},
         {"#AA0000", "#00BB00"}},
        {"filament_colour never replaces extruder_colour",
         {"; extruder_colour = #AA0000;#00BB00", "; filament_colour = #111111;#222222"},
         {"#AA0000", "#00BB00"}},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        GCodeParser parser;
        for (const auto& line : row.header) {
            parser.parse_line(line);
        }
        CHECK(parser.get_tool_color_palette() == row.palette);
    }
}

TEST_CASE("MultiColor - wipe tower brim markers mark the segments", "[gcode][multicolor][parser]") {
    GCodeParser parser;
    parser.parse_line("; WIPE_TOWER_BRIM_START");
    parser.parse_line("G1 X10 Y10 E1");
    parser.parse_line("; WIPE_TOWER_BRIM_END");

    auto result = parser.finalize();

    REQUIRE(result.get_object_name(result.layers[0].segments[0].object_name_index) ==
            "__WIPE_TOWER__");
}

TEST_CASE("MultiColor - a four-color print keeps tools and wipe tower per layer",
          "[gcode][multicolor][integration]") {
    GCodeParser parser;
    for (const char* line : {
             "; extruder_colour = #ED1C24;#00C1AE;#F4E2C1;#000000",
             ";LAYER_CHANGE",
             ";Z:0.2",
             "T0",
             "G1 X10 Y10 Z0.2 E0",
             "G1 X50 Y10 E2",
             "G1 X50 Y50 E4",
             "; WIPE_TOWER_START",
             "G1 X80 Y10 E5",
             "G1 X90 Y10 E6",
             "; WIPE_TOWER_END",
             "T1",
             "G1 X20 Y20 E7",
             ";LAYER_CHANGE",
             ";Z:0.4",
             "T0",
             "G1 X10 Y10 Z0.4 E8",
             "T2",
             "G1 X50 Y50 E9",
             "T3",
             "G1 X30 Y30 E10",
             "T1",
             "G1 X20 Y20 E11",
         }) {
        parser.parse_line(line);
    }
    auto result = parser.finalize();

    CHECK(result.tool_color_palette ==
          std::vector<std::string>{"#ED1C24", "#00C1AE", "#F4E2C1", "#000000"});
    REQUIRE(result.layers.size() == 2);

    std::vector<std::vector<int>> tools(2); // tool order of the extrusions, repeats merged
    int tower_segments = 0;
    for (size_t i = 0; i < result.layers.size(); ++i) {
        for (const auto& seg : result.layers[i].segments) {
            if (result.get_object_name(seg.object_name_index) == "__WIPE_TOWER__") {
                ++tower_segments;
            }
            if (seg.is_extrusion && (tools[i].empty() || tools[i].back() != seg.tool_index)) {
                tools[i].push_back(seg.tool_index);
            }
        }
    }
    CHECK(tools[0] == std::vector<int>{0, 1});
    CHECK(tools[1] == std::vector<int>{0, 2, 3, 1});
    CHECK(tower_segments == 2);

    GeometryBuilder builder;
    builder.set_tool_color_palette(result.tool_color_palette);
    SimplificationOptions opts;
    opts.enable_merging = false;
    auto geometry = builder.build(result, opts);
    CHECK(geometry.vertices.size() > 0);
    CHECK(geometry.color_palette.size() > 0);
}

TEST_CASE("MultiColor - Backward compatibility", "[gcode][multicolor][compatibility]") {
    GCodeParser parser;

    SECTION("Single-color file without palette") {
        parser.parse_line("; filament_colour = #26A69A"); // Single color, no semicolons
        parser.parse_line("G1 X0 Y0 Z0.2 E0");
        parser.parse_line("G1 X10 Y0 E1");

        auto result = parser.finalize();

        // Single color might result in 0 or 1 palette entries depending on parsing
        REQUIRE(result.layers.size() > 0);
        REQUIRE(result.layers[0].segments.size() > 0);
        REQUIRE(result.layers[0].segments[0].tool_index == 0);
    }

    SECTION("Comma-separated filament_colour is a palette, not one blob") {
        // A comma-joined list must reach the per-tool palette; the whole-line
        // blob must never land in filament_color_hex (strtol would silently
        // read only the first field, painting the model in T0's color).
        parser.parse_line("; filament_colour = #800080,#63A5BB,#000000,#FFFFFF");
        parser.parse_line("G1 X0 Y0 Z0.2 E0");
        parser.parse_line("G1 X10 Y0 E1");

        auto result = parser.finalize();

        REQUIRE(result.tool_color_palette.size() == 4);
        REQUIRE(result.tool_color_palette[0] == "#800080");
        REQUIRE(result.tool_color_palette[3] == "#FFFFFF");
        REQUIRE(result.filament_color_hex != "#800080,#63A5BB,#000000,#FFFFFF");
    }

    SECTION("Single color behind an empty leading slot is still captured") {
        // Slot 0 unknown: the palette's first entry is an empty placeholder,
        // and the single-color fallback must skip it rather than store "".
        parser.parse_line("; filament_colour = ,, #00FF00");
        parser.parse_line("G1 X0 Y0 Z0.2 E0");
        parser.parse_line("G1 X10 Y0 E1");

        auto result = parser.finalize();

        REQUIRE(result.filament_color_hex == "#00FF00");
    }

    SECTION("A colon-separated key form parses like the '=' form") {
        parser.parse_line("; filament_colour: #FF8800");
        parser.parse_line("G1 X0 Y0 Z0.2 E0");
        parser.parse_line("G1 X10 Y0 E1");

        auto result = parser.finalize();

        REQUIRE(result.filament_color_hex == "#FF8800");

        // A list in the same form is a per-tool palette, never one raw blob -
        // on a fresh parser, so the assertion cannot lean on the color above.
        GCodeParser fresh;
        fresh.parse_line("; filament_colour: #800080,#63A5BB");
        fresh.parse_line("G1 X0 Y0 Z0.2 E0");
        fresh.parse_line("G1 X10 Y0 E1");
        auto listed = fresh.finalize();
        REQUIRE(listed.tool_color_palette == std::vector<std::string>{"#800080", "#63A5BB"});
        REQUIRE(listed.filament_color_hex == "#800080");
    }

    SECTION("No color metadata at all") {
        parser.parse_line("G1 X0 Y0 Z0.2 E0");
        parser.parse_line("G1 X10 Y0 E1");

        auto result = parser.finalize();

        REQUIRE(result.tool_color_palette.empty());
        REQUIRE(result.layers.size() > 0);
        REQUIRE(result.layers[0].segments[0].tool_index == 0);
    }
}
