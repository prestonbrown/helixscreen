// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "core/update_queue.h"
#include "moonraker_api_mock.h"
#include "moonraker_client_mock.h"
#include "moonraker_types.h"
#include "print_start_analyzer.h"
#include "printer_state.h"

#include <map>
#include <optional>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix;

// Basic Voron-style PRINT_START with bed mesh and QGL
static const char* kBasicPrintStart = R"(
; Basic PRINT_START with common operations
G28                             ; Home all axes
QUAD_GANTRY_LEVEL               ; Level the gantry
BED_MESH_CALIBRATE              ; Create bed mesh
CLEAN_NOZZLE                    ; Clean the nozzle
M109 S{params.EXTRUDER|default(210)|float}
)";

TEST_CASE("PrintStartAnalyzer: a macro with no switches lists its operations as fixed",
          "[print_start][parsing]") {
    const auto result = PrintStartAnalyzer::parse_macro("PRINT_START", kBasicPrintStart);

    REQUIRE(result.found);
    REQUIRE(result.macro_name == "PRINT_START");
    REQUIRE(result.total_ops_count >= 4);
    CHECK(result.has_operation(PrintStartOpCategory::HOMING));
    CHECK(result.has_operation(PrintStartOpCategory::BED_MESH));
    CHECK(result.has_operation(PrintStartOpCategory::NOZZLE_CLEAN));
    const auto* qgl = result.get_operation(PrintStartOpCategory::QGL);
    REQUIRE(qgl != nullptr);
    CHECK(qgl->name == "QUAD_GANTRY_LEVEL");
    CHECK_FALSE(qgl->has_skip_param);
    CHECK_FALSE(result.is_controllable);
    CHECK(result.controllable_count == 0);
}

TEST_CASE("PrintStartAnalyzer: known parameters cover every Jinja access form",
          "[print_start][parsing]") {
    const std::string gcode = R"GCODE(
{% set bed = params.BED|default(60)|float %}
{% set ext = params['EXTRUDER']|default(200) %}
{% set chamber = params["CHAMBER"]|default(0) %}
{% if 'SKIP_MESH' in params %}
{% endif %}
{% if "NOZZLE_CLEAN" not in params %}
{% endif %}
{% set again = params.bed %}
G28
)GCODE";
    const auto params = PrintStartAnalyzer::parse_macro("PRINT_START", gcode).known_params;
    CHECK(params ==
          std::vector<std::string>{"BED", "EXTRUDER", "CHAMBER", "SKIP_MESH", "NOZZLE_CLEAN"});
}

TEST_CASE("PrintStartAnalyzer: the switch around a step decides how it can be turned off",
          "[print_start][perform][parsing]") {
    constexpr auto kOut = ParameterSemantic::OPT_OUT;
    constexpr auto kIn = ParameterSemantic::OPT_IN;
    constexpr auto kQgl = PrintStartOpCategory::QGL;
    constexpr auto kMesh = PrintStartOpCategory::BED_MESH;
    const struct {
        const char* macro;
        PrintStartOpCategory op;
        const char* param; // "": the step always runs
        ParameterSemantic semantic;
    } rows[] = {
        {"{% set skip = params.SKIP_QGL|default(0)|int %}\n{% if skip == 0 %}\n"
         "  QUAD_GANTRY_LEVEL\n{% endif %}\n",
         kQgl, "SKIP_QGL", kOut},
        {"{% if not SKIP_GANTRY %}\n  QUAD_GANTRY_LEVEL\n{% endif %}\n", kQgl, "SKIP_GANTRY", kOut},
        // SKIP_BED_LEVEL covers gantry leveling, not the mesh.
        {"{% if not SKIP_BED_LEVEL %}\n  QUAD_GANTRY_LEVEL\n{% endif %}\n", kQgl, "SKIP_BED_LEVEL",
         kOut},
        {"{% if not SKIP_BED_LEVEL %}\n  Z_TILT_ADJUST\n{% endif %}\n",
         PrintStartOpCategory::Z_TILT, "SKIP_BED_LEVEL", kOut},
        {"{% if not SKIP_BED_LEVEL %}\n  BED_MESH_CALIBRATE\n{% endif %}\n", kMesh, "", kOut},
        {"{% set go = params.PERFORM_QGL|default(0)|int %}\n{% if go == 1 %}\n"
         "  QUAD_GANTRY_LEVEL\n{% endif %}\n",
         kQgl, "PERFORM_QGL", kIn},
        {"{% set go = params.PERFORM_BED_MESH|default(0)|int %}\n{% if go == 1 %}\n"
         "  BED_MESH_CALIBRATE\n{% endif %}\n",
         kMesh, "PERFORM_BED_MESH", kIn},
        {"{% set go = params.DO_QGL|default(0)|int %}\n{% if go == 1 %}\n"
         "  QUAD_GANTRY_LEVEL\n{% endif %}\n",
         kQgl, "DO_QGL", kIn},
        {"{% set go = params.DO_BED_MESH|default(0)|int %}\n{% if go == 1 %}\n"
         "  BED_MESH_CALIBRATE\n{% endif %}\n",
         kMesh, "DO_BED_MESH", kIn},
        {"{% set go = params.DO_NOZZLE_CLEAN|default(0)|int %}\n{% if go == 1 %}\n"
         "  CLEAN_NOZZLE\n{% endif %}\n",
         PrintStartOpCategory::NOZZLE_CLEAN, "DO_NOZZLE_CLEAN", kIn},
        // The AD5M Klipper Mod shape.
        {"{% set force_leveling = params.FORCE_LEVELING|default(false) %}\n"
         "{% if (not printer['bed_mesh'].profile_name) or force_leveling %}\n"
         "  AUTO_BED_LEVEL\n{% endif %}\n",
         kMesh, "FORCE_LEVELING", kIn},
        {"{% if printer['bed_mesh'].profile_name == '' %}\n  BED_MESH_CALIBRATE\n{% endif %}\n",
         kMesh, "", kOut},
    };
    for (const auto& row : rows) {
        CAPTURE(row.macro);
        const auto result = PrintStartAnalyzer::parse_macro("PRINT_START", row.macro);
        const auto* op = result.get_operation(row.op);
        REQUIRE(op != nullptr);
        const bool switched = *row.param != '\0';
        CHECK(op->has_skip_param == switched);
        CHECK(result.is_controllable == switched);
        CHECK(result.controllable_count == (switched ? 1 : 0));
        if (switched) {
            CHECK(op->skip_param_name == row.param);
            CHECK(op->param_semantic == row.semantic);
        }
    }
}

TEST_CASE("PrintStartAnalyzer: categorize_operation", "[print_start][helpers][parsing]") {
    const struct {
        const char* command;
        PrintStartOpCategory category;
    } rows[] = {
        {"BED_MESH_CALIBRATE", PrintStartOpCategory::BED_MESH},
        {"G29", PrintStartOpCategory::BED_MESH},
        {"QUAD_GANTRY_LEVEL", PrintStartOpCategory::QGL},
        {"Z_TILT_ADJUST", PrintStartOpCategory::Z_TILT},
        {"CLEAN_NOZZLE", PrintStartOpCategory::NOZZLE_CLEAN},
        {"G28", PrintStartOpCategory::HOMING},
        {"UNKNOWN_CMD", PrintStartOpCategory::UNKNOWN},
        // Handling a stored mesh is not probing one; a user's own mesh macro is.
        {"BED_MESH_PROFILE", PrintStartOpCategory::UNKNOWN},
        {"BED_MESH_OFFSET", PrintStartOpCategory::UNKNOWN},
        {"ADAPTIVE_BED_MESH", PrintStartOpCategory::BED_MESH},
        {"BED_MESH_FAST", PrintStartOpCategory::BED_MESH},
        {"BED_MESH_CALIBRATE_ADAPTIVE", PrintStartOpCategory::BED_MESH},
    };
    for (const auto& row : rows) {
        CAPTURE(row.command);
        CHECK(PrintStartAnalyzer::categorize_operation(row.command) == row.category);
    }

    const auto result = PrintStartAnalyzer::parse_macro(
        "PRINT_START", "G28\nBED_MESH_CLEAR\nBED_MESH_PROFILE LOAD=helix_pla\n");
    CHECK(result.has_operation(PrintStartOpCategory::HOMING));
    CHECK_FALSE(result.has_operation(PrintStartOpCategory::BED_MESH));
}

TEST_CASE("PrintStartAnalyzer: category_to_string", "[print_start][helpers]") {
    REQUIRE(std::string(category_to_string(PrintStartOpCategory::BED_MESH)) == "bed_mesh");
    REQUIRE(std::string(category_to_string(PrintStartOpCategory::QGL)) == "qgl");
    REQUIRE(std::string(category_to_string(PrintStartOpCategory::Z_TILT)) == "z_tilt");
    REQUIRE(std::string(category_to_string(PrintStartOpCategory::NOZZLE_CLEAN)) == "nozzle_clean");
    REQUIRE(std::string(category_to_string(PrintStartOpCategory::HOMING)) == "homing");
    REQUIRE(std::string(category_to_string(PrintStartOpCategory::UNKNOWN)) == "unknown");
}

TEST_CASE("PrintStartAnalyzer: operations are found with arguments and in any case",
          "[print_start][edge]") {
    for (const char* macro : {"G28 X Y ; home two axes\nBED_MESH_CALIBRATE PROFILE=default\n"
                              "QUAD_GANTRY_LEVEL RETRIES=5\n",
                              "g28\nbed_mesh_calibrate\nQuad_Gantry_Level\n"}) {
        CAPTURE(macro);
        const auto result = PrintStartAnalyzer::parse_macro("PRINT_START", macro);
        CHECK(result.has_operation(PrintStartOpCategory::HOMING));
        CHECK(result.has_operation(PrintStartOpCategory::BED_MESH));
        CHECK(result.has_operation(PrintStartOpCategory::QGL));
    }
}

TEST_CASE("PrintStartAnalyzer: get_config_file_path helper", "[print_start][path]") {
    FileInfo file;
    file.filename = "print_start.cfg";
    file.path = "conf.d/macros/print_start.cfg";
    CHECK(get_config_file_path(file) == "conf.d/macros/print_start.cfg");
    file.path = ""; // a response without paths
    CHECK(get_config_file_path(file) == "print_start.cfg");
}

TEST_CASE("PrintStartAnalyzer cached search reports not found correctly", "[print_start]") {
    helix::PrintStartAnalyzer analyzer;

    std::map<std::string, std::string> file_contents = {
        {"printer.cfg", "[stepper_x]\nstep_pin: PA0\n"}};

    bool callback_fired = false;
    helix::PrintStartAnalysis result;

    analyzer.analyze(file_contents, [&](const helix::PrintStartAnalysis& analysis) {
        result = analysis;
        callback_fired = true;
    });

    REQUIRE(callback_fired);
    REQUIRE_FALSE(result.found);
}

namespace {

helix::PrintStartAnalysis analyze_files(const std::map<std::string, std::string>& files) {
    helix::PrintStartAnalyzer analyzer;
    helix::PrintStartAnalysis result;
    analyzer.analyze(files, [&](const helix::PrintStartAnalysis& analysis) { result = analysis; });
    return result;
}

helix::PrintStartAnalysis analyze_single_file(const std::string& content) {
    return analyze_files({{"printer.cfg", content}});
}

bool qgl_controllable(const helix::PrintStartAnalysis& result) {
    const auto* qgl = result.get_operation(helix::PrintStartOpCategory::QGL);
    return qgl && qgl->has_skip_param;
}

const char* const kUncontrolledStartPrintBody = "[gcode_macro START_PRINT]\n"
                                                "gcode:\n"
                                                "  QUAD_GANTRY_LEVEL\n";

const char* const kWrapperPrintStart = "[gcode_macro PRINT_START]\n"
                                       "gcode:\n"
                                       "  START_PRINT {rawparams}\n";

const char* const kVoronStartPrintBody = "[gcode_macro START_PRINT]\n"
                                         "gcode:\n"
                                         "  {% set SKIP_QGL = params.SKIP_QGL|default(0)|int %}\n"
                                         "  G28\n"
                                         "  {% if SKIP_QGL == 0 %}\n"
                                         "    QUAD_GANTRY_LEVEL\n"
                                         "  {% endif %}\n"
                                         "  BED_MESH_CALIBRATE\n";

} // namespace

TEST_CASE("PrintStartAnalyzer says whether the print start macro calls a helper macro",
          "[print_start][follow][material_zoffset][pa_tuner]") {
    const std::string helper = "[gcode_macro HELIX_MATERIAL_OFFSET]\n"
                               "gcode:\n"
                               "  RESPOND MSG=hi\n\n";
    SECTION("called through a wrapper, in any case") {
        auto result = analyze_single_file(helper + kWrapperPrintStart +
                                          "\n[gcode_macro START_PRINT]\n"
                                          "gcode:\n"
                                          "  G28\n"
                                          "  helix_material_offset MATERIAL={params.MATERIAL}\n");
        REQUIRE(result.found);
        CHECK(result.calls_macro("HELIX_MATERIAL_OFFSET"));
    }
    SECTION("defined but never called") {
        auto result = analyze_single_file(helper + kUncontrolledStartPrintBody);
        REQUIRE(result.found);
        CHECK_FALSE(result.calls_macro("HELIX_MATERIAL_OFFSET"));
    }
}

TEST_CASE("PrintStartAnalyzer follows a wrapper into the macro it calls", "[print_start][follow]") {
    auto result = analyze_single_file(std::string("[gcode_macro PRINT_START]\n"
                                                  "gcode:\n"
                                                  "  start_print {rawparams}\n\n") +
                                      kVoronStartPrintBody);

    REQUIRE(result.found);
    REQUIRE(result.macro_name == "PRINT_START");
    REQUIRE(result.macro_chain == std::vector<std::string>{"PRINT_START", "START_PRINT"});
    REQUIRE(result.has_operation(helix::PrintStartOpCategory::BED_MESH));
    REQUIRE(result.has_operation(helix::PrintStartOpCategory::HOMING));
    const auto* qgl = result.get_operation(helix::PrintStartOpCategory::QGL);
    REQUIRE(qgl);
    REQUIRE(qgl->has_skip_param);
    REQUIRE(qgl->skip_param_name == "SKIP_QGL");
    REQUIRE(result.controllable_count == 1);
    REQUIRE(result.total_ops_count == 3);
    REQUIRE(result.summary().find("PRINT_START -> START_PRINT") != std::string::npos);
}

TEST_CASE("PrintStartAnalyzer stops at a macro cycle", "[print_start][follow]") {
    auto result = analyze_single_file("[gcode_macro PRINT_START]\n"
                                      "gcode:\n"
                                      "  _A\n"
                                      "[gcode_macro _A]\n"
                                      "gcode:\n"
                                      "  G28\n"
                                      "  _B\n"
                                      "[gcode_macro _B]\n"
                                      "gcode:\n"
                                      "  BED_MESH_CALIBRATE\n"
                                      "  _A\n"
                                      "  PRINT_START\n");

    REQUIRE(result.macro_chain == std::vector<std::string>{"PRINT_START", "_A", "_B"});
    REQUIRE(result.total_ops_count == 2);
}

TEST_CASE("PrintStartAnalyzer ignores a call to a macro the config does not define",
          "[print_start][follow]") {
    auto result = analyze_single_file("[gcode_macro PRINT_START]\n"
                                      "gcode:\n"
                                      "  START_PRINT {rawparams}\n"
                                      "  G28\n");

    REQUIRE(result.found);
    REQUIRE(result.macro_chain == std::vector<std::string>{"PRINT_START"});
    REQUIRE(result.total_ops_count == 1);
    REQUIRE(result.summary().rfind("PRINT_START:", 0) == 0);
}

TEST_CASE("PrintStartAnalyzer does not follow an override of a detected operation",
          "[print_start][follow]") {
    for (const char* config : {"[gcode_macro PRINT_START]\ngcode:\n  BED_MESH_CALIBRATE\n"
                               "[gcode_macro BED_MESH_CALIBRATE]\n"
                               "rename_existing: _BED_MESH_CALIBRATE\ngcode:\n  CLEAN_NOZZLE\n"
                               "  _BED_MESH_CALIBRATE {rawparams}\n",
                               "[gcode_macro PRINT_START]\ngcode:\n  M190 S{params.BED}\n"
                               "[gcode_macro M190]\nrename_existing: M190.1\ngcode:\n"
                               "  CLEAN_NOZZLE\n  M190.1 {rawparams}\n"}) {
        CAPTURE(config);
        const auto result = analyze_single_file(config);
        CHECK(result.macro_chain == std::vector<std::string>{"PRINT_START"});
        CHECK_FALSE(result.has_operation(helix::PrintStartOpCategory::NOZZLE_CLEAN));
    }
}

TEST_CASE("PrintStartAnalyzer ignores a commented-out macro header", "[print_start][follow]") {
    auto result = analyze_single_file(std::string(kWrapperPrintStart) + kVoronStartPrintBody +
                                      "#[gcode_macro START_PRINT]\n"
                                      "#gcode:\n"
                                      "#  CLEAN_NOZZLE\n");

    REQUIRE(result.macro_chain == std::vector<std::string>{"PRINT_START", "START_PRINT"});
    REQUIRE(result.has_operation(helix::PrintStartOpCategory::HOMING));
    REQUIRE(qgl_controllable(result));
}

TEST_CASE("PrintStartAnalyzer uses the last definition of a macro in Klipper's read order",
          "[print_start][follow]") {
    SECTION("within one file") {
        auto result = analyze_single_file(std::string(kWrapperPrintStart) + kVoronStartPrintBody +
                                          kUncontrolledStartPrintBody);
        REQUIRE(result.has_operation(helix::PrintStartOpCategory::QGL));
        REQUIRE_FALSE(qgl_controllable(result));
        REQUIRE_FALSE(result.has_operation(helix::PrintStartOpCategory::HOMING));
    }
    SECTION("across files, in include order rather than name order") {
        auto result = analyze_files({{"printer.cfg", std::string("[include z_base.cfg]\n"
                                                                 "[include a_custom.cfg]\n") +
                                                         kWrapperPrintStart},
                                     {"z_base.cfg", kVoronStartPrintBody},
                                     {"a_custom.cfg", kUncontrolledStartPrintBody}});
        REQUIRE(result.has_operation(helix::PrintStartOpCategory::QGL));
        REQUIRE_FALSE(qgl_controllable(result));
    }
    SECTION("an include after a section overrides it") {
        auto result =
            analyze_files({{"printer.cfg", std::string(kWrapperPrintStart) + kVoronStartPrintBody +
                                               "[include late.cfg]\n"},
                           {"late.cfg", kUncontrolledStartPrintBody}});
        REQUIRE_FALSE(qgl_controllable(result));
    }
    SECTION("a section after an include overrides it") {
        auto result = analyze_files({{"printer.cfg", std::string("[include early.cfg]\n") +
                                                         kWrapperPrintStart + kVoronStartPrintBody},
                                     {"early.cfg", kUncontrolledStartPrintBody}});
        REQUIRE(qgl_controllable(result));
    }
    SECTION("a file included from two places is read at both") {
        auto result = analyze_files(
            {{"printer.cfg", std::string("[include a.cfg]\n"
                                         "[include b.cfg]\n") +
                                 kWrapperPrintStart},
             {"a.cfg", "[include common.cfg]\n"},
             {"b.cfg", std::string(kUncontrolledStartPrintBody) + "[include common.cfg]\n"},
             {"common.cfg", kVoronStartPrintBody}});
        REQUIRE(qgl_controllable(result));
    }
    SECTION("the print start macro itself") {
        auto result = analyze_files({{"printer.cfg", std::string("[include z_old.cfg]\n"
                                                                 "[include a_new.cfg]\n")},
                                     {"z_old.cfg", "[gcode_macro PRINT_START]\n"
                                                   "gcode:\n"
                                                   "  G28\n"},
                                     {"a_new.cfg", "[gcode_macro PRINT_START]\n"
                                                   "gcode:\n"
                                                   "  BED_MESH_CALIBRATE\n"}});
        REQUIRE(result.source_file == "a_new.cfg");
        REQUIRE(result.has_operation(helix::PrintStartOpCategory::BED_MESH));
        REQUIRE_FALSE(result.has_operation(helix::PrintStartOpCategory::HOMING));
    }
}

TEST_CASE("PrintStartAnalyzer decides from the call line whether a skip param reaches the callee",
          "[print_start][follow]") {
    auto with_call = [](const std::string& call) {
        return analyze_single_file("[gcode_macro PRINT_START]\ngcode:\n  " + call + "\n" +
                                   kVoronStartPrintBody);
    };
    SECTION("a guard testing for a param in params forwards nothing") {
        REQUIRE_FALSE(
            qgl_controllable(with_call("{% if 'SKIP_QGL' in params %}START_PRINT{% endif %}")));
    }
    SECTION("a for loop over params.items() forwards everything") {
        REQUIRE(qgl_controllable(
            with_call("START_PRINT {% for k, v in params.items() %}{k}={v} {% endfor %}")));
    }
    SECTION("a for loop over params forwards everything") {
        REQUIRE(qgl_controllable(
            with_call("START_PRINT {% for p in params %}{p}={params[p]} {% endfor %}")));
    }
    SECTION("forwarded under its own name") {
        REQUIRE(qgl_controllable(with_call("START_PRINT SKIP_QGL={params.SKIP_QGL|default(0)}")));
    }
    SECTION("renamed") {
        REQUIRE_FALSE(qgl_controllable(with_call("START_PRINT SKIP_QGL={params.SKIP_LEVELING}")));
    }
    SECTION("a different param forwarded into its name") {
        REQUIRE_FALSE(qgl_controllable(with_call("START_PRINT SKIP_LEVELING={params.SKIP_QGL}")));
    }
    SECTION("every hop must forward it") {
        auto result = analyze_single_file(std::string("[gcode_macro PRINT_START]\n"
                                                      "gcode:\n"
                                                      "  _STAGE BED={params.BED}\n"
                                                      "[gcode_macro _STAGE]\n"
                                                      "gcode:\n"
                                                      "  START_PRINT {rawparams}\n") +
                                          kVoronStartPrintBody);
        REQUIRE(result.macro_chain ==
                std::vector<std::string>{"PRINT_START", "_STAGE", "START_PRINT"});
        REQUIRE_FALSE(qgl_controllable(result));
    }
    SECTION("hardcoded") {
        REQUIRE_FALSE(qgl_controllable(with_call("START_PRINT SKIP_QGL=0")));
    }
    SECTION("a longer name that starts with it") {
        REQUIRE_FALSE(
            qgl_controllable(with_call("START_PRINT SKIP_QGL_SOAK={params.SKIP_QGL_SOAK}")));
        REQUIRE_FALSE(qgl_controllable(with_call("START_PRINT SKIP_QGL={params.SKIP_QGL_SOAK}")));
    }
}

TEST_CASE("PrintStartAnalyzer follows at most MAX_FOLLOW_DEPTH calls deep",
          "[print_start][follow]") {
    const int depth = helix::PrintStartAnalyzer::kMaxFollowDepth;
    std::string config = "[gcode_macro PRINT_START]\ngcode:\n  _L1\n";
    for (int i = 1; i <= depth + 1; ++i) {
        const std::string next = "_L" + std::to_string(i + 1);
        config += "[gcode_macro _L" + std::to_string(i) + "]\ngcode:\n  " +
                  (i == depth       ? "CLEAN_NOZZLE\n  " + next
                   : i == depth + 1 ? std::string("BED_MESH_CALIBRATE")
                                    : next) +
                  "\n";
    }

    auto result = analyze_single_file(config);

    REQUIRE(result.macro_chain.size() == static_cast<size_t>(depth) + 1);
    REQUIRE(result.macro_chain.back() == "_L" + std::to_string(depth));
    REQUIRE(result.has_operation(helix::PrintStartOpCategory::NOZZLE_CLEAN));
    REQUIRE_FALSE(result.has_operation(helix::PrintStartOpCategory::BED_MESH));
}

TEST_CASE("PrintStartAnalyzer::analyze stops at a printer teardown mid-walk",
          "[print_start][include_walk_lifetime]") {
    helix::PrinterState state;
    MoonrakerClientMock client;
    auto api = std::make_unique<MoonrakerAPIMock>(client, state);
    api->set_config_files({{"printer.cfg", "[include macros.cfg]\n[printer]\n"},
                           {"macros.cfg", "[gcode_macro PRINT_START]\ngcode:\n  G28\n"}});

    PrintStartAnalyzer analyzer;
    bool completed = false;
    std::string error;
    analyzer.analyze(
        api.get(), [&](const helix::PrintStartAnalysis&) { completed = true; },
        [&](const MoonrakerError& err) { error = err.message; });

    helix::ui::UpdateQueue::instance().drain(); // printer.cfg arrives
    api.reset();
    helix::ui::UpdateQueue::instance().drain();

    CHECK_FALSE(completed);
    CHECK(error.find("disconnected") != std::string::npos);
}

// analyze(api): Klipper's configfile object first, readable files as fallback
// (prestonbrown/helixscreen#2061)

namespace {

struct ApiAnalysis {
    bool completed = false;
    helix::PrintStartAnalysis result;
    std::optional<MoonrakerError> error;
};

ApiAnalysis run_api_analysis(MoonrakerAPIMock& api) {
    ApiAnalysis out;
    PrintStartAnalyzer analyzer;
    analyzer.analyze(
        &api,
        [&out](const helix::PrintStartAnalysis& analysis) {
            out.completed = true;
            out.result = analysis;
        },
        [&out](const MoonrakerError& err) { out.error = err; });
    for (int i = 0; i < 20 && !out.completed && !out.error; ++i) {
        helix::ui::UpdateQueue::instance().drain();
    }
    return out;
}

MoonrakerError http_error(MoonrakerErrorType type, int status, const char* text) {
    MoonrakerError err;
    err.type = type;
    err.code = status;
    err.method = "download_file";
    err.message = std::string("HTTP ") + std::to_string(status) + ": " + text;
    return err;
}

} // namespace

TEST_CASE("PrintStartAnalyzer::analyze reads the macro from Klipper's configfile object",
          "[print_start][configfile][2061]") {
    helix::PrinterState state;
    MoonrakerClientMock client;
    MoonrakerAPIMock api(client, state);
    // Klipper's value for a multi-line option starts with the newline after "gcode:".
    api.set_configfile_macros(
        {{"gcode_macro START_PRINT",
          {{"gcode", "\n{% if params.SKIP_MESH|default(0)|int == 0 %}\nBED_MESH_CALIBRATE\n"
                     "{% endif %}\nG28\nHEAD_PREP\n"}}},
         {"gcode_macro HEAD_PREP", {{"gcode", "\nCLEAN_NOZZLE\n"}}},
         // Sections with no usable body are skipped, not read.
         {"gcode_macro NO_BODY", {{"description", "none"}}},
         {"gcode_macro NUMERIC_BODY", {{"gcode", 5}}}});

    const ApiAnalysis run = run_api_analysis(api);

    REQUIRE(run.completed);
    REQUIRE(run.result.found);
    CHECK(run.result.macro_name == "START_PRINT");
    CHECK(run.result.macro_chain == std::vector<std::string>{"START_PRINT", "HEAD_PREP"});
    const auto* mesh = run.result.get_operation(helix::PrintStartOpCategory::BED_MESH);
    REQUIRE(mesh != nullptr);
    CHECK(mesh->has_skip_param);
    CHECK(mesh->skip_param_name == "SKIP_MESH");
    CHECK(run.result.has_operation(helix::PrintStartOpCategory::NOZZLE_CLEAN));
    CHECK(api.transfers_mock().config_downloads().empty());
}

TEST_CASE("PrintStartAnalyzer::analyze reads past a config file Moonraker forbids",
          "[print_start][configfile][2061]") {
    helix::PrinterState state;
    MoonrakerClientMock client;
    MoonrakerAPIMock api(client, state);
    api.set_config_files({{"printer.cfg", "[include printer.base.cfg]\n[include macros.cfg]\n"},
                          {"printer.base.cfg", "[printer]\n"},
                          {"macros.cfg", "[gcode_macro START_PRINT]\ngcode:\n  G28\n"
                                         "  BED_MESH_CALIBRATE\n"}});
    api.transfers_mock().set_config_file_error(
        "printer.base.cfg", http_error(MoonrakerErrorType::PERMISSION_DENIED, 403, "Forbidden"));

    const ApiAnalysis run = run_api_analysis(api);

    REQUIRE_FALSE(run.error.has_value());
    REQUIRE(run.completed);
    REQUIRE(run.result.found);
    CHECK(run.result.source_file == "macros.cfg");
    CHECK(run.result.has_operation(helix::PrintStartOpCategory::BED_MESH));
    const auto& asked = api.transfers_mock().config_downloads();
    CHECK(std::count(asked.begin(), asked.end(), "printer.base.cfg") == 1);
}

TEST_CASE("PrintStartAnalyzer::analyze fails on a refused login with its own error type",
          "[print_start][configfile][2061]") {
    helix::PrinterState state;
    MoonrakerClientMock client;
    MoonrakerAPIMock api(client, state);
    api.set_config_files({{"printer.cfg", "[gcode_macro START_PRINT]\ngcode:\n  G28\n"}});
    api.transfers_mock().set_config_file_error(
        "printer.cfg", http_error(MoonrakerErrorType::PERMISSION_DENIED, 401, "Unauthorized"));

    const ApiAnalysis run = run_api_analysis(api);

    REQUIRE(run.error.has_value());
    CHECK(run.error->type == MoonrakerErrorType::PERMISSION_DENIED);
    CHECK_FALSE(run.error->is_transport_loss());
}
