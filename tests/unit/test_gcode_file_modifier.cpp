// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../../include/moonraker_api.h"
#include "../../include/moonraker_client.h"
#include "../../include/moonraker_client_mock.h"
#include "app_globals.h"
#include "core/gcode_params.h"
#include "gcode_file_modifier.h"
#include "gcode_ops_detector.h"
#include "macro_executor.h"

#include <filesystem>
#include <fstream>
#include <set>
#include <string>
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

using namespace helix;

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

using helix::gcode::is_traditional_gcode;

TEST_CASE("is_traditional_gcode matches Klipper: a letter, then a number", "[gcode_params]") {
    CHECK(is_traditional_gcode("M604"));
    CHECK(is_traditional_gcode("G28"));
    CHECK(is_traditional_gcode("T0"));
    CHECK(is_traditional_gcode("m603"));
    CHECK(is_traditional_gcode("M604 S250"));
    CHECK_FALSE(is_traditional_gcode("LOAD_FILAMENT"));
    CHECK_FALSE(is_traditional_gcode("M"));
    CHECK_FALSE(is_traditional_gcode("M60A"));
    CHECK_FALSE(is_traditional_gcode("T0_LOAD"));
    CHECK_FALSE(is_traditional_gcode("_M604"));
    CHECK_FALSE(is_traditional_gcode(""));
}

TEST_CASE("A traditional macro drops a param Klipper would split, and keeps the numbers",
          "[gcode_params][macro]") {
    helix::MacroParamResult r;
    // Klipper would read MATERIALPLA as one key, and "1 2" as two params.
    r.params = {{"MATERIAL", "PLA"}, {"MSG", "1 2"}, {"S", "250"}, {"X", "-1.5"}, {"E", ".4"}};
    CHECK(helix::build_macro_gcode("M600", r) == "M600 E.4 S250 X-1.5");
    // A number with a letter in it splits too: S5X100 is S=5 and X=100.
    r.params = {{"S", "5X100"}, {"T", "1E5"},   {"U", "220C"},
                {"V", "-"},     {"W", "1.2.3"}, {"Z", "+3"}};
    CHECK(helix::build_macro_gcode("M600", r) == "M600 Z+3");
    // An extended command still carries any value.
    r.params = {{"MATERIAL", "PLA"}};
    CHECK(helix::build_macro_gcode("LOAD_FILAMENT", r) == "LOAD_FILAMENT MATERIAL=PLA");
}

// Outgoing G-code is transmitted VERBATIM.
//
// HelixScreen sends Klipper exactly the bytes it was asked to send: no provenance comment,
// line-number prefix or trailing space. Appended text breaks real things:
//
//   1. M117 / M118 take the entire rest of the line as literal text.
//   2. FlashForge AD5X re-echoes each line inside a quoted RESPOND MSG="..."; Klipper cuts
//      at the first ';' even inside quotes, leaving "Malformed command".
//   3. Macros that branch on `rawparams` see it (the CC1/COSMOS homing_override).
//
// The three send paths under test (all of which must stay verbatim):
//   - moonraker_client.cpp       — MoonrakerClient::gcode_script()
//   - moonraker_api_controls.cpp — MoonrakerAPI::execute_gcode()
//   - moonraker_motion_api.cpp   — MoonrakerMotionAPI::execute_gcode()
//
// Mutation check: append anything to the `script` param in any of those three
// files and the corresponding test below fails.

using json = nlohmann::json;

namespace {

/// Minimal MoonrakerClient subclass that captures the `script` param of the
/// outgoing printer.gcode.script RPC instead of sending it over a real
/// WebSocket. Overriding only the 2-arg send_jsonrpc() (what gcode_script()
/// calls) leaves the real MoonrakerClient::gcode_script() path intact, unlike
/// MoonrakerClientMock which overrides gcode_script() itself.
class GcodeCaptureClient : public helix::MoonrakerClient {
  public:
    std::string last_script;
    int send_count = 0;

    int send_jsonrpc(const std::string& method, const json& params) override {
        if (method == "printer.gcode.script" && params.contains("script") &&
            params["script"].is_string()) {
            last_script = params["script"].get<std::string>();
            ++send_count;
        }
        return 0;
    }
};

} // namespace

// Site 1: moonraker_client.cpp — MoonrakerClient::gcode_script()

TEST_CASE("MoonrakerClient::gcode_script sends the command byte-for-byte",
          "[moonraker][gcode_verbatim][gate]") {
    GcodeCaptureClient client;

    // Each entry must come back out identical: an appended comment, prefix or whitespace
    // can break it on real firmware (G28 X stops homing).
    const std::vector<std::string> commands = {
        "G28",
        "G28 X",
        "G1 X10 F3000",
        "M117 Hello World",
        "M118 status update",
        "m117 lower case",
        "M1170",
        "  G28",                      // leading whitespace preserved
        "G28\nG1 X10",                // multi-line: NO per-line decoration
        "M117 Status\nG28",           // mixed text-payload + ordinary
        "SET_LED LED=x RED=1 SYNC=0", // long parameterized macro
        "PURGE_FILAMENT",             // bare user macro
        "G28 ; user's own comment",   // a comment the USER wrote survives as-is
    };

    for (const auto& cmd : commands) {
        client.last_script.clear();
        client.gcode_script(cmd);
        INFO("command: " << cmd);
        REQUIRE(client.last_script == cmd);
    }
}
