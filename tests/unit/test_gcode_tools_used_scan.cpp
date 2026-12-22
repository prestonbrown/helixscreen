// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "gcode_parser.h"
#include "test_helpers/unique_temp_dir.h"

#include <cstdio>
#include <fstream>
#include <set>
#include <string>

#include "../catch_amalgamated.hpp"

using helix::gcode::scan_tools_used_from_content;
using helix::gcode::scan_tools_used_from_file;

// The pre-flight tool scan for builds where the visual parser does not run.
TEST_CASE("scan_tools_used reads the whole body, from text and from a file",
          "[gcode][tools_used]") {
    std::string deep = "; HEADER\nT0\nG1 X10 Y10 Z0.2 E5.0\n";
    for (int i = 0; i < 2000; ++i) {
        deep += "G1 X" + std::to_string(i % 50) + " E0.05\n";
    }
    deep += "T3\nG1 X5 Y5 E0.05\nT1\n"; // past the first extrusion

    struct Row {
        std::string gcode;
        std::set<int> tools;
    };
    const Row rows[] = {
        {"G28\nG1 X10 Y10 E1.0\n", {}},
        {"G28\nT0\nG1 X10 E1\n", {0}},
        {"T0\nG1 X1 E1\nT2\nT0\nT1\n", {0, 1, 2}},
        {deep, {0, 1, 3}},
        {"; T5 this is a comment about tool 5\n", {}},
        {"G1 X1 E1 ; switch to T7 next\n", {}},
        {"T2 ; change to tool 2\n", {2}},
        {"   T4   \n", {4}},
        {"T0 P1 S210\n", {0}}, // Klipper runs it as T0
        {"TURN_ON_HEATERS\nTOOL_PARK\nT\n", {}},
        {"T0\nT12\nT3\n", {0, 3, 12}},
        {"T0\r\nG1 X1 E1\r\nT1\r\n", {0, 1}},
    };
    const std::string path = helix::test::unique_temp_file("helix_tools_used", "gcode");
    for (const auto& r : rows) {
        CAPTURE(r.gcode.substr(0, 60));
        CHECK(scan_tools_used_from_content(r.gcode) == r.tools);
        std::ofstream(path) << r.gcode;
        CHECK(scan_tools_used_from_file(path) == r.tools);
    }
    std::remove(path.c_str());
    CHECK(scan_tools_used_from_file(path).empty()); // missing file
}

TEST_CASE("scan_tools_used stops early only when the stop set is complete", "[gcode][tools_used]") {
    std::string late = "T0\nG1 X1 E1\n";
    for (int i = 0; i < 20000; ++i) {
        late += "G1 X1 E0.1\n";
    }
    const std::set<int> only_t0 = scan_tools_used_from_content(late, {0, 1});
    CHECK(only_t0 == std::set<int>{0}); // unreachable stop set: the whole body is read
    late += "T1\n";
    CHECK(scan_tools_used_from_content(late, {0, 1}) == std::set<int>{0, 1});
    CHECK(scan_tools_used_from_content(late, {}) == std::set<int>{0, 1});
}
