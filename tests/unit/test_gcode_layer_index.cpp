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
