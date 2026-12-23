// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "app_globals.h"
#include "gcode_file_modifier.h"
#include "gcode_ops_detector.h"

#include <filesystem>
#include <fstream>
#include <unistd.h>

#include "../catch_amalgamated.hpp"

using namespace helix::gcode;

TEST_CASE("GCodeFileModifier - disable_operation switches a macro parameter off",
          "[gcode][modifier]") {
    struct Row {
        const char* content;
        const char* disabled;
    };
    const Row rows[] = {
        {"START_PRINT EXTRUDER_TEMP=220 FORCE_LEVELING=true\nG1 X0\n",
         "START_PRINT EXTRUDER_TEMP=220 FORCE_LEVELING=FALSE"},
        {"START_PRINT FORCE_LEVELING=1\n", "START_PRINT FORCE_LEVELING=0"},
    };
    for (const auto& r : rows) {
        INFO(r.content);
        GCodeFileModifier modifier;
        const auto op =
            GCodeOpsDetector{}.scan_content(r.content).get_operation(OperationType::BED_MESH);
        REQUIRE(op.has_value());
        REQUIRE(op->embedding == OperationEmbedding::MACRO_PARAMETER);
        REQUIRE(modifier.disable_operation(*op));
        CHECK(modifier.apply_to_content(r.content).find(r.disabled) != std::string::npos);
    }
}

TEST_CASE("GCodeFileModifier - Edge cases", "[gcode][modifier][edge]") {
    struct Row {
        const char* content;
        int comment_line; ///< -1: no modification
        const char* result;
    };
    const Row rows[] = {
        {"", -1, ""},
        {"G28\nBED_MESH_CALIBRATE\n", -1, "G28\nBED_MESH_CALIBRATE\n"},
        {"G28\nG1 X0\n", 100, "G28\nG1 X0"}, // past the end
        {"G28\n", 0, "G28"},                 // lines are 1-indexed
        {"G28\nBED_MESH\nG1\n", 2, "G28\n; BED_MESH\nG1"},
    };
    for (const auto& r : rows) {
        INFO(r.content << " line " << r.comment_line);
        GCodeFileModifier modifier;
        if (r.comment_line >= 0) {
            modifier.add_modification(Modification::comment_out(r.comment_line));
        }
        const std::string result = modifier.apply_to_content(r.content);
        CHECK(result == r.result);
    }
}

TEST_CASE("GCodeFileModifier - no modifications copies the file byte for byte",
          "[gcode][modifier][streaming]") {
    // The copy ends with a newline exactly when the source does: Klipper never runs an
    // unterminated final line.
    const std::string path = "/tmp/helix_copy_test_" + std::to_string(getpid()) + ".gcode";
    for (const bool streaming : {false, true}) {
        for (const std::string source :
             {"G28\nG1 X0 Y0\nM104 S200\n", "G28\nG1 X0 Y0\nM104 S200"}) {
            CAPTURE(streaming, source);
            std::ofstream(path) << source;
            GCodeFileModifier modifier;
            const auto result = streaming ? modifier.apply_streaming(path) : modifier.apply(path);
            REQUIRE(result.success);
            CHECK(result.error_message.empty());
            CHECK(result.lines_modified + result.lines_added + result.lines_removed == 0);
            REQUIRE(result.modified_path != path);
            std::ifstream in(result.modified_path);
            CHECK(std::string((std::istreambuf_iterator<char>(in)),
                              std::istreambuf_iterator<char>()) == source);
            std::filesystem::remove(result.modified_path);
        }
    }
    std::filesystem::remove(path);
}

// PrintStartCallInfo Tests

TEST_CASE("PrintStartCallInfo - with_skip_params", "[gcode][detector][print_start]") {
    using Params = std::vector<std::pair<std::string, std::string>>;
    struct Row {
        bool found;
        const char* line;
        Params params;
        const char* result;
    };
    const Row rows[] = {
        {true,
         "PRINT_START EXTRUDER=210 BED=60",
         {{"SKIP_BED_MESH", "1"}},
         "PRINT_START EXTRUDER=210 BED=60 SKIP_BED_MESH=1"},
        {true,
         "START_PRINT TEMP=200",
         {{"SKIP_MESH", "1"}, {"SKIP_QGL", "1"}},
         "START_PRINT TEMP=200 SKIP_MESH=1 SKIP_QGL=1"},
        {true,
         "PRINT_START EXTRUDER=210  \n",
         {{"SKIP_MESH", "1"}},
         "PRINT_START EXTRUDER=210 SKIP_MESH=1"},
        {false, "G28", {{"SKIP_MESH", "1"}}, "G28"},
        {true, "PRINT_START EXTRUDER=210", {}, "PRINT_START EXTRUDER=210"},
        {true, "", {{"SKIP_MESH", "1"}}, " SKIP_MESH=1"},
        {true, "   \n", {{"SKIP_MESH", "1"}}, " SKIP_MESH=1"},
        // Names that could break or comment out the line are dropped.
        {true,
         "PRINT_START",
         {{"SKIP MESH", "1"}, {"SKIP;MESH", "1"}, {"SKIP\nMESH", "1"}, {"", "1"}},
         "PRINT_START"},
        {true,
         "PRINT_START",
         {{"SKIP123", "1"}, {"skip_lower", "0"}},
         "PRINT_START SKIP123=1 skip_lower=0"},
    };
    for (const auto& r : rows) {
        INFO(r.result);
        PrintStartCallInfo info;
        info.found = r.found;
        info.macro_name = "PRINT_START";
        info.raw_line = r.line;
        CHECK(info.with_skip_params(r.params) == r.result);
    }
}

// GCodeFileModifier - PRINT_START Skip Params

// A scan of other G-code
