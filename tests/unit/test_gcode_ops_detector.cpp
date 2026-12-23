// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "gcode_ops_detector.h"

#include <set>
#include <string>

#include "../catch_amalgamated.hpp"

using namespace helix;
using namespace helix::gcode;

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

// Commands the printer treats as an emergency stop
