// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#include "core/file_io.h"
#include "gcode_tool_remapper.h"
#include "test_helpers/unique_temp_dir.h"

#include <cctype>
#include <filesystem>
#include <fstream>
#include <map>
#include <optional>
#include <sstream>
#include <vector>

#include "../catch_amalgamated.hpp"

namespace {
// Runs `in_text` through apply_to_file() via real files, and checks the
// whole-content form gives the same bytes.
std::string stream_remap(const std::string& in_text, const std::map<int, int>& remap,
                         size_t* changed_out = nullptr) {
    const std::string in_path = helix::test::unique_temp_file("helix_remap_in", "gcode");
    const std::string out_path = helix::test::unique_temp_file("helix_remap_out", "gcode");
    REQUIRE(helix::text_io::write_file(in_path, in_text));
    std::optional<size_t> changed =
        helix::GcodeToolRemapper::apply_to_file(in_path, out_path, remap);
    std::string out = helix::text_io::read_file(out_path).value_or("<unreadable>");
    std::error_code ec;
    std::filesystem::remove(in_path, ec);
    std::filesystem::remove(out_path, ec);
    REQUIRE(changed.has_value());
    if (changed_out != nullptr) {
        *changed_out = *changed;
    }
    CHECK(helix::GcodeToolRemapper::apply_to_string(in_text, remap) == out);
    return out;
}
} // namespace

TEST_CASE("remap is collision-safe for a swap", "[remap][gcode]") {
    // each line mapped from its ORIGINAL index in a single pass: 1<->2 swap must not chain
    std::string in = "T1\nT2\nSM_PRINT_AUTO_FEED EXTRUDER=1\nSM_PRINT_AUTO_FEED EXTRUDER=2\n";
    std::map<int, int> remap = {{1, 2}, {2, 1}};
    std::string out = helix::GcodeToolRemapper::apply_to_string(in, remap);
    CHECK(out == "T2\nT1\nSM_PRINT_AUTO_FEED EXTRUDER=2\nSM_PRINT_AUTO_FEED EXTRUDER=1\n");
}

TEST_CASE("file rewrite reports failure instead of a partial file", "[remap][gcode][stream]") {
    std::map<int, int> remap = {{1, 2}};
    const std::string missing_dir = helix::test::unique_temp_dir("helix_remap_nodir");
    CHECK_FALSE(helix::GcodeToolRemapper::apply_to_file(missing_dir + "/in.gcode",
                                                        missing_dir + "/out.gcode", remap)
                    .has_value());

    const std::string in_path = helix::test::unique_temp_file("helix_remap_in", "gcode");
    REQUIRE(helix::text_io::write_file(in_path, "T1\n"));
    CHECK_FALSE(helix::GcodeToolRemapper::apply_to_file(in_path, missing_dir + "/out.gcode", remap)
                    .has_value());
    std::error_code ec;
    std::filesystem::remove(in_path, ec);
}

TEST_CASE("multi-digit tool numbers are remapped, not truncated", "[remap][gcode][stream]") {
    std::map<int, int> remap = {{10, 3}, {2, 11}};
    CHECK(stream_remap("T10\nT2\nT1\n", remap) == "T3\nT11\nT1\n");
    // T1 is a different tool from T10 and must not be caught by a prefix match.
    CHECK(stream_remap("M109 S220 T10\n", remap) == "M109 S220 T3\n");
}

TEST_CASE("a tool change the preview counts is a tool change the remapper rewrites",
          "[remap][gcode][stream]") {
    std::map<int, int> remap = {{1, 2}};
    CHECK(stream_remap("T1 ; tool change\n", remap) == "T2 ; tool change\n");
    CHECK(stream_remap("  T1\n", remap) == "  T2\n");
    CHECK(stream_remap("\tT1;next\r\n", remap) == "\tT2;next\r\n");
}

TEST_CASE("a tool change's macro parameters survive the rewrite byte for byte",
          "[remap][gcode][stream][1848]") {
    std::map<int, int> remap = {{0, 2}};
    CHECK(stream_remap("T0 PURGE_LENGTH=121.399 NEW_EXTRUDER_TEMP=222\n", remap) ==
          "T2 PURGE_LENGTH=121.399 NEW_EXTRUDER_TEMP=222\n");
    CHECK(stream_remap("  T0\tPURGE_LENGTH=0 ; change\r\n", remap) ==
          "  T2\tPURGE_LENGTH=0 ; change\r\n");
    // Klipper runs it as T0 whatever follows, so it is rewritten too.
    CHECK(stream_remap("T0 PURGE_LENGTH=1 X1\n", remap) == "T2 PURGE_LENGTH=1 X1\n");
    CHECK(stream_remap("t0\n", remap) == "t2\n");
    // Klipper splits at letters, so "T0X" runs as T0 too.
    CHECK(stream_remap("T0X\n", remap) == "T2X\n");
}

namespace {

// INITIAL_TOOL: the one start-macro parameter whose meaning is fixed by the
// slicer's own placeholder name, so it is rewritten like a T line.

// The line and the body a MedusaHC user sliced: tool 0 only, remapped to tool 1.
static const char* const kOrcaToolchangerStart =
    "PRINT_START INITIAL_TOOL=0 INITIAL_TEMP=230 EXTRUDER_TEMP=150 EXTRUDER1_TEMP=0 "
    "EXTRUDER2_TEMP=0 EXTRUDER3_TEMP=0 EXTRUDER4_TEMP=0 EXTRUDER5_TEMP=0 BED_TEMP=60";

} // namespace

TEST_CASE("unremapped_tool_params names what the rewrite leaves on a line", "[remap][gcode]") {
    using helix::GcodeToolRemapper;
    using V = std::vector<std::string>;

    CHECK(GcodeToolRemapper::unremapped_tool_params(kOrcaToolchangerStart) ==
          V{"EXTRUDER_TEMP", "EXTRUDER1_TEMP", "EXTRUDER2_TEMP", "EXTRUDER3_TEMP", "EXTRUDER4_TEMP",
            "EXTRUDER5_TEMP"});

    CHECK(GcodeToolRemapper::unremapped_tool_params("PRINT_START BED_TEMP=60 CHAMBER=40").empty());
    CHECK(GcodeToolRemapper::unremapped_tool_params("PRINT_START INITIAL_TOOL=0").empty());
    CHECK(GcodeToolRemapper::unremapped_tool_params("PRINT_START T0_TEMP=220 T1=0 TX=4") ==
          V{"T0_TEMP", "T1"});
    // TOOL= is rewritten, so it is not reported; keys that merely contain TOOL are.
    CHECK(GcodeToolRemapper::unremapped_tool_params("START_PRINT tool=2 Extruder=210") ==
          V{"Extruder"});
    CHECK(GcodeToolRemapper::unremapped_tool_params("START_PRINT TOOL_TEMP=220 TOOLS=3 XTOOL=1") ==
          V{"TOOL_TEMP", "TOOLS", "XTOOL"});
    // A bare T= names a tool (MedusaHC's own SET/MHC_SET take it) and is not rewritten.
    CHECK(GcodeToolRemapper::unremapped_tool_params("MHC_SET T=1 BED=60") == V{"T"});
    // A rewritten key whose value is a tool NAME is left by the rewrite, so it is reported.
    CHECK(GcodeToolRemapper::unremapped_tool_params("PRINT_START TOOL=T0 INITIAL_TOOL=0") ==
          V{"TOOL"});
    CHECK(GcodeToolRemapper::unremapped_tool_params("PRINT_START initial_tool=T1") ==
          V{"initial_tool"});
    // Nothing after a comment, and a bare word is not a parameter.
    CHECK(GcodeToolRemapper::unremapped_tool_params("PRINT_START BED=60 ; EXTRUDER_TEMP=200")
              .empty());
    CHECK(GcodeToolRemapper::unremapped_tool_params("EXTRUDER_TEMP").empty());
}
