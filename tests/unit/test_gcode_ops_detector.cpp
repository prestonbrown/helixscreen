// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "gcode_ops_detector.h"

#include <set>
#include <string>

#include "../catch_amalgamated.hpp"

using namespace helix;
using namespace helix::gcode;

TEST_CASE("GCodeOpsDetector - which operations a file's lines ask for", "[gcode][ops][edge]") {
    using Op = OperationType;
    struct Row {
        std::string content;
        std::set<Op> found;
    };
    const Row rows[] = {
        {"G28\n", {Op::HOMING}},
        {"BED_MESH_CALIBRATE\n", {Op::BED_MESH}},
        {"   BED_MESH_CALIBRATE\n", {Op::BED_MESH}},
        {"BED_MESH_PROFILE LOAD=default\n", {Op::BED_MESH}},
        {"G29\n", {Op::BED_MESH}},
        {"QUAD_GANTRY_LEVEL\n", {Op::QGL}},
        {"Z_TILT_ADJUST\n", {Op::Z_TILT}},
        {"CLEAN_NOZZLE\n", {Op::NOZZLE_CLEAN}},
        {"NOZZLE_WIPE\n", {Op::NOZZLE_CLEAN}},
        {"HEAT_SOAK TEMP=50 DURATION=10\n", {Op::CHAMBER_SOAK}},
        {"PURGE_LINE\n", {Op::PURGE_LINE}},
        {"START_PRINT FORCE_LEVELING=1\n", {Op::BED_MESH}},
        {"start_print force_leveling=TRUE\n", {Op::BED_MESH}},
        {"START_PRINT FORCE_LEVELING=false\n", {}},
        {"START_PRINT FORCE_LEVELING=0\n", {}},
        {"START_PRINT FORCE_LEVELING=1 NOZZLE_CLEAN=true QGL=1 CHAMBER_SOAK=5\n",
         {Op::BED_MESH, Op::NOZZLE_CLEAN, Op::QGL, Op::CHAMBER_SOAK}},
        {"; BED_MESH_CALIBRATE\n", {}},
        {"", {}},
        {"   \n\t\n  \n", {}},
        {"G28\r\nBED_MESH_CALIBRATE\r\n", {Op::HOMING, Op::BED_MESH}},
        {"G28\n\rBED_MESH_CALIBRATE\r\nCLEAN_NOZZLE\n",
         {Op::HOMING, Op::BED_MESH, Op::NOZZLE_CLEAN}},
        {std::string(10000, 'X') + "\nG28\n", {Op::HOMING}},
    };
    GCodeOpsDetector detector;
    for (const auto& r : rows) {
        INFO("'" << r.content.substr(0, 60) << "'");
        const auto result = detector.scan_content(r.content);
        std::set<Op> found;
        for (const auto& op : result.operations) {
            found.insert(op.type);
        }
        CHECK(found == r.found);
    }

    // A stray control or null byte must not crash the scan.
    REQUIRE_NOTHROW(detector.scan_content(std::string("G28\n\x00\x01\xFF\n", 8)));
}

TEST_CASE("GCodeOpsDetector - an operation says how the file asks for it", "[gcode][ops]") {
    GCodeOpsDetector detector;
    const auto direct = detector.scan_content("G28\nBED_MESH_CALIBRATE\nG29\n");
    const auto ops = direct.get_operations(OperationType::BED_MESH);
    REQUIRE(ops.size() == 1); // the first one wins
    CHECK(ops[0].embedding == OperationEmbedding::DIRECT_COMMAND);
    CHECK(ops[0].line_number == 2);
    CHECK(ops[0].macro_name == "BED_MESH_CALIBRATE");

    const auto macro = detector.scan_content("CLEAN_NOZZLE\n");
    CHECK(macro.get_operation(OperationType::NOZZLE_CLEAN)->embedding ==
          OperationEmbedding::MACRO_CALL);

    const auto param = detector.scan_content("START_PRINT BED_TEMP=60 FORCE_LEVELING=true\n");
    const auto op = param.get_operation(OperationType::BED_MESH);
    REQUIRE(op.has_value());
    CHECK(op->embedding == OperationEmbedding::MACRO_PARAMETER);
    CHECK(op->macro_name == "START_PRINT");
    CHECK(op->param_name == "FORCE_LEVELING");
    CHECK(op->param_value == "true");
}

TEST_CASE("GCodeOpsDetector - START_PRINT temperature extraction", "[gcode][ops]") {
    struct Row {
        const char* line;
        int extruder, bed;
    };
    const Row rows[] = {
        {"START_PRINT EXTRUDER_TEMP=260 BED_TEMP=105\n", 260, 105},
        {"PRINT_START EXTRUDER=210 BED=60\n", 210, 60},
        {"START_PRINT FORCE_LEVELING=1\n", 0, 0}, // no temps: unknown
        {"START_PRINT EXTRUDER_TEMP=220.0 BED_TEMP=60.5\n", 220, 60},
        {"start_print extruder_temp=215 bed_temp=70\n", 215, 70},
        {"START_PRINT BED_TEMP=100 BED=60\n", 0, 100},
    };
    GCodeOpsDetector detector;
    for (const auto& r : rows) {
        INFO(r.line);
        const auto result = detector.scan_content(r.line);
        REQUIRE(result.print_start.found);
        CHECK(result.print_start.extruder_temp == r.extruder);
        CHECK(result.print_start.bed_temp == r.bed);
    }
    CHECK(detector.scan_content("START_PRINT BED=60\n").print_start.macro_name == "START_PRINT");
}

TEST_CASE("GCodeOpsDetector - Scanning limits", "[gcode][ops]") {
    DetectionConfig limited;
    limited.max_scan_lines = 10;
    limited.stop_at_first_extrusion = true;
    DetectionConfig layered;
    layered.stop_at_layer_marker = true;
    std::string long_preamble;
    for (int i = 0; i < 20; i++) {
        long_preamble += "; comment line\n";
    }

    struct Row {
        DetectionConfig config;
        std::string content;
        bool reached_limit;
    };
    const Row rows[] = {
        {limited, "G28\nG1 X10 Y10 Z0.2 E0.5\nBED_MESH_CALIBRATE\n", false},
        {layered, "G28\n;LAYER_CHANGE\nBED_MESH_CALIBRATE\n", false},
        {limited, long_preamble + "BED_MESH_CALIBRATE\n", true},
    };
    for (const auto& r : rows) {
        INFO(r.content);
        const auto result = GCodeOpsDetector(r.config).scan_content(r.content);
        CHECK_FALSE(result.has_operation(OperationType::BED_MESH));
        if (r.reached_limit) {
            CHECK(result.reached_limit);
        }
    }
}

// Commands the printer treats as an emergency stop

TEST_CASE("GCodeOpsDetector - command_word", "[gcode][ops][printer_stop]") {
    CHECK(GCodeOpsDetector::command_word("M729") == "M729");
    CHECK(GCodeOpsDetector::command_word("  m729 S1") == "m729");
    CHECK(GCodeOpsDetector::command_word("M729;trailing") == "M729");
    CHECK(GCodeOpsDetector::command_word("M729\r") == "M729");
    CHECK(GCodeOpsDetector::command_word("G1 X1 ; M729") == "G1");
    CHECK(GCodeOpsDetector::command_word("; M729").empty());
    CHECK(GCodeOpsDetector::command_word("   ").empty());
    CHECK(GCodeOpsDetector::command_word("").empty());
}

TEST_CASE("GCodeOpsDetector - first line calling a named command", "[gcode][ops][printer_stop]") {
    const std::set<std::string> stops = {"M729", "M8213"};

    SECTION("an uncommented call matches whatever its case and arguments") {
        const auto hit = GCodeOpsDetector::find_first_command(
            "G28\n; M729\nG1 X1 ; M729\nM7290\nm729 S1\nM8213\n", stops);
        REQUIRE(hit.has_value());
        CHECK(hit->command == "m729");
        CHECK(hit->line_number == 5);
    }

    SECTION("a comment, a later token and a longer word are not calls") {
        CHECK_FALSE(GCodeOpsDetector::find_first_command("; M729\nG1 X1 ; M729\nM7290\n", stops)
                        .has_value());
    }

    SECTION("a call on the last line with no newline is found") {
        const auto hit = GCodeOpsDetector::find_first_command("G28\nM8213", stops);
        REQUIRE(hit.has_value());
        CHECK(hit->command == "M8213");
        CHECK(hit->line_number == 2);
    }

    SECTION("no commands named, nothing found") {
        CHECK_FALSE(GCodeOpsDetector::find_first_command("M729\n", {}).has_value());
    }
}

TEST_CASE("GCodeOpsDetector - every line's operation command is recorded", "[gcode][ops]") {
    const auto result =
        GCodeOpsDetector().scan_content("BED_MESH_CLEAR\n"
                                        "bed_mesh_profile load=default\n"
                                        "  BED_MESH_CALIBRATE_START_PRINT BED_TEMP=60\n"
                                        "START_PRINT FORCE_LEVELING=true\n"
                                        "G1 X10 E5\n"
                                        "BED_MESH_CALIBRATE\n");

    // The first line of the type is the operation; the rest are commands.
    REQUIRE(result.get_operations(OperationType::BED_MESH).size() == 1);
    CHECK(result.operation_commands ==
          std::set<std::pair<OperationType, std::string>>{
              {OperationType::BED_MESH, "BED_MESH_CLEAR"},
              {OperationType::BED_MESH, "BED_MESH_PROFILE"},
              {OperationType::BED_MESH, "BED_MESH_CALIBRATE_START_PRINT"}});
}

TEST_CASE("GCodeOpsDetector: a parameter of the print start call",
          "[gcode][ops][material_zoffset]") {
    using helix::gcode::print_start_param;
    using Material = std::optional<std::string>;
    CHECK(print_start_param("G21\nSTART_PRINT BED_TEMP=100 MATERIAL=\"ASA\"\nT2\n", "MATERIAL") ==
          Material("ASA"));
    CHECK(print_start_param("PRINT_START MATERIAL=PETG-CF BED=80\r\n", "MATERIAL") ==
          Material("PETG-CF"));
    CHECK(print_start_param("PRINT_START BED=80 MATERIAL=PETG\r\n", "MATERIAL") ==
          Material("PETG"));
    // The call passes no material: the macro applies DEFAULT.
    CHECK(print_start_param("START_PRINT EXTRUDER_TEMP=220 BED_TEMP=60\n", "MATERIAL") ==
          Material(""));
    CHECK(print_start_param("G28\nM109 S220\n", "MATERIAL") == std::nullopt);

    // Only the command itself is the call, in any case, never the macro's name elsewhere.
    CHECK(
        print_start_param("SET_GCODE_VARIABLE MACRO=_START_PRINT_VARS VARIABLE=heat_soak VALUE=5\n"
                          "  ; START_PRINT MATERIAL=PLA\n"
                          "M117 PRINT_START\n"
                          "  start_print BED_TEMP=80 MATERIAL=PETG ; MATERIAL=PLA\n",
                          "MATERIAL") == Material("PETG"));
    CHECK(print_start_param("START_PRINT BED_TEMP=80 ; MATERIAL=PLA\n", "MATERIAL") ==
          Material(""));

    // Thumbnails ahead of the call, longer than a scan's default window.
    std::string head;
    for (int i = 0; i < 1500; ++i) {
        head += "; " + std::string(76, 'A') + "\n";
    }
    CHECK(print_start_param(head + "START_PRINT MATERIAL=ABS\n", "MATERIAL") == Material("ABS"));
}
