// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "gcode_layer_index.h"
#include "test_helpers/unique_temp_dir.h"

#include <fstream>
#include <string>
#include <unistd.h>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix::gcode;
using Catch::Approx;

// Helper to create a temporary G-code file
class TempGCodeFile {
  public:
    explicit TempGCodeFile(const std::string& content) {
        path_ = helix::test::unique_temp_file("test_layer_index", "gcode");
        std::ofstream file(path_);
        file << content;
        file.close();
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

TEST_CASE("GCodeLayerIndex - Basic indexing", "[gcode][layer_index]") {
    TempGCodeFile file("G1 Z0.2 F1000\nG1 X10 Y10 E1\nG1 Z0.4 F1000\nG1 X30 Y30 E3\n"
                       "G1 Z0.6 F1000\nG1 X50 Y50 E5\nG1 Z0.8 E6\n");
    GCodeLayerIndex index;
    REQUIRE(index.build_from_file(file.path()));
    REQUIRE(index.is_valid());
    REQUIRE(index.get_layer_count() == 4);
    CHECK(index.get_entry(1).is_valid());
    CHECK(index.get_entry(1).z_height == Approx(0.4f));
    CHECK_FALSE(index.get_entry(100).is_valid());

    const std::pair<float, int> nearest[] = {
        {0.2f, 0}, {0.8f, 3}, {0.25f, 0}, {0.35f, 1}, {0.5f, 1}};
    for (const auto& [z, layer] : nearest) {
        CAPTURE(z);
        CHECK(index.find_layer_at_z(z) == layer);
    }
}

TEST_CASE("GCodeLayerIndex - OrcaSlicer BEFORE/AFTER_LAYER_CHANGE not counted",
          "[gcode][layer_index]") {
    // OrcaSlicer 2.3 emits three markers per layer transition:
    //   ;LAYER_CHANGE           (real)
    //   ;BEFORE_LAYER_CHANGE    (start of user before-layer macro)
    //   ;AFTER_LAYER_CHANGE     (end of user before-layer macro)
    // The user macro often contains a Z-hop (G1 Zn) which consumes the
    // pending_layer_start flag, then ;AFTER_LAYER_CHANGE re-arms it and the
    // real Z move creates a duplicate entry — doubling the layer count and
    // splitting per-layer byte ranges so the renderer draws only the user-macro
    // moves.
    std::string gcode = R"(
;LAYER_CHANGE
;Z:0.2
;BEFORE_LAYER_CHANGE
G1 Z0.4 F600
;AFTER_LAYER_CHANGE
G1 Z0.2 F1000
G1 X10 Y10 E0.1
;LAYER_CHANGE
;Z:0.4
;BEFORE_LAYER_CHANGE
G1 Z0.6 F600
;AFTER_LAYER_CHANGE
G1 Z0.4 F1000
G1 X20 Y20 E0.2
;LAYER_CHANGE
;Z:0.6
;BEFORE_LAYER_CHANGE
G1 Z0.8 F600
;AFTER_LAYER_CHANGE
G1 Z0.6 F1000
G1 X30 Y30 E0.3
)";

    TempGCodeFile file(gcode);
    GCodeLayerIndex index;
    REQUIRE(index.build_from_file(file.path()));

    // One entry per ;LAYER_CHANGE, not one more per ;AFTER_LAYER_CHANGE.
    REQUIRE(index.get_layer_count() == 3);
    // Byte ranges must cover each layer's full content (including the user
    // macro). The first layer must start at offset 0 (or near it) so the
    // ;LAYER_CHANGE marker and following moves are inside layer 0, not skipped.
    REQUIRE(index.get_entry(0).file_offset < index.get_entry(1).file_offset);
    REQUIRE(index.get_entry(1).file_offset < index.get_entry(2).file_offset);
}

TEST_CASE("GCodeLayerIndex - LAYER_CHANGE_HOOK is not a marker", "[gcode][layer_index]") {
    // Locks in the terminator check in is_layer_marker: a comment whose
    // name starts with LAYER_CHANGE but continues into a longer identifier
    // (e.g. a custom ;LAYER_CHANGE_HOOK macro) must not flip the indexer
    // into marker-based mode.
    //
    // Without a terminator check, ;LAYER_CHANGE_HOOK matches,
    // use_layer_markers becomes true, and subsequent Z-changes are ignored
    // because no real marker re-arms pending_layer_start. The whole file
    // collapses to a single layer.
    //
    // Required: ;LAYER_CHANGE_HOOK is rejected, the indexer stays
    // in Z-change mode, and we get one entry per Z transition (3 here).
    std::string gcode = R"(
;LAYER_CHANGE_HOOK
G1 Z0.2 F1000
G1 X10 Y10 E0.1
G1 Z0.4 F1000
G1 X20 Y20 E0.2
G1 Z0.6 F1000
G1 X30 Y30 E0.3
)";

    TempGCodeFile file(gcode);
    GCodeLayerIndex index;
    REQUIRE(index.build_from_file(file.path()));
    REQUIRE(index.get_layer_count() == 3);
}

TEST_CASE("GCodeLayerIndex - per-layer start position", "[gcode][layer_index]") {
    // Each layer is parsed with a fresh GCodeParser, so the index records where the head is
    // at the start of the layer's bytes, or the first move is drawn from the origin.
    struct Row {
        const char* gcode;
        std::vector<glm::vec3> starts; ///< x, y, z per layer
    };
    const Row rows[] = {
        {"G1 X10 Y20 Z0.2\nG1 X30 Y40 E0.1\nG1 X50 Y60 Z0.4\nG1 X70 Y80 E0.2\n"
         "G1 X90 Y100 Z0.6\nG1 X110 Y120 E0.3\n",
         {{0, 0, 0}, {30, 40, 0.2f}, {70, 80, 0.4f}}},
        {"G1 X10 Y20 Z0.2\nG1 X30 Y40 E0.1\nG1 Z0.4\nG1 X50 Y60 E0.2\n",
         {{0, 0, 0}, {30, 40, 0.2f}}}, // a Z-only move keeps X/Y
        {"G1 X10 Y20 Z0.2 ; X999 retract\nG1 X30 Y40 E0.1 ; comment with Y888\n"
         "G1 X50 Y60 Z0.4\n",
         {{0, 0, 0}, {30, 40, 0.2f}}},
    };
    for (const auto& r : rows) {
        INFO(r.gcode);
        TempGCodeFile file(r.gcode);
        GCodeLayerIndex index;
        REQUIRE(index.build_from_file(file.path()));
        REQUIRE(index.get_layer_count() == static_cast<int>(r.starts.size()));
        for (size_t i = 0; i < r.starts.size(); ++i) {
            const auto e = index.get_entry(static_cast<int>(i));
            CHECK(e.start_x == Approx(r.starts[i].x));
            CHECK(e.start_y == Approx(r.starts[i].y));
            CHECK(e.start_z == Approx(r.starts[i].z));
        }
    }
}

TEST_CASE("GCodeLayerIndex - per-layer start_feature_type", "[gcode][layer_index][feature_type]") {
    // Streaming mode parses each layer with a fresh GCodeParser. Without a
    // recorded starting feature type, the prologue's ;TYPE: comment is
    // invisible to load_layer (it lives before layer 0's byte_offset),
    // so purge segments get tagged Unknown rather than Custom — and the
    // bbox filter that excludes Custom from auto-fit can't fire.
    //
    // The indexer must snapshot the last-seen ;TYPE: into each new layer
    // entry so load_layer can seed the parser.
    std::string gcode = R"(
;TYPE:Custom
G1 X10 Y10 Z0.2 F600
G1 X200 Y10 E5
;TYPE:Brim
G1 X20 Y20 Z0.4
G1 X50 Y50 E0.1
;TYPE:Outer wall
G1 X30 Y30 Z0.6
G1 X60 Y60 E0.2
)";

    TempGCodeFile file(gcode);
    GCodeLayerIndex index;
    REQUIRE(index.build_from_file(file.path()));
    REQUIRE(index.get_layer_count() == 3);

    REQUIRE(index.get_entry(0).start_feature_type == FeatureType::Custom);
    REQUIRE(index.get_entry(1).start_feature_type == FeatureType::Brim);
    REQUIRE(index.get_entry(2).start_feature_type == FeatureType::OuterWall);
}

TEST_CASE("GCodeLayerIndex - the prime tower stays out of the streaming fit bounds",
          "[gcode][layer_index][feature_type]") {
    // The second file's prime is an E-only move parked at the tower, typed as the part.
    const char* files[] = {
        ";TYPE:Outer wall\nG1 X10 Y10 Z0.2\nG1 X100 Y100 E5\n;TYPE:Prime tower\n"
        "G1 X100 Y100 E0.1\nG1 X250 Y250 E2\nG1 Z0.4\n;TYPE:Outer wall\nG1 X20 Y20 E0.2\n",
        ";TYPE:Outer wall\nG1 X10 Y10 Z0.2\nG1 X100 Y100 E5\n;TYPE:Prime tower\n"
        "G1 X250 Y250 E6\n;TYPE:Inner wall\nG1 E7 F2700\n",
    };
    for (const char* gcode : files) {
        INFO(gcode);
        TempGCodeFile file(gcode);
        GCodeLayerIndex index;
        REQUIRE(index.build_from_file(file.path()));
        CHECK(index.get_stats().max_x < 150.0f);
        CHECK(index.get_stats().max_y < 150.0f);
    }
}

TEST_CASE("GCodeLayerIndex - Invalid file", "[gcode][layer_index]") {
    TempGCodeFile empty("");
    for (const std::string& path : {std::string("/nonexistent/path/file.gcode"), empty.path()}) {
        CAPTURE(path);
        GCodeLayerIndex index;
        CHECK_FALSE(index.build_from_file(path));
        CHECK_FALSE(index.is_valid());
    }
}

TEST_CASE("GCodeLayerIndex - Filament color metadata", "[gcode][layer_index]") {
    // OrcaSlicer writes its config at the end of the file, past the header scan.
    std::string footer_only = "G1 Z0.2 F1000\n";
    for (int i = 0; i < 1100; ++i) {
        footer_only += "G1 X" + std::to_string(i) + " Y0 E0.1\n";
    }
    footer_only += "; extruder_colour = #AABBCC;#112233\n";

    struct Row {
        std::string gcode;
        std::vector<std::string> palette;
        int initial_tool; ///< -2: not checked
    };
    const Row rows[] = {
        {"; filament_colour = #26A69A\nG1 Z0.2\nG1 X10 Y10 E1\n", {"#26A69A"}, -2},
        {"; extruder_colour = #000000;#F3FDFD\nT1\nG1 Z0.2\nG1 X10 Y10 E1\n",
         {"#000000", "#F3FDFD"},
         1},
        {footer_only, {"#AABBCC", "#112233"}, -2},
    };
    for (const auto& r : rows) {
        CAPTURE(r.palette);
        TempGCodeFile file(r.gcode);
        GCodeLayerIndex index;
        REQUIRE(index.build_from_file(file.path()));
        const auto& s = index.get_stats();
        CHECK(s.filament_palette == r.palette);
        CHECK(s.filament_color == r.palette.front()); // the single color is palette[0]
        if (r.initial_tool != -2) {
            CHECK(s.initial_tool_index == r.initial_tool);
        }
    }
}

TEST_CASE("GCodeLayerIndex - prologue Z move before the first marker is not a layer",
          "[gcode][layer_index]") {
    // OrcaSlicer emits its START_PRINT prologue - including a tall Z clearance
    // move - before the first ;LAYER_CHANGE. use_layer_markers only latches on
    // that first marker, so until then the Z-change heuristic is live and
    // happily turns the prologue lift into layer 0.
    //
    // That gives a phantom layer, and stats_.min_z latches the prologue height above max_z,
    // so the AABB is empty and auto-fit falls back to scale 1 around the origin.
    std::string gcode = R"(
START_PRINT EXTRUDER_TEMP=220 BED_TEMP=55
G1 Z3 F600
G1 Z1 F600
;LAYER_CHANGE
;Z:0.2
G1 Z0.6 F30000
G1 Z0.2
G1 X10 Y10 E0.1
;LAYER_CHANGE
;Z:0.4
G1 Z0.8 F30000
G1 Z0.4
G1 X20 Y20 E0.2
;LAYER_CHANGE
;Z:0.6
G1 Z1.0 F30000
G1 Z0.6
G1 X30 Y30 E0.3
)";

    TempGCodeFile file(gcode);
    GCodeLayerIndex index;
    REQUIRE(index.build_from_file(file.path()));

    // The prologue lift must not become a layer.
    REQUIRE(index.get_layer_count() == 3);

    const auto& stats = index.get_stats();
    // Z bounds must stay orderable - an inverted pair silently disables
    // auto-fit for the whole model.
    REQUIRE(stats.min_z <= stats.max_z);
    // And must describe the model, not the prologue clearance height.
    REQUIRE(stats.min_z < 3.0f);
}

TEST_CASE("GCodeLayerIndex - Z stats stay ordered when layer Z decreases", "[gcode][layer_index]") {
    // Belt and braces for the pair above: whatever the detection mode decides
    // is a layer, min_z/max_z must bracket every layer Z seen rather than
    // recording "first" and "last".
    std::string gcode = R"(
;LAYER_CHANGE
G1 Z0.6 E0.1
G1 X10 E0.2
;LAYER_CHANGE
G1 Z0.4 E0.3
G1 X20 E0.4
;LAYER_CHANGE
G1 Z0.2 E0.5
G1 X30 E0.6
)";

    TempGCodeFile file(gcode);
    GCodeLayerIndex index;
    REQUIRE(index.build_from_file(file.path()));

    const auto& stats = index.get_stats();
    REQUIRE(stats.min_z <= stats.max_z);
    REQUIRE(stats.min_z == Approx(0.2f));
    REQUIRE(stats.max_z == Approx(0.6f));
}
