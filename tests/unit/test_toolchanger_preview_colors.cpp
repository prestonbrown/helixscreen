// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_toolchanger_preview_colors.cpp
 * @brief The streaming G-code preview's per-tool colour path.
 *
 * A tool changer (Snapmaker U1, 961MB RAM) streams every file above a few MB,
 * and streaming holds no ParsedGCodeFile. Everything the print-status preview
 * knew about which tool printed what came from ParsedGCodeFile, so the whole
 * model rendered in T0's colour. These cover the streaming-side replacements:
 *
 *   - the layer index tracks the RUNNING tool, not just the file's first one,
 *     and accumulates the used-tool set in the same pass;
 *   - each layer chunk is parsed seeded with the tool active at ITS byte
 *     offset, so a tool change in a previous chunk is not lost;
 *   - a shorter AMS override vector does not discard slicer palette entries for
 *     higher tool indices.
 */

#include "ams_types.h"
#include "filament_mapper.h"
#include "filament_mapping_plan.h"
#include "gcode_color_palette.h"
#include "gcode_layer_index.h"
#include "gcode_parser.h"
#include "gcode_streaming_controller.h"

#include <cstdio>
#include <fstream>
#include <set>
#include <string>
#include <unistd.h>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix::gcode;

namespace {

/// Writes @p content to a uniquely-named temp file and removes it on scope exit.
class TempGCodeFile {
  public:
    explicit TempGCodeFile(const std::string& content) {
        char temp_path[] = "/tmp/helix_tc_preview_XXXXXX";
        int fd = mkstemp(temp_path);
        REQUIRE(fd != -1);
        close(fd);
        path_ = temp_path;
        std::ofstream out(path_);
        out << content;
    }

    ~TempGCodeFile() {
        std::remove(path_.c_str());
    }

    const std::string& path() const {
        return path_;
    }

  private:
    std::string path_;
};

/// Two tool changes, each landing in the byte range of the layer BEFORE the one
/// that has to be printed with it — the shape that makes a per-layer parse lose
/// the tool. Layer 0 prints with T0, layers 1 and 2 with T1 (layer 2's chunk
/// contains no T command at all), layer 3 with T2.
const std::string kToolchangerGcode = R"(; toolchanger sample
M82
G28
T0
G1 Z0.3 F1000
G1 X10 Y10 E1
G1 X20 Y10 E2
T1
G1 Z0.6 F1000
G1 X30 Y10 E3
G1 X40 Y10 E4
G1 Z0.9 F1000
G1 X50 Y10 E5
G1 X60 Y10 E6
T2
G1 Z1.2 F1000
G1 X70 Y10 E7
G1 X80 Y10 E8
)";

/// Collect the distinct tool indices tagged on a streamed layer's segments.
std::set<int> tools_in_layer(GCodeStreamingController& ctrl, size_t layer) {
    std::set<int> tools;
    auto segments = ctrl.get_layer_segments(layer);
    REQUIRE(segments != nullptr);
    REQUIRE_FALSE(segments->empty());
    for (const auto& seg : *segments) {
        tools.insert(static_cast<int>(seg.tool_index));
    }
    return tools;
}

} // namespace

// The streaming layer index is tool-aware

TEST_CASE("Layer index: a standalone T survives leading whitespace",
          "[gcode][toolchanger][layer_index]") {
    // A hand-rolled T parse such as `line[0] == 'T'` differs from the
    // canonical tool_index_for_line(): it misses an indented tool change and
    // takes "T0.5" (another command) as one. The index goes through the one
    // parser the full-file path uses.
    TempGCodeFile file(R"(G28
T0.5
  t2 ; indented tool change
G1 Z0.3 F1000
G1 X10 Y10 E1
)");
    GCodeLayerIndex index;
    REQUIRE(index.build_from_file(file.path()));
    // "T0.5" is not a tool change; the indented t2 is.
    REQUIRE(index.get_stats().initial_tool_index == 2);
}

TEST_CASE("Layer index: a tool change carrying macro parameters is still a tool change",
          "[gcode][toolchanger][layer_index][1848]") {
    TempGCodeFile file(R"(G28
T0 PURGE_LENGTH=121.399 NEW_EXTRUDER_TEMP=222
G1 Z0.3 F1000
G1 X10 Y10 E1
T1 PURGE_LENGTH=98.2 NEW_EXTRUDER_TEMP=230
G1 X20 Y20 E1
G1 Z0.5 F1000
T2 PURGE_LENGTH=0 ; change
G1 X30 Y30 E1
)");
    GCodeLayerIndex index;
    REQUIRE(index.build_from_file(file.path()));
    CHECK(index.get_stats().initial_tool_index == 0);
    CHECK(index.get_stats().tools_used == std::set<int>{0, 1, 2});
}

TEST_CASE("Streaming: a layer chunk is parsed with the tool active at its offset",
          "[gcode][toolchanger][streaming]") {
    // The bug: every chunk was seeded with the FILE-GLOBAL first tool, so on a
    // tool changer every segment reported T0 and the preview coloured the whole
    // model with lane 0's filament.
    TempGCodeFile file(kToolchangerGcode);
    GCodeStreamingController ctrl;
    REQUIRE(ctrl.open_file(file.path()));
    REQUIRE(ctrl.get_layer_count() == 4);

    SECTION("layer printed before any tool change keeps T0") {
        REQUIRE(tools_in_layer(ctrl, 0) == std::set<int>{0});
    }
    SECTION("tool change in the previous chunk is carried into this one") {
        REQUIRE(tools_in_layer(ctrl, 1) == std::set<int>{1});
    }
    SECTION("a chunk containing no T at all inherits the running tool") {
        REQUIRE(tools_in_layer(ctrl, 2) == std::set<int>{1});
    }
    SECTION("a later tool change is picked up") {
        REQUIRE(tools_in_layer(ctrl, 3) == std::set<int>{2});
    }
}

TEST_CASE("Layer index: layers before the file's first tool change have no tool",
          "[gcode][toolchanger][layer_index]") {
    // -1 is what makes the streaming controller fall back to initial_tool_index
    // for the layers that genuinely predate any tool change. A single-extruder
    // file must not suddenly claim T0 here.
    TempGCodeFile file(R"(M82
G28
G1 Z0.3 F1000
G1 X10 Y10 E1
G1 Z0.6 F1000
G1 X20 Y10 E2
)");
    GCodeLayerIndex index;
    REQUIRE(index.build_from_file(file.path()));
    REQUIRE(index.get_layer_count() == 2);
    REQUIRE(index.get_entry(0).start_tool == -1);
    REQUIRE(index.get_entry(1).start_tool == -1);
    REQUIRE(index.get_stats().tools_used.empty());
    REQUIRE(index.get_stats().initial_tool_index == -1);
}

// A shorter override vector must not discard slicer palette entries

TEST_CASE("Palette: each tool resolves its own color or none", "[gcode][toolchanger][palette]") {
    constexpr int kNone = -1; // the caller's fallback
    struct Row {
        const char* name;
        std::vector<std::string> slicer;
        std::vector<uint32_t> overrides;
        std::vector<int> want;
    };
    const Row rows[] = {
        // Tools past the override count keep what the slicer said.
        {"shorter override",
         {"#FF0000", "#00FF00", "#0000FF", "#FFFF00"},
         {0xAAAAAA, 0xBBBBBB},
         {0xAAAAAA, 0xBBBBBB, 0x0000FF, 0xFFFF00}},
        // The palette is slot-aligned: a gap keeps its index.
        {"empty interior slot", {"#FF0000", "", "#0000FF"}, {}, {0xFF0000, kNone, 0x0000FF}},
        {"unparseable entries",
         {"#FF0000", "#", "nonsense", "#0000FF"},
         {},
         {0xFF0000, kNone, kNone, 0x0000FF}},
        {"8-digit RGBA", {"#800080FF", "#00C1AE"}, {}, {0x800080, 0x00C1AE}},
        {"override fills a gap",
         {"#FF0000", "", "#0000FF"},
         {0xAAAAAA, 0xBBBBBB},
         {0xAAAAAA, 0xBBBBBB, 0x0000FF}},
        {"longer override grows",
         {"#FF0000"},
         {0xAAAAAA, 0xBBBBBB, 0xCCCCCC},
         {0xAAAAAA, 0xBBBBBB, 0xCCCCCC}},
    };
    const lv_color_t sentinel = lv_color_hex(0x123456);
    for (const Row& row : rows) {
        INFO(row.name);
        GCodeColorPalette pal;
        pal.set_from_hex_palette(row.slicer);
        pal.apply_overrides(row.overrides);
        REQUIRE(pal.tool_colors.size() == row.want.size());
        for (size_t i = 0; i < row.want.size(); ++i) {
            CAPTURE(i);
            const lv_color_t want =
                row.want[i] == kNone ? sentinel : lv_color_hex(static_cast<uint32_t>(row.want[i]));
            CHECK(lv_color_to_u32(pal.resolve(static_cast<int>(i), sentinel)) ==
                  lv_color_to_u32(want));
        }
    }
}

// F. ONE colour rule: colour(tool N) = colour of the lane that actually prints N

namespace {

/// Four heads holding, in physical order: black, off-white, red, gold. These are
/// the real lane colours from the U1 the maintainer is testing on.
std::vector<helix::AvailableSlot> u1_lanes() {
    std::vector<helix::AvailableSlot> slots;
    const uint32_t colors[] = {0x080A0D, 0xE2DEDB, 0xE72F1D, 0xF4C032};
    for (int i = 0; i < 4; ++i) {
        helix::AvailableSlot s{};
        s.slot_index = i;
        s.backend_index = 0;
        s.color_rgb = colors[i];
        s.material = "PLA";
        s.is_empty = false;
        s.current_tool_mapping = -1;
        slots.push_back(s);
    }
    return slots;
}

} // namespace

TEST_CASE("Routing: both tools resolve to their real head, not the identity answer",
          "[gcode][toolchanger][routing]") {
    // The discriminating case. The file is sliced T0=red body, T3=black bits, but
    // physically red sits in head 2 and black in head 0 — inverted from the file.
    // Firmware routing for this print: T0->head2, T3->head0. NEITHER tool is
    // identity, so an identity read is wrong for both and the test can tell.
    std::vector<int> routing(4, -1);
    routing[0] = 2; // body  -> head 2 (red)
    routing[3] = 0; // bits  -> head 0 (black)

    const auto slots = u1_lanes();
    const auto colors = helix::FilamentMapper::routed_tool_colors(
        routing, slots, helix::printer::ToolMappingOrigin::Unvouched);

    REQUIRE(colors.size() == 4);
    // Correct render: body red, bits black.
    REQUIRE(colors[0] == 0xE72F1D);
    REQUIRE(colors[3] == 0x080A0D);
    // The broken render this replaces: identity would paint body black, bits gold.
    REQUIRE(colors[0] != 0x080A0D);
    REQUIRE(colors[3] != 0xF4C032);
}

TEST_CASE("Routing: says nothing when it knows nothing", "[gcode][toolchanger][routing]") {
    SECTION("no routing published — an empty vector is not identity") {
        // The idle trap: with no print task the firmware holds a default identity
        // map. The backend answers empty there, and empty must stay empty rather
        // than being read as 'T0->head0'.
        REQUIRE(helix::FilamentMapper::routed_tool_colors(
                    {}, u1_lanes(), helix::printer::ToolMappingOrigin::Unvouched)
                    .empty());
    }
    SECTION("a tool with no routing entry stays unknown, not head 0") {
        std::vector<int> routing = {2, -1};
        const auto colors = helix::FilamentMapper::routed_tool_colors(
            routing, u1_lanes(), helix::printer::ToolMappingOrigin::Unvouched);
        REQUIRE(colors.size() == 2);
        REQUIRE(colors[0] == 0xE72F1D);
        REQUIRE(colors[1] == 0x808080);
    }
    SECTION("all lanes at the default colour would only overwrite the slicer palette") {
        auto slots = u1_lanes();
        for (auto& s : slots) {
            s.color_rgb = 0x808080;
        }
        REQUIRE(helix::FilamentMapper::routed_tool_colors(
                    {0, 1, 2, 3}, slots, helix::printer::ToolMappingOrigin::Unvouched)
                    .empty());
    }
    SECTION("a routing entry pointing at a slot that does not exist keeps the others") {
        auto slots = u1_lanes();
        slots.resize(2);
        const auto colors = helix::FilamentMapper::routed_tool_colors(
            {0, 1, 2, 3}, slots, helix::printer::ToolMappingOrigin::Unvouched);
        REQUIRE(colors.size() == 4);
        REQUIRE(colors[0] == slots[0].color_rgb);
        REQUIRE(colors[1] == slots[1].color_rgb);
        REQUIRE(colors[2] == 0x808080);
        REQUIRE(colors[3] == 0x808080);
    }
}

TEST_CASE("Routing: a tool routed to an EMPTY lane resolves unknown, not to its stale colour",
          "[gcode][toolchanger][routing]") {
    // An emptied lane keeps reporting whatever used to be in it. Painting a tool
    // with a filament that is not loaded is the same class of confident-wrong
    // answer as the identity map, so it must resolve unknown instead.
    auto slots = u1_lanes();
    slots[2].is_empty = true; // red spool pulled; colour field still says E72F1D

    const auto colors = helix::FilamentMapper::routed_tool_colors(
        {2, 0}, slots, helix::printer::ToolMappingOrigin::Unvouched);

    REQUIRE(colors.size() == 2);
    REQUIRE(colors[0] == 0x808080); // routed to the empty head -> unknown
    REQUIRE(colors[0] != 0xE72F1D); // NOT the stale colour it still reports
    REQUIRE(colors[1] == 0x080A0D); // the loaded head still answers normally
}

// effective_routing — which map may answer when the backend publishes nothing
//
// This is the seam the identity answer came back through. The pure colour
// resolver already refused an empty routing, but its CALLER substituted the
// attachment map first, so the refusal never ran: on a U1 with no print task
// configured the preview resolved every tool to its own head index and rendered
// a red-body/black-tail file as black body, red tail. Hardware-observed.

TEST_CASE("effective_routing: an attachment map stands in only where it is the routing",
          "[gcode][toolchanger][routing]") {
    struct Row {
        const char* name;
        std::vector<int> published, own;
        bool own_is_routing;
        std::vector<int> want;
    };
    const Row rows[] = {
        // Head N owns slot N says nothing about which head prints which tool.
        {"tool changer, nothing published", {}, {0, 1, 2, 3}, false, {}},
        // One nozzle fed by many lanes: the physical map is the print routing.
        {"filament system, nothing published", {}, {2, 0, 1}, true, {2, 0, 1}},
        {"published wins over attachment", {2, 1, 0, 3}, {0, 1, 2, 3}, false, {2, 1, 0, 3}},
        {"published wins over routing", {2, 1, 0, 3}, {0, 1, 2, 3}, true, {2, 1, 0, 3}},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        CHECK(helix::FilamentMapper::effective_routing(row.published, row.own,
                                                       row.own_is_routing) == row.want);
    }
}
