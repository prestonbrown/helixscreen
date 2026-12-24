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
