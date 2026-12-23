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

TEST_CASE("GCodeFileModifier - File operations", "[gcode][modifier][file]") {
    GCodeFileModifier modifier;

    SECTION("Generate temp path") {
        std::string path = GCodeFileModifier::generate_temp_path("/path/to/3DBenchy.gcode");

        REQUIRE(path.find(get_helix_cache_dir("gcode_mod") + "/mod_") != std::string::npos);
        REQUIRE(path.find("3DBenchy.gcode") != std::string::npos);
    }

    SECTION("Apply to non-existent file returns error") {
        auto result = modifier.apply("/nonexistent/path/file.gcode");

        REQUIRE_FALSE(result.success);
        REQUIRE_FALSE(result.error_message.empty());
    }

    SECTION("Apply to real temp file") {
        // Create temp input file
        std::string input_path = "/tmp/test_modifier_input_" + std::to_string(getpid()) + ".gcode";
        {
            std::ofstream out(input_path);
            out << "G28\nBED_MESH_CALIBRATE\nG1 X0 Y0\n";
        }

        modifier.add_modification(Modification::comment_out(2, "Test"));
        auto result = modifier.apply(input_path);

        REQUIRE(result.success);
        REQUIRE_FALSE(result.modified_path.empty());
        REQUIRE(result.lines_modified == 1);

        // Verify output file content
        std::ifstream in(result.modified_path);
        std::string content((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        REQUIRE(content.find("; BED_MESH_CALIBRATE") != std::string::npos);

        // Cleanup
        std::remove(input_path.c_str());
        std::remove(result.modified_path.c_str());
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

TEST_CASE("GCodeFileModifier - Streaming replace on the last line",
          "[gcode][modifier][streaming]") {
    // Streaming emits the separating newline BEFORE each line rather than after
    // it, so the final line is the one place that bookkeeping can drop a
    // separator or emit a spare one. The output ends with a newline exactly
    // when the source does: Klipper never runs an unterminated final line.
    auto run = [](const std::string& source, const std::string& replacement) {
        GCodeFileModifier modifier;
        std::string test_path =
            "/tmp/helix_stream_test_last_" + std::to_string(getpid()) + ".gcode";
        {
            std::ofstream out(test_path);
            out << source;
        }

        modifier.add_modification(Modification::replace(3, replacement, "Replaced"));
        auto result = modifier.apply_streaming(test_path);

        std::string content;
        {
            std::ifstream in(result.modified_path);
            content.assign((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        }

        std::filesystem::remove(test_path);
        std::filesystem::remove(result.modified_path);
        return std::make_tuple(result.success, result.lines_modified, content);
    };

    SECTION("source ends with a newline") {
        auto [ok, modified, content] = run("L1\nL2\nOLD_LAST\n", "NEW_LAST");
        REQUIRE(ok);
        REQUIRE(modified == 1);
        REQUIRE(content == "L1\nL2\nNEW_LAST\n");
    }

    SECTION("source has no trailing newline") {
        auto [ok, modified, content] = run("L1\nL2\nOLD_LAST", "NEW_LAST");
        REQUIRE(ok);
        REQUIRE(modified == 1);
        REQUIRE(content == "L1\nL2\nNEW_LAST");
    }

    SECTION("multi-line replacement of the last line") {
        auto [ok, modified, content] = run("L1\nL2\nOLD_LAST\n", "NEW_A\nNEW_B");
        REQUIRE(ok);
        REQUIRE(modified == 1);
        REQUIRE(content == "L1\nL2\nNEW_A\nNEW_B\n");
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

TEST_CASE("GCodeFileModifier - add_print_start_skip_params", "[gcode][modifier][print_start]") {
    GCodeOpsDetector detector;
    GCodeFileModifier modifier;

    SECTION("Adds skip params to PRINT_START call") {
        std::string content = "G28\nPRINT_START EXTRUDER=210 BED=60\nG1 X0 Y0\n";
        auto scan = detector.scan_content(content);

        std::vector<std::pair<std::string, std::string>> skip_params = {{"SKIP_BED_MESH", "1"}};

        bool added = modifier.add_print_start_skip_params(scan, skip_params);
        REQUIRE(added);

        std::string result = modifier.apply_to_content(content);
        REQUIRE(result.find("PRINT_START EXTRUDER=210 BED=60 SKIP_BED_MESH=1") !=
                std::string::npos);
    }

    SECTION("Adds multiple skip params") {
        std::string content = "; Start\nPRINT_START BED=55\nG1 X10\n";
        auto scan = detector.scan_content(content);

        std::vector<std::pair<std::string, std::string>> skip_params = {{"SKIP_MESH", "1"},
                                                                        {"SKIP_QGL", "1"}};

        bool added = modifier.add_print_start_skip_params(scan, skip_params);
        REQUIRE(added);

        std::string result = modifier.apply_to_content(content);
        REQUIRE(result.find("SKIP_MESH=1") != std::string::npos);
        REQUIRE(result.find("SKIP_QGL=1") != std::string::npos);
    }

    SECTION("Returns false when PRINT_START not found") {
        std::string content = "G28\nG1 X0 Y0\nM104 S200\n";
        auto scan = detector.scan_content(content);

        std::vector<std::pair<std::string, std::string>> skip_params = {{"SKIP_BED_MESH", "1"}};

        bool added = modifier.add_print_start_skip_params(scan, skip_params);
        REQUIRE_FALSE(added);
    }

    SECTION("Returns false with empty skip params") {
        std::string content = "PRINT_START EXTRUDER=200\n";
        auto scan = detector.scan_content(content);

        std::vector<std::pair<std::string, std::string>> skip_params;

        bool added = modifier.add_print_start_skip_params(scan, skip_params);
        REQUIRE_FALSE(added);
    }

    SECTION("Works with START_PRINT variant") {
        std::string content = "G28\nSTART_PRINT TEMP=215\nG1 Z0.2\n";
        auto scan = detector.scan_content(content);

        std::vector<std::pair<std::string, std::string>> skip_params = {{"SKIP_CLEAN", "1"}};

        bool added = modifier.add_print_start_skip_params(scan, skip_params);
        REQUIRE(added);

        std::string result = modifier.apply_to_content(content);
        REQUIRE(result.find("START_PRINT TEMP=215 SKIP_CLEAN=1") != std::string::npos);
    }
}

// A scan of other G-code

TEST_CASE("GCodeFileModifier - a line that is not the scanned one is refused",
          "[gcode][modifier][stale_scan]") {
    const std::string path = "/tmp/helix_stale_scan_" + std::to_string(getpid()) + ".gcode";
    {
        std::ofstream out(path);
        out << "G28\nPRINT_START BED=60\nBED_MESH_CALIBRATE\nG1 X0 Y0\n";
    }

    auto rewrite = [&](bool streaming, Modification mod) {
        GCodeFileModifier modifier;
        modifier.add_modification(std::move(mod));
        return streaming ? modifier.apply_streaming(path) : modifier.apply(path);
    };

    for (const bool streaming : {false, true}) {
        CAPTURE(streaming);

        SECTION(std::string("comment out, ") + (streaming ? "streaming" : "buffered")) {
            const auto stale =
                rewrite(streaming, Modification::comment_out(3).expecting("CLEAN_NOZZLE"));
            REQUIRE_FALSE(stale.success);
            REQUIRE(stale.error_message.find("line 3") != std::string::npos);
            REQUIRE((stale.modified_path.empty() || !std::filesystem::exists(stale.modified_path)));

            const auto fresh =
                rewrite(streaming, Modification::comment_out(3).expecting("BED_MESH_CALIBRATE\r"));
            REQUIRE(fresh.success);
            std::ifstream in(fresh.modified_path);
            const std::string content((std::istreambuf_iterator<char>(in)),
                                      std::istreambuf_iterator<char>());
            REQUIRE(content.find("; BED_MESH_CALIBRATE") != std::string::npos);
            std::filesystem::remove(fresh.modified_path);
        }

        SECTION(std::string("replace, ") + (streaming ? "streaming" : "buffered")) {
            const auto stale =
                rewrite(streaming, Modification::replace(2, "PRINT_START BED=60 SKIP_MESH=1")
                                       .expecting("PRINT_START BED=110"));
            REQUIRE_FALSE(stale.success);
            REQUIRE((stale.modified_path.empty() || !std::filesystem::exists(stale.modified_path)));
        }
    }

    SECTION("disable_operation checks the operation's own line") {
        DetectedOperation op;
        op.type = OperationType::BED_MESH;
        op.embedding = OperationEmbedding::DIRECT_COMMAND;
        op.line_number = 3;
        op.raw_line = "BED_MESH_CALIBRATE ADAPTIVE=1";
        GCodeFileModifier modifier;
        REQUIRE(modifier.disable_operation(op));
        REQUIRE_FALSE(modifier.apply(path).success);
    }

    SECTION("a macro parameter is switched off only on the scanned call") {
        // A scan of other G-code whose START_PRINT, on this file's line 2,
        // asks for leveling.
        const auto scan = GCodeOpsDetector{}.scan_content(
            "G28\nSTART_PRINT BED=110 FORCE_LEVELING=true\nG1 X0 Y0\n");
        const auto op = scan.get_operation(OperationType::BED_MESH);
        REQUIRE(op.has_value());
        REQUIRE(op->embedding == OperationEmbedding::MACRO_PARAMETER);
        REQUIRE(op->line_number == 2);
        GCodeFileModifier modifier;
        REQUIRE(modifier.disable_operation(*op));
        REQUIRE_FALSE(modifier.apply(path).success);
    }

    SECTION("the START_PRINT rewrite checks the scanned call") {
        // A scan of other G-code whose START_PRINT sits on this file's line 2.
        const auto scan = GCodeOpsDetector{}.scan_content("G28\nPRINT_START BED=110\nG1 X0 Y0\n");
        REQUIRE(scan.print_start.line_number == 2);
        GCodeFileModifier modifier;
        REQUIRE(modifier.add_print_start_skip_params(scan, {{"SKIP_BED_MESH", "1"}}));
        REQUIRE_FALSE(modifier.apply(path).success);
    }

    std::filesystem::remove(path);
}
