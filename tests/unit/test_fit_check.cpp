// SPDX-License-Identifier: GPL-3.0-or-later

// The file-fits-printer check: the shared table, the screen's own sources, the gate and the
// detail view. tests/fixtures/fit_check/cases.json also holds the plugin's checker
// (moonraker-plugin/helix_fitcheck.py), so the two cannot give different findings for one file.

#include "ui_gcode_viewer.h"
#include "ui_nav_manager.h"
#include "ui_print_select_detail_view.h"
#include "ui_print_start_controller.h"

#include "../lvgl_test_fixture.h"
#include "../test_helpers/log_capture.h"
#include "../test_helpers/moonraker_client_mock_test_access.h"
#include "../test_helpers/print_select_detail_view_test_access.h"
#include "../test_helpers/print_select_panel_fixture.h"
#include "../test_helpers/print_select_panel_test_access.h"
#include "../test_helpers/print_start_controller_test_access.h"
#include "../test_helpers/scoped_cache_dir.h"
#include "../test_helpers/stored_zip.h"
#include "app_globals.h"
#include "core/http_executor.h"
#include "file_analysis.h"
#include "fit_check.h"
#include "gcode_parser.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "helix_plugin_features.h"
#include "moonraker_api_mock.h"
#include "print_start_checks.h"
#include "print_start_inputs.h"
#include "printer_discovery.h"
#include "printer_plugin_status_state.h"
#include "printer_state.h"
#include "printer_temperature_state.h"
#include "scope_exit.h"
#include "settings_manager.h"
#include "tool_state.h"
#include "tools_used_cache.h"

#include <algorithm>
#include <fstream>
#include <future>
#include <optional>
#include <string>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using namespace helix;
using json = nlohmann::json;

namespace {

json shared_cases() {
    std::string src = __FILE__;
    const auto pos = src.rfind("/tests/unit/");
    const std::string root = pos != std::string::npos ? src.substr(0, pos) : ".";
    std::ifstream f(root + "/tests/fixtures/fit_check/cases.json");
    REQUIRE(f.is_open());
    return json::parse(f, nullptr, false);
}

FitAxes axes_of(const json& j) {
    FitAxes out;
    for (size_t i = 0; i < 3 && i < j.size(); ++i) {
        if (j[i].is_number()) {
            out[i] = j[i].get<double>();
        }
    }
    return out;
}

std::optional<double> opt_of(const json& j) {
    return j.is_number() ? std::optional<double>(j.get<double>()) : std::nullopt;
}

FitMachine machine_of(const json& j) {
    FitMachine m;
    m.kinematics = j["kinematics"].get<std::string>();
    m.axis_min = axes_of(j["axis_min"]);
    m.axis_max = axes_of(j["axis_max"]);
    m.print_radius = opt_of(j["print_radius"]);
    m.max_extruder_temp = opt_of(j["max_extruder_temp"]);
    m.max_bed_temp = opt_of(j["max_bed_temp"]);
    if (j["tool_count"].is_number()) {
        m.tool_count = j["tool_count"].get<int>();
    }
    m.tool_count_confirmed = j["tool_count_confirmed"].get<bool>();
    m.nozzle_diameters = j["nozzle_diameters"].get<std::vector<double>>();
    m.nozzle_volume_types = j["nozzle_volume_types"].get<std::vector<std::string>>();
    m.model = j["model"].get<std::string>();
    return m;
}

/// A table row's `live` array: objects with optional nozzle_diameter and
/// nozzle_volume_type; anything else reported nothing.
std::vector<FitLiveNozzle> live_of(const json& j) {
    std::vector<FitLiveNozzle> live;
    for (const auto& entry : j) {
        FitLiveNozzle n;
        if (entry.is_object()) {
            if (entry.contains("nozzle_diameter") && entry["nozzle_diameter"].is_number()) {
                n.diameter = entry["nozzle_diameter"].get<double>();
            }
            if (entry.contains("nozzle_volume_type") && entry["nozzle_volume_type"].is_string()) {
                n.volume_type = entry["nozzle_volume_type"].get<std::string>();
            }
        }
        live.push_back(std::move(n));
    }
    return live;
}

gcode::ToolsSent table_sent(const json& j) {
    gcode::ToolsSent sent;
    sent.tools = j["commanded_tools"].get<std::set<int>>();
    if (j.contains("manual_change_tools")) {
        sent.manual_change_tools = j["manual_change_tools"].get<std::set<int>>();
    }
    sent.tool_select_macros = j.value("tool_select_macros", false);
    return sent;
}

FitFile file_of(const json& j) {
    FitFile f;
    if (j["print"].is_object()) {
        f.print = fit_box_from_json(j["print"]);
    }
    if (j["travel"].is_object()) {
        f.travel = fit_box_from_json(j["travel"]);
    }
    f.max_hotend_temp = opt_of(j["max_hotend_temp"]);
    f.max_bed_temp = opt_of(j["max_bed_temp"]);
    for (const auto& t : j["tools"]) {
        f.tools.insert(t.get<int>());
    }
    if (j.contains("commanded_tools")) {
        f.sent = table_sent(j);
    }
    f.nozzle_diameters = j["nozzle_diameters"].get<std::vector<double>>();
    if (j.contains("nozzle_volume_types")) {
        f.nozzle_volume_types = j["nozzle_volume_types"].get<std::vector<std::string>>();
    }
    if (j["printer_model"].is_string()) {
        f.printer_model = j["printer_model"].get<std::string>();
    }
    return f;
}

const json kSettings = {
    {"printer", {{"kinematics", "corexy"}}},
    {"stepper_x", {{"position_min", 0.0}, {"position_max", 220.0}}},
    {"stepper_y", {{"position_min", 0.0}, {"position_max", 220.0}}},
    {"stepper_z", {{"position_min", 0.0}, {"position_max", 250.0}}},
    {"extruder", {{"max_temp", 300.0}, {"nozzle_diameter", 0.4}}},
    {"heater_bed", {{"max_temp", 110.0}}},
};

FitBox box(double x0, double y0, double z0, double x1, double y1, double z1) {
    FitBox b;
    b.min = {x0, y0, z0};
    b.max = {x1, y1, z1};
    return b;
}

PrintStartContext ctx_for(const FitFile& file, bool with_machine = true) {
    PrintStartContext ctx;
    ctx.fit_file = file;
    if (with_machine) {
        ctx.fit_machine = fit_machine_from_settings(kSettings);
    }
    return ctx;
}

} // namespace

// The shared table

TEST_CASE("printer limits match the table the plugin reads too", "[plugin_fitcheck]") {
    const json cases = shared_cases();
    REQUIRE(cases["machines"].size() >= 8);
    for (const auto& c : cases["machines"]) {
        INFO(c["name"].get<std::string>());
        FitMachine machine = fit_machine_from_settings(c["settings"]);
        if (c.contains("live")) {
            machine = fit_machine_with_live_nozzles(machine, live_of(c["live"]));
        }
        CHECK(fit_machine_json(machine) == c["machine"]);
    }
}

TEST_CASE("findings match the table the plugin reads too", "[plugin_fitcheck]") {
    const json cases = shared_cases();
    REQUIRE(cases["checks"].size() >= 15);
    for (const auto& c : cases["checks"]) {
        INFO(c["name"].get<std::string>());
        json got = json::array();
        for (const FitFinding& f : check_fit(machine_of(c["machine"]), file_of(c["file"]))) {
            got.push_back(fit_finding_json(f));
        }
        CHECK(got == c["findings"]);
    }
}

TEST_CASE("what a file sends matches the table the plugin reads too", "[plugin_fitcheck][2236]") {
    const json cases = shared_cases();
    REQUIRE(cases["scans"].size() >= 23);
    const FitMachine one_tool = fit_machine_from_settings(kSettings);
    for (const auto& c : cases["scans"]) {
        INFO(c["name"].get<std::string>());
        const gcode::ToolsSent sent = gcode::scan_tools_sent_from_content(c["gcode"]);
        CHECK(sent == table_sent(c["sent"]));
        FitFile file;
        file.tools = c["filaments"].get<std::set<int>>();
        file.sent = sent;
        const auto findings = check_fit(one_tool, file);
        const bool blocks = std::any_of(findings.begin(), findings.end(), [](const FitFinding& f) {
            return f.kind == FitKind::TooManyTools && f.severity == FitSeverity::Block;
        });
        CHECK(blocks == c["blocks"].get<bool>());
    }
}

TEST_CASE("limits of something that is not settings are unknown", "[plugin_fitcheck]") {
    const FitMachine m = fit_machine_from_settings(json::array({1, 2}));
    CHECK_FALSE(m.axis_max[0].has_value());
    CHECK_FALSE(m.tool_count.has_value());
}

// What this screen adds and reads

TEST_CASE("a flow type reads in any spelling", "[plugin_fitcheck]") {
    const auto [text, expected] = GENERATE(table<std::string, std::string>({
        {"standard", "standard"},
        {"Standard", "standard"},
        {" STANDARD ", "standard"},
        {"high_flow", "high_flow"},
        {"High Flow", "high_flow"},
        {"HighFlow", "high_flow"},
        {"high-flow", "high_flow"},
        {"", ""},
        {"hardened", ""},
        {"Standard HF", ""},
        {"flow", ""},
    }));
    CHECK(fit_nozzle_volume_type(text) == expected);
}

TEST_CASE_METHOD(LVGLTestFixture, "the screen's limits take the nozzles the extruders report",
                 "[plugin_fitcheck]") {
    PrinterState& state = get_printer_state();
    state.init_subjects(false);
    PrinterDiscovery hw;
    hw.parse_fit_limits(json{{"extruder", {{"max_temp", 300.0}, {"nozzle_diameter", 0.4}}},
                             {"extruder1", {{"max_temp", 300.0}, {"nozzle_diameter", 0.4}}}});
    state.set_hardware(hw);
    auto& temperatures = state.temperature_state();
    temperatures.init_extruders({"extruder", "extruder1"});

    auto machine = current_fit_machine();
    REQUIRE(machine.has_value());
    CHECK(machine->nozzle_diameters == std::vector<double>{0.4, 0.4});
    CHECK(machine->nozzle_volume_types.empty());

    temperatures.update_from_status(
        {{"extruder", {{"nozzle_diameter", nullptr}, {"nozzle_volume_type", nullptr}}},
         {"extruder1", {{"nozzle_diameter", 0.6}, {"nozzle_volume_type", "high_flow"}}}});
    machine = current_fit_machine();
    REQUIRE(machine.has_value());
    CHECK(machine->nozzle_diameters == std::vector<double>{0.4, 0.6});
    CHECK(machine->nozzle_volume_types == std::vector<std::string>{"", "high_flow"});

    FitFile file;
    file.tools = {1};
    file.nozzle_diameters = {0.4, 0.6};
    file.nozzle_volume_types = {"standard", "standard"};
    const auto findings = check_fit(*machine, file);
    REQUIRE(findings.size() == 1);
    CHECK(findings[0].kind == FitKind::NozzleFlowMismatch);
    CHECK(findings[0].severity == FitSeverity::Warn);
    CHECK(fit_finding_text(findings[0]) ==
          "Sliced for a standard nozzle on T1; the printer has High Flow.");

    temperatures.init_extruders({});
    state.set_hardware(PrinterDiscovery{});
}

TEST_CASE("High Flow G-code on a standard nozzle asks before the start, never stops it",
          "[plugin_fitcheck]") {
    FitMachine machine = fit_machine_from_settings(kSettings);
    machine.nozzle_volume_types = {"standard"};
    PrintStartContext ctx;
    ctx.fit_machine = machine;
    ctx.fit_file.tools = {0};
    ctx.fit_file.nozzle_diameters = {0.4};
    ctx.fit_file.nozzle_volume_types = {"high_flow"};
    const CheckResult r = gate_fit_check(ctx);
    CHECK(r.verdict == CheckResult::Verdict::Warn);
    CHECK(r.body.find("High Flow") != std::string::npos);
    // One extruder: no tool number.
    CHECK(r.body.find("T0") == std::string::npos);
}

TEST_CASE("the screen names a known model and drops the tool count for a filament system",
          "[plugin_fitcheck]") {
    const FitMachine base = fit_machine_from_settings(kSettings);
    REQUIRE(base.tool_count == std::optional<int>(1));
    const FitMachine plain = fit_machine_for_screen(base, "Voron 0.2", false, 0.0);
    CHECK(plain.model == "Voron 0.2");
    CHECK(plain.tool_count == std::optional<int>(1));
    const FitMachine lanes = fit_machine_for_screen(base, "", true, 0.0);
    CHECK_FALSE(lanes.tool_count.has_value());

    FitFile two_tools;
    two_tools.tools = {0, 1};
    CHECK(check_fit(plain, two_tools).size() == 1);
    CHECK(check_fit(lanes, two_tools).empty());

    SECTION("a filament system's hardware can sit over the far edge of Y") {
        REQUIRE(base.axis_max[1] == std::optional<double>(220.0));
        const FitMachine shrunk = fit_machine_for_screen(base, "Creality K1C", true, 5.0);
        REQUIRE(shrunk.axis_max[1].has_value());
        CHECK(*shrunk.axis_max[1] == 215.0);

        FitFile edge;
        edge.travel = FitBox{};
        edge.travel->max[1] = 218.0;
        CHECK(check_fit(base, edge).empty());
        const auto findings = check_fit(shrunk, edge);
        REQUIRE(findings.size() == 1);
        CHECK(findings[0].axis == "y");

        // No Y limit known: the shrink has nothing to move.
        FitMachine no_y = base;
        no_y.axis_max[1].reset();
        CHECK_FALSE(fit_machine_for_screen(no_y, "", false, 5.0).axis_max[1].has_value());
    }
}

TEST_CASE("a lane rig's file tools are judged on the heads their lanes feed",
          "[plugin_fitcheck][head-identity]") {
    struct Found {
        int tool;
        double limit;          // a size finding
        const char* file_type; // a flow finding, with the two types
        const char* printer_type;
    };
    struct Row {
        const char* name;
        std::vector<double> nozzles;
        std::vector<std::string> types;
        std::vector<int> tool_extruder;
        std::optional<double> live;
        std::set<int> tools;
        std::vector<double> file_nozzles;
        std::vector<std::string> file_types;
        std::vector<Found> found;
    };
    const std::vector<double> twelve = {0.4, 0.4, 0.4, 0.4, 0.4, 0.4, 0.4, 0.4, 0.4, 0.4, 0.4, 0.8};
    const Row row = GENERATE_COPY(values<Row>({
        // LB6LEZ44: T0 feeds extruder2's 0.6 nozzle; T11, past the six extruders, is judged too.
        {"twelve lanes into six heads",
         {0.4, 0.4, 0.6, 0.4, 0.4, 0.4},
         {},
         {2, 0, 1, 3, 0, 4, 5, 2, 0, 3, 3, 3},
         std::nullopt,
         {0, 6, 11},
         twelve,
         {},
         {{0, 0.6, nullptr, nullptr}, {11, 0.4, nullptr, nullptr}}},
        {"four lanes into one extruder, judged on its live nozzle",
         {0.4},
         {},
         {0, 0, 0, 0},
         0.6,
         {0, 1, 2, 3},
         {0.4, 0.4, 0.4, 0.4},
         {},
         {{0, 0.6, nullptr, nullptr},
          {1, 0.6, nullptr, nullptr},
          {2, 0.6, nullptr, nullptr},
          {3, 0.6, nullptr, nullptr}}},
        // T0 feeds the standard nozzle, T1 the High Flow one.
        {"flow types follow the lanes",
         {0.4, 0.4},
         {"high_flow", "standard"},
         {1, 0},
         std::nullopt,
         {0, 1},
         {0.4, 0.4},
         {"high_flow", "standard"},
         {{0, 0, "high_flow", "standard"}, {1, 0, "standard", "high_flow"}}},
    }));
    INFO(row.name);
    FitMachine m;
    m.nozzle_diameters = row.nozzles;
    m.nozzle_volume_types = row.types;
    m.tool_extruder = row.tool_extruder;
    if (row.live) {
        FitLiveNozzle live;
        live.diameter = row.live;
        m = fit_machine_with_live_nozzles(m, {live});
    }
    FitFile f;
    f.tools = row.tools;
    f.nozzle_diameters = row.file_nozzles;
    f.nozzle_volume_types = row.file_types;

    std::vector<FitFinding> nozzle;
    for (const FitFinding& finding : check_fit(m, f)) {
        if (finding.kind == FitKind::NozzleMismatch ||
            finding.kind == FitKind::NozzleFlowMismatch) {
            nozzle.push_back(finding);
        }
    }
    REQUIRE(nozzle.size() == row.found.size());
    for (size_t i = 0; i < nozzle.size(); ++i) {
        const Found& want = row.found[i];
        CHECK(nozzle[i].tool == want.tool);
        if (want.file_type) {
            CHECK(nozzle[i].kind == FitKind::NozzleFlowMismatch);
            CHECK(nozzle[i].file_volume_type == want.file_type);
            CHECK(nozzle[i].printer_volume_type == want.printer_type);
        } else {
            CHECK(nozzle[i].kind == FitKind::NozzleMismatch);
            CHECK(nozzle[i].limit == want.limit);
        }
    }
}

TEST_CASE_METHOD(LVGLTestFixture, "a head's flow type: unset, set by the user, then reported",
                 "[plugin_fitcheck][nozzle_size]") {
    PrinterState& state = get_printer_state();
    state.init_subjects(false);
    PrinterDiscovery hw;
    hw.parse_fit_limits(json{{"extruder", {{"max_temp", 300.0}, {"nozzle_diameter", 0.4}}}});
    state.set_hardware(hw);
    auto& temperatures = state.temperature_state();
    temperatures.init_extruders({"extruder"});
    SettingsManager& settings = SettingsManager::instance();
    settings.clear_nozzle_flow(0);

    const auto flow_findings = [](const char* sliced_for) {
        FitFile file;
        file.tools = {0};
        file.nozzle_diameters = {0.4};
        file.nozzle_volume_types = {sliced_for};
        const auto machine = current_fit_machine();
        REQUIRE(machine.has_value());
        const auto findings = check_fit(*machine, file);
        for (const FitFinding& f : findings) {
            CHECK(f.kind == FitKind::NozzleFlowMismatch);
        }
        return findings.size();
    };
    CHECK(flow_findings("high_flow") == 0); // nobody has said
    settings.set_nozzle_high_flow(0, false);
    CHECK(flow_findings("high_flow") == 1);
    settings.set_nozzle_high_flow(0, true);
    CHECK(flow_findings("standard") == 1);
    CHECK(flow_findings("high_flow") == 0);

    // A flow type the extruder reports wins over the stored one.
    temperatures.update_from_status({{"extruder", {{"nozzle_volume_type", "standard"}}}});
    CHECK(flow_findings("standard") == 0);

    settings.clear_nozzle_flow(0);
    temperatures.init_extruders({});
}

TEST_CASE_METHOD(
    LVGLTestFixture,
    "where tool numbers name lanes the screen's limits route each file tool to its head",
    "[plugin_fitcheck][2044]") {
    PrinterState& state = get_printer_state();
    state.init_subjects(false);
    PrinterDiscovery hw;
    hw.parse_fit_limits(json{{"extruder", {{"max_temp", 300.0}, {"nozzle_diameter", 0.4}}},
                             {"extruder1", {{"max_temp", 300.0}, {"nozzle_diameter", 0.6}}},
                             {"extruder2", {{"max_temp", 300.0}, {"nozzle_diameter", 0.4}}}});
    state.set_hardware(hw);
    // Lane T0 prints through extruder2, T1 through extruder and T2 through extruder1.
    ToolTopology lanes;
    lanes.tool_count = 3;
    lanes.tool_to_slot = {0, 1, 2};
    lanes.tool_extruder = {"extruder2", "extruder", "extruder1"};
    lanes.tools_are_lanes = true;
    ToolState::instance().set_ams_topology(lanes);
    struct TopologyScope {
        ~TopologyScope() {
            ToolState::instance().clear_ams_topology();
        }
    } topology;

    const auto machine = current_fit_machine();
    REQUIRE(machine.has_value());

    const std::vector<int> heads = {2, 0, 1};
    CHECK(machine->tool_extruder == heads);

    state.set_hardware(PrinterDiscovery{});
}

TEST_CASE("a file's head gives its printer, nozzles, flow types and hottest targets",
          "[plugin_fitcheck]") {
    using Sizes = std::vector<double>;
    using Types = std::vector<std::string>;
    struct Row {
        const char* name;
        const char* head;
        const char* model;
        Sizes sizes;
        Types types;
        std::optional<double> hotend;
        std::optional<double> bed;
    };
    const Row row = GENERATE(values<Row>({
        {"PrusaSlicer and Orca comments, M-codes and Klipper's heater command",
         "; generated by OrcaSlicer 2.3.1\n; printer_settings_id = My Voron\n"
         "; printer_model = Voron 0.2\n; nozzle_diameter = 0.4,0.6\n"
         "M140 S60 ; bed\nM190 S65\nm104 s215\nM109 S230 ; wait\n"
         "SET_HEATER_TEMPERATURE HEATER=extruder TARGET=240\n"
         "SET_HEATER_TEMPERATURE HEATER=heater_bed TARGET=70\n"
         "; M104 S999 is only a comment\nG1 X10 S500\n",
         "Voron 0.2", Sizes{0.4, 0.6}, Types{}, 240.0, 70.0},
        {"a preset name is never the printer model", "; printer_settings_id = Prusa MK4\n", "",
         Sizes{}, Types{}, std::nullopt, std::nullopt},
        {"Cura's header",
         ";FLAVOR:Marlin\n;TARGET_MACHINE.NAME:Creality Ender-3\n"
         ";EXTRUDER_TRAIN.1.NOZZLE.DIAMETER:0.6\n;EXTRUDER_TRAIN.0.NOZZLE.DIAMETER:0.4\n",
         "Creality Ender-3", Sizes{0.4, 0.6}, Types{}, std::nullopt, std::nullopt},
        {"a head that declares nothing", "G28\nG1 X5 Y5\n", "", Sizes{}, Types{}, std::nullopt,
         std::nullopt},
        {"Orca's flow types, in order",
         "; nozzle_volume_type = Standard,High Flow,Standard,Standard\n", "", Sizes{},
         Types{"standard", "high_flow", "standard", "standard"}, std::nullopt, std::nullopt},
        {"a list of names nobody knows says nothing", "; nozzle_volume_type = Turbo,Turbo\n", "",
         Sizes{}, Types{}, std::nullopt, std::nullopt},
        {"an empty first entry keeps its place", "; nozzle_volume_type = ,High Flow\n", "", Sizes{},
         Types{"", "high_flow"}, std::nullopt, std::nullopt},
        {"the last value of a repeated key wins",
         "; nozzle_volume_type = Standard\n; nozzle_volume_type = High Flow\n", "", Sizes{},
         Types{"high_flow"}, std::nullopt, std::nullopt},
    }));
    INFO(row.name);
    const FitHeadFacts facts = fit_head_facts(row.head);
    CHECK(facts.printer_model == row.model);
    CHECK(facts.nozzle_diameters == row.sizes);
    CHECK(facts.nozzle_volume_types == row.types);
    CHECK(facts.max_hotend_temp == row.hotend);
    CHECK(facts.max_bed_temp == row.bed);
}

TEST_CASE("the plugin's record wins field by field; the screen's reads fill the rest",
          "[plugin_fitcheck]") {
    using Types = std::vector<std::string>;
    FitHeadFacts head;
    head.printer_model = "From Head";
    head.nozzle_diameters = {0.6};
    head.max_hotend_temp = 250.0;
    head.max_bed_temp = 60.0;
    FileMetadata md;
    md.first_layer_extr_temp = 260.0;
    md.first_layer_bed_temp = 55.0;
    md.nozzle_diameter = 0.8;
    md.filament_volume_types = {"standard", "high_flow"};
    const FitBox preview = box(1, 2, 0.2, 100, 110, 30);

    const FitFile read = fit_file_from_sources(std::nullopt, &head, md, preview, {0, 2});
    REQUIRE(read.print.has_value());
    CHECK(read.print->max[1] == std::optional<double>(110.0));
    CHECK_FALSE(read.travel.has_value());
    CHECK(read.max_hotend_temp == std::optional<double>(260.0)); // the hotter source
    CHECK(read.max_bed_temp == std::optional<double>(60.0));
    CHECK(read.printer_model == "From Head");
    CHECK(read.nozzle_diameters == std::vector<double>{0.6});
    CHECK(read.tools == std::set<int>{0, 2});

    FitFile record;
    record.travel = box(-5, 0, 0, 230, 200, 40);
    record.max_hotend_temp = 210.0;
    record.max_bed_temp = 50.0;
    record.printer_model = "From Record";
    record.nozzle_diameters = {0.4};
    record.tools = {0};
    const FitFile f = fit_file_from_sources(record, &head, md, preview, {});
    CHECK_FALSE(f.print.has_value()); // the preview's box does not stand beside travel
    REQUIRE(f.travel.has_value());
    CHECK(f.travel->min[0] == std::optional<double>(-5.0));
    CHECK(f.max_hotend_temp == std::optional<double>(210.0));
    CHECK(f.max_bed_temp == std::optional<double>(50.0));
    CHECK(f.printer_model == "From Record");
    CHECK(f.nozzle_diameters == std::vector<double>{0.4});
    CHECK(f.tools == std::set<int>{0});

    // With no head, the metadata's single nozzle; a fork's per-extruder list beats it.
    const auto sizes = [&md] {
        return fit_file_from_sources(std::nullopt, nullptr, md, std::nullopt, {}).nozzle_diameters;
    };
    CHECK(sizes() == std::vector<double>{0.8});
    md.nozzle_diameter_list = {0.4, 0.6};
    CHECK(sizes() == std::vector<double>{0.4, 0.6});

    // Flow types: a record that names a known one, else the head, else the metadata.
    const struct {
        Types record, head, expected;
    } rows[] = {
        {{}, {}, {"standard", "high_flow"}},
        {{}, {"high_flow", "high_flow"}, {"high_flow", "high_flow"}},
        {{"", ""}, {"high_flow", "standard"}, {"high_flow", "standard"}},
        {{"standard"}, {"high_flow"}, {"standard"}},
    };
    for (const auto& row : rows) {
        CAPTURE(row.record, row.head);
        record.nozzle_volume_types = row.record;
        head.nozzle_volume_types = row.head;
        CHECK(fit_file_from_sources(record, &head, md, std::nullopt, {}).nozzle_volume_types ==
              row.expected);
    }
}

TEST_CASE("a record's bounds and header reach the fit check", "[plugin_fitcheck]") {
    const json result = {
        {"status", "ready"},
        {"analysis",
         {{"schema", 1},
          {"filename", "part.gcode"},
          {"tools", json::array({json{{"tool", 1}}, json{{"tool", 0}}})},
          {"bounds",
           {{"print", {{"min", {10.0, 10.0, 0.2}}, {"max", {200.0, 190.0, 20.0}}}},
            {"travel", {{"min", {0.0, -2.0, nullptr}}, {"max", {221.0, 200.0, nullptr}}}},
            {"max_hotend_temp", 245.0},
            {"max_bed_temp", nullptr}}},
          {"header",
           {{"printer_model", "Voron 0.2"},
            {"nozzle_diameters", {0.4, "x"}},
            {"bed", nullptr},
            {"filament_types", json::array()}}}}}};
    const FileAnalysisReply reply = parse_file_analysis_reply(result);
    REQUIRE(reply.record.has_value());
    const FitFile& fit = reply.record->fit;
    REQUIRE(fit.travel.has_value());
    CHECK(fit.travel->min[1] == std::optional<double>(-2.0));
    CHECK_FALSE(fit.travel->max[2].has_value());
    REQUIRE(fit.print.has_value());
    CHECK(fit.print->max[0] == std::optional<double>(200.0));
    CHECK(fit.max_hotend_temp == std::optional<double>(245.0));
    CHECK_FALSE(fit.max_bed_temp.has_value());
    CHECK(fit.printer_model == "Voron 0.2");
    CHECK(fit.nozzle_diameters == std::vector<double>{0.4});
    CHECK(fit.tools == std::set<int>{0, 1});

    FileStartFacts facts;
    apply_file_analysis(facts, *reply.record);
    REQUIRE(facts.fit_record.has_value());
    PrintStartContext ctx;
    fill_file_context(ctx, facts);
    REQUIRE(ctx.fit_file.travel.has_value());
    CHECK(ctx.fit_file.travel->max[0] == std::optional<double>(221.0));
    const auto findings = check_fit(fit_machine_from_settings(kSettings), ctx.fit_file);
    REQUIRE(findings.size() == 3);
    CHECK((findings[0].axis + findings[0].side) == "xmax");
    CHECK((findings[1].axis + findings[1].side) == "ymin");
    CHECK(findings[2].kind == FitKind::TooManyTools); // tools 0 and 1 on one extruder
}

TEST_CASE("a printer is judged on the tools a file sends, else on the filaments it uses",
          "[plugin_fitcheck][2207][2236]") {
    using Verdict = CheckResult::Verdict;
    struct Row {
        const char* name;
        std::set<int> used;
        const char* sends; // the record's commanded_tools; nullptr: it does not say
        bool macros;       // tools selected by macro
        bool unreadable;   // a .3mf plate, whose lines nothing here can read
        int extruders;
        Verdict verdict;
    };
    const Row row = GENERATE(values<Row>({
        {"sends no T", {0, 1}, "[]", false, false, 1, Verdict::Pass},
        {"sends only T0", {0, 1}, "[0]", false, false, 1, Verdict::Pass},
        {"sends T0 and T1", {0, 1}, "[0,1]", false, false, 1, Verdict::Block},
        {"selects tools by macro", {0, 1}, "[]", true, false, 1, Verdict::Block},
        {"does not say, two filaments", {0, 3}, nullptr, false, false, 1, Verdict::Block},
        {"one filament, sliced on filament 4", {3}, nullptr, false, false, 1, Verdict::Pass},
        {"two filaments, lines unreadable", {0, 1}, nullptr, false, true, 1, Verdict::Warn},
        {"unreadable, but a read says", {0, 1}, "[0,1]", false, true, 1, Verdict::Block},
        {"past the last, tools enough", {1, 3}, nullptr, false, false, 2, Verdict::Warn},
    }));
    INFO(row.name);
    json tools = json::array();
    for (int tool : row.used) {
        tools.push_back(json{{"tool", tool}});
    }
    json analysis = {{"schema", 1}, {"filename", "swap.gcode"}, {"tools", tools}};
    if (row.sends) {
        analysis["commanded_tools"] = json::parse(row.sends, nullptr, false);
        analysis["manual_change_tools"] = json::array({1});
        analysis["tool_select_macros"] = row.macros;
    }
    const FileAnalysisReply reply =
        parse_file_analysis_reply(json{{"status", "ready"}, {"analysis", analysis}});
    REQUIRE(reply.record.has_value());
    FileStartFacts facts;
    apply_file_analysis(facts, *reply.record);
    PrintStartContext ctx;
    fill_file_context(ctx, facts);
    ctx.fit_file.sent_unreadable = row.unreadable;
    json settings = kSettings;
    if (row.extruders == 2) {
        settings["extruder1"] = {{"max_temp", 300.0}, {"nozzle_diameter", 0.4}};
    }
    ctx.fit_machine = fit_machine_from_settings(settings);

    const CheckResult r = gate_fit_check(ctx);
    CHECK(r.verdict == row.verdict);
    if (row.verdict == Verdict::Warn) {
        CHECK_FALSE(r.proceed_label.empty());
    }
    if (row.verdict == Verdict::Block) { // the block names the highest tool
        CHECK(r.body.find("T" + std::to_string(*row.used.rbegin())) != std::string::npos);
    }
}

// The gate

TEST_CASE("the gate blocks, asks or passes on a finding, and names only what counts",
          "[plugin_fitcheck]") {
    using Verdict = CheckResult::Verdict;
    struct Row {
        const char* name;
        double travel_x; // 0: the file declares no travel
        double nozzle;   // 0: the file declares no nozzle
        const char* model;
        FitSeverity worst;
        Verdict verdict;
        const char* named;
        const char* unnamed;
    };
    const Row row = GENERATE(values<Row>({
        {"over travel, and another nozzle", 230, 0.6, "", FitSeverity::Block, Verdict::Block, "230",
         "nozzle"},
        {"another nozzle", 0, 0.6, "", FitSeverity::Warn, Verdict::Warn, "0.6", nullptr},
        {"another model is only shown", 0, 0, "Prusa MK4", FitSeverity::Note, Verdict::Pass,
         nullptr, nullptr},
        {"another model beside a warning", 0, 0.6, "Prusa MK4", FitSeverity::Warn, Verdict::Warn,
         "0.6", "Prusa MK4"},
    }));
    INFO(row.name);
    FitFile file;
    if (row.travel_x > 0) {
        file.travel = box(0, 0, 0, row.travel_x, 100, 20);
    }
    if (row.nozzle > 0) {
        file.nozzle_diameters = {row.nozzle};
    }
    file.printer_model = row.model;
    PrintStartContext ctx = ctx_for(file);
    ctx.fit_machine->model = "Voron 0.2";
    const auto findings = check_fit(*ctx.fit_machine, ctx.fit_file);
    CHECK(fit_worst(findings) == std::optional<FitSeverity>(row.worst));
    CHECK_FALSE(fit_findings_text(findings, row.worst).empty());

    const CheckResult r = gate_fit_check(ctx);
    CHECK(r.verdict == row.verdict);
    CHECK(r.proceed_label.empty() == (row.verdict != Verdict::Warn));
    if (row.verdict != Verdict::Pass) {
        CHECK(r.alert == helix::alerts::Alert::FileDoesNotFit);
    }
    if (row.verdict == Verdict::Block) {
        CHECK(r.severity == GateSeverity::Error);
    }
    if (row.named) {
        CHECK(r.body.find(row.named) != std::string::npos);
    }
    if (row.unnamed) {
        CHECK(r.body.find(row.unnamed) == std::string::npos);
    }
}

TEST_CASE("the worst of several findings wins, and none is no severity", "[plugin_fitcheck]") {
    FitFinding note;
    note.severity = FitSeverity::Note;
    FitFinding block;
    block.severity = FitSeverity::Block;
    CHECK_FALSE(fit_worst({}).has_value());
    CHECK(fit_worst({note, block}) == std::optional<FitSeverity>(FitSeverity::Block));
}

TEST_CASE("a file that fits, or a printer whose config is unread, passes", "[plugin_fitcheck]") {
    FitFile fits;
    fits.travel = box(0, 0, 0, 220, 220, 250);
    fits.max_hotend_temp = 300.0;
    CHECK(gate_fit_check(ctx_for(fits)).verdict == CheckResult::Verdict::Pass);

    FitFile over;
    over.max_hotend_temp = 400.0;
    CHECK(gate_fit_check(ctx_for(over, /*with_machine=*/false)).verdict ==
          CheckResult::Verdict::Pass);
}

// The switch

TEST_CASE("the hold is off until switched on, and needs the plugin", "[plugin_fitcheck]") {
    const auto it = std::find_if(
        kPluginSwitchFeatures.begin(), kPluginSwitchFeatures.end(),
        [](const PluginSwitchFeature& f) { return std::string(f.name) == kFitCheckFeature; });
    REQUIRE(it != kPluginSwitchFeatures.end());
    CHECK(it->acts);
    CHECK_FALSE(plugin_feature_opted_in(json::object(), kFitCheckFeature, it->acts));
    CHECK(plugin_switch_mode(false, {}, kFitCheckFeature, kFitCheckMinVersion, false, true) ==
          PluginSwitchMode::NeedsPlugin);
}

// The detail view

namespace {

/// Holds the slow HTTP lane's one worker until release(): a file read queued
/// behind it finishes only when the test says.
class SlowLaneHold {
  public:
    SlowLaneHold() {
        http::HttpExecutor::slow().submit([gate = gate_]() { gate.wait(); });
    }
    ~SlowLaneHold() {
        release();
    }
    SlowLaneHold(const SlowLaneHold&) = delete;
    SlowLaneHold& operator=(const SlowLaneHold&) = delete;

    void release() {
        if (!released_) {
            released_ = true;
            open_.set_value();
        }
    }

  private:
    std::promise<void> open_;
    std::shared_future<void> gate_ = open_.get_future().share();
    bool released_ = false;
};

/// A real panel over the mock API, the printer's config read, with a file
/// whose start G-code heats past this printer's nozzle limit.
class FitDetailFixture : private PrintSelectGlobalStateReset, public PrintSelectPanelFixture {
  public:
    FitDetailFixture() : FitDetailFixture(/*hold_first_read=*/false) {}

    /// @p hold_first_read: the first file's read of its own tools waits on
    /// the slow lane until release_first_read().
    explicit FitDetailFixture(bool hold_first_read)
        : PrintSelectPanelFixture(PrintSelectFilelistHandler::Unregistered,
                                  PrintSelectVisit::Immediate, PrintSelectApi::Mock) {
        set_moonraker_api(api_.get());
        PrinterDiscovery hw;
        hw.parse_objects(json{"extruder"});
        hw.parse_fit_limits(kSettings);
        get_printer_state().set_hardware(hw);
        if (hold_first_read) {
            first_read_.emplace();
        }
        panel_->refresh_files(/*force=*/true);
        drain();
        REQUIRE(panel_->select_file_by_name(file_.name()));
        drain();
        detail = PrintSelectPanelTestAccess::detail_view(*panel_);
        REQUIRE(detail != nullptr);
    }

    ~FitDetailFixture() override {
        release_first_read();
        get_printer_state().set_hardware(PrinterDiscovery{});
        set_moonraker_api(nullptr);
        drain();
    }

    static int severity() {
        return lv_subject_get_int(lv_xml_get_subject(nullptr, "detail_fit_check_severity"));
    }

    static std::string text() {
        return lv_subject_get_string(lv_xml_get_subject(nullptr, "detail_fit_check_text"));
    }

    lv_obj_t* find(const char* name) const {
        lv_obj_t* obj = lv_obj_find_by_name(detail->get_widget(), name);
        REQUIRE(obj != nullptr);
        return obj;
    }

    bool shown(const char* name) const {
        return !lv_obj_is_hidden(find(name));
    }

    /// An Orca plate on filaments 1 and 2 through a manual filament change.
    static std::string swap_plate_archive() {
        const std::string info = R"(<config><plate><metadata key="index" value="1"/>
<filament id="1" type="PLA" color="#FF0000" used_m="1" used_g="3"/>
<filament id="2" type="PLA" color="#00FF00" used_m="1" used_g="3"/>
</plate></config>)";
        return test::stored_zip({{"Metadata/plate_1.gcode", "G1 X1 E1\nM600\nG1 X2 E1\n"},
                                 {"Metadata/slice_info.config", info}});
    }

    /// Select @p archive, a .3mf the printer has no metadata for, until its
    /// plate summary names its tools. The summary is read after the printer
    /// answers; holding that answer opens the detail view first, the order a
    /// loaded machine reaches when the archive read is slow.
    void select_archive_until_its_tools_land(const PlantedGcode& archive) {
        const int metadata_reads = mock_client_.call_count("server.files.metadata");
        mock_client_.defer_next("server.files.metadata");
        panel_->refresh_files(/*force=*/true);
        drain();
        REQUIRE(mock_client_.call_count("server.files.metadata") == metadata_reads + 1);
        REQUIRE(panel_->select_file_by_name(archive.name()));
        drain();
        mock_client_.fire_deferred("server.files.metadata");
        REQUIRE(wait_until([this]() {
            drain();
            return detail->get_tools_used() == std::set<int>{0, 1};
        }));
    }

    void release_first_read() {
        if (first_read_) {
            first_read_->release();
        }
    }

    PlantedGcode file_{"fit_hot.gcode", "",
                       "; printer_model = Voron 0.2\nM104 S320\nM140 S60\nG28\n"};
    ui::PrintSelectDetailView* detail = nullptr;

  private:
    std::optional<SlowLaneHold> first_read_;
};

/// FitDetailFixture whose first file's read of its own tools waits on the
/// slow lane, over an empty tools cache so that read runs at all.
class FitDetailHeldScanFixture : private test::ScopedCacheDir, public FitDetailFixture {
  public:
    FitDetailHeldScanFixture() : FitDetailFixture(/*hold_first_read=*/true) {}

    /// Cover the detail view with another overlay, as a nested one does; the
    /// returned guard takes it off again.
    [[nodiscard]] auto cover_detail() {
        lv_obj_t* cover = lv_obj_create(lv_screen_active());
        NavigationManager::instance().register_overlay_instance(cover, nullptr);
        NavigationManager::instance().push_overlay(cover);
        drain();
        return helix::ScopeExit([]() {
            helix::nav::go_back();
            drain();
        });
    }

    /// Every read the view started, and its answer, has run: both HTTP lanes
    /// idle across a drain.
    bool settled() {
        const auto idle = []() {
            return http::HttpExecutor::slow().inflight() == 0 &&
                   http::HttpExecutor::fast().inflight() == 0;
        };
        drain();
        if (!idle()) {
            return false;
        }
        drain();
        return idle();
    }
};

} // namespace

TEST_CASE_METHOD(FitDetailFixture, "the detail view shows a blocking finding and the gate stops it",
                 "[plugin_fitcheck][print_select]") {
    CHECK(severity() == 3);
    CHECK(text().find("320") != std::string::npos);
    // The card shows, with the blocking icon and not the others.
    CHECK(shown("fit_check_card"));
    CHECK(shown("fit_check_block_icon"));
    CHECK_FALSE(shown("fit_check_warn_icon"));
    CHECK_FALSE(shown("fit_check_note_icon"));
    CHECK(std::string(lv_label_get_text(find("fit_check_label"))) == text());
    CHECK(detail->get_fit_file().max_hotend_temp == std::optional<double>(320.0));

    auto* controller = PrintSelectPanelTestAccess::print_controller(*panel_);
    REQUIRE(controller != nullptr);
    controller->set_file(file_.name(), "", {}, "");
    const PrintStartContext ctx = PrintStartControllerTestAccess::gather(*controller);
    REQUIRE(ctx.fit_machine.has_value());
    CHECK(gate_fit_check(ctx).verdict == CheckResult::Verdict::Block);
}

TEST_CASE_METHOD(FitDetailHeldScanFixture,
                 "a one-extruder printer asks before a .3mf plate printing two filaments",
                 "[plugin_fitcheck][print_select][three_mf]") {
    // On a printer with no metadata for it: the archive names both filaments.
    PlantedGcode swap("Swap.gcode.3mf", "", swap_plate_archive());
    select_archive_until_its_tools_land(swap);

    CHECK(severity() == 2);
    auto* controller = PrintSelectPanelTestAccess::print_controller(*panel_);
    REQUIRE(controller != nullptr);
    controller->set_file(swap.name(), "", {}, "");
    const PrintStartContext ctx = PrintStartControllerTestAccess::gather(*controller);
    REQUIRE(ctx.fit_machine.has_value());
    CHECK(gate_fit_check(ctx).verdict == CheckResult::Verdict::Warn);

    // The first file's read finishing only now does not answer for the plate.
    release_first_read();
    REQUIRE(wait_until([this]() { return settled(); }));
    CHECK(detail->get_tools_used() == std::set<int>{0, 1});
    CHECK(severity() == 2);
}

TEST_CASE_METHOD(FitDetailHeldScanFixture,
                 "the read of the file shown before never answers for a covered view",
                 "[plugin_fitcheck][print_select][three_mf]") {
    const auto covered = cover_detail();
    REQUIRE_FALSE(detail->is_visible());

    PlantedGcode swap("Swap.gcode.3mf", "", swap_plate_archive());
    select_archive_until_its_tools_land(swap);
    release_first_read();
    REQUIRE(wait_until([this]() { return settled(); }));

    CHECK(detail->get_tools_used() == std::set<int>{0, 1});
}

TEST_CASE_METHOD(FitDetailHeldScanFixture,
                 "the read of a file's earlier slice never answers for its new one",
                 "[plugin_fitcheck][print_select]") {
    {
        const auto covered = cover_detail();
        REQUIRE_FALSE(detail->is_visible());
        // Sliced again under the same name, now on two tools.
        const std::string slice = "T0\nG1 X1 E1\nT1\nG1 X2 E1\n";
        {
            std::ofstream out(file_.path(), std::ios::trunc | std::ios::binary);
            out << slice;
        }
        const PrintFileData* row = PrintSelectPanelTestAccess::find_file(*panel_, file_.name());
        REQUIRE(row != nullptr);
        REQUIRE(row->file_size_bytes != slice.size());
        detail->show(file_.name(), "", "PLA", {}, {}, slice.size(), row->modified_timestamp + 1);
        drain();
        release_first_read();
        REQUIRE(wait_until([this]() { return settled(); }));
        // The earlier slice's answer does not count as a read of this one.
        CHECK_FALSE(detail->is_preflight_ready());
    }
    // Uncovered, the view reads the slice it shows.
    CHECK(wait_until([this]() {
        drain();
        return detail->get_tools_used() == std::set<int>{0, 1};
    }));
}

TEST_CASE_METHOD(FitDetailHeldScanFixture,
                 "an open view readies Print for a file shown again and for another one",
                 "[plugin_fitcheck][print_select][three_mf]") {
    release_first_read();
    const auto readies = [this]() {
        return wait_until([this]() {
            drain();
            return detail->is_print_start_ready();
        });
    };
    PlantedGcode swap("Swap.gcode.3mf", "", swap_plate_archive());
    select_archive_until_its_tools_land(swap);
    REQUIRE(readies());
    REQUIRE(panel_->select_file_by_name(swap.name()));
    CHECK(readies());

    PlantedGcode two("two_tools.gcode", "", "T0\nG1 X1 E1\nT2\nG1 X2 E1\n");
    panel_->refresh_files(/*force=*/true);
    drain();
    REQUIRE(panel_->select_file_by_name(two.name()));
    REQUIRE(wait_until([this]() {
        drain();
        return detail->get_tools_used() == std::set<int>{0, 2};
    }));
    // Its fit record and its stop check answer for it, not for the file before.
    CHECK(readies());
}

TEST_CASE_METHOD(FitDetailFixture,
                 "an open view keeps its parse, and is loaded only once a new load lands",
                 "[plugin_fitcheck][print_select]") {
    const auto loads = [this]() {
        return wait_until([this]() {
            drain();
            return detail->is_gcode_loaded();
        });
    };
    // The view's own preview load, started when the fixture selected the file.
    REQUIRE(loads());
    lv_obj_t* viewer = PrintSelectDetailViewTestAccess::gcode_viewer(*detail);
    REQUIRE(ui::gcode_viewer_get_parsed_file(viewer) != nullptr);

    REQUIRE(panel_->select_file_by_name(file_.name()));
    drain();
    CHECK(detail->is_gcode_loaded());
    CHECK(ui::gcode_viewer_get_parsed_file(viewer) != nullptr);

    PrintSelectDetailViewTestAccess::begin_viewer_load(*detail, file_.path());
    CHECK_FALSE(detail->is_gcode_loaded());
    REQUIRE(loads());
    CHECK(ui::gcode_viewer_get_parsed_file(viewer) != nullptr);
}

namespace {

/// Two files that fit by their own G-code, and the plugin's file analysis
/// answering a record only for the first: one heating past the nozzle limit.
class FitRecordFixture : private PrintSelectGlobalStateReset, public PrintSelectPanelFixture {
  public:
    FitRecordFixture()
        : PrintSelectPanelFixture(PrintSelectFilelistHandler::Unregistered,
                                  PrintSelectVisit::Immediate, PrintSelectApi::Mock) {
        set_moonraker_api(api_.get());
        PrinterDiscovery hw;
        hw.parse_objects(json{"extruder"});
        hw.parse_fit_limits(kSettings);
        get_printer_state().set_hardware(hw);
        PluginFeatureEntry entry;
        entry.version = kFileAnalysisMinVersion;
        entry.available = true;
        entry.enabled = true;
        auto& plugin = get_printer_state().plugin_status_state();
        plugin.set_installed(true);
        plugin.set_features({{kFileAnalysisFeature, entry}});
        MoonrakerClientMockTestAccess::set_method_handler(
            mock_client_, kFileAnalysisRpc,
            [](MoonrakerClientMock*, const json& params,
               helix::SharedCallback<void(const json&)> success_cb,
               helix::SharedCallback<void(const MoonrakerError&)>) -> bool {
                const std::string name = params.value("filename", "");
                json result = {{"status", "pending"}};
                if (name == "fit_rec_hot.gcode") {
                    result = {{"status", "ready"},
                              {"analysis",
                               {{"schema", 1},
                                {"filename", name},
                                {"bounds", {{"max_hotend_temp", 320.0}}}}}};
                }
                success_cb(json{{"result", result}});
                return true;
            });
        panel_->refresh_files(/*force=*/true);
        drain();
        detail = PrintSelectPanelTestAccess::detail_view(*panel_);
        REQUIRE(detail != nullptr);
    }

    ~FitRecordFixture() override {
        auto& plugin = get_printer_state().plugin_status_state();
        plugin.set_features({});
        plugin.set_installed(false);
        get_printer_state().set_hardware(PrinterDiscovery{});
        set_moonraker_api(nullptr);
        drain();
    }

    static int severity() {
        return lv_subject_get_int(lv_xml_get_subject(nullptr, "detail_fit_check_severity"));
    }

    PlantedGcode hot_{"fit_rec_hot.gcode", "", "G28\n"};
    PlantedGcode cool_{"fit_rec_cool.gcode", "", "G28\n"};
    ui::PrintSelectDetailView* detail = nullptr;
};

} // namespace

TEST_CASE_METHOD(FitRecordFixture,
                 "the detail view reads the plugin's record, and drops it for the next file",
                 "[plugin_fitcheck][print_select]") {
    REQUIRE(panel_->select_file_by_name(hot_.name()));
    drain();
    // Only the record knows this file heats past the limit.
    CHECK(severity() == 3);

    REQUIRE(panel_->select_file_by_name(cool_.name()));
    drain();
    CHECK(severity() == 0);
}

namespace {

/// Two filaments by the footer's usage; the body sends @p tools between them.
std::string two_filament_file(const std::string& tools_sent) {
    return "G28\n"
           "G1 X10 Y10 Z0.2 F3000\n"
           "G1 X20 Y10 E1.0\n" +
           tools_sent +
           "G1 X20 Y20 E1.0\n"
           "; filament used [mm] = 400.00, 900.00\n"
           "; filament used [g] = 1.20, 2.70\n"
           "; filament_colour = #FF0000;#0000FF\n"
           "; filament_type = PLA;PLA\n";
}

const std::string kManualSwap = two_filament_file("; MANUAL_TOOL_CHANGE T1\nM600\n");
const std::string kToolChange = two_filament_file("T0\nG1 X15 Y15\nT1\n");

/// A one-extruder printer over the mock API with no HelixPrint plugin: the
/// screen reads each file itself.
class FitNoPluginFixture : private test::ScopedCacheDir,
                           private PrintSelectGlobalStateReset,
                           public PrintSelectPanelFixture {
  public:
    FitNoPluginFixture()
        : PrintSelectPanelFixture(PrintSelectFilelistHandler::Unregistered,
                                  PrintSelectVisit::Immediate, PrintSelectApi::Mock) {
        set_moonraker_api(api_.get());
        PrinterDiscovery hw;
        hw.parse_objects(json{"extruder"});
        hw.parse_fit_limits(kSettings);
        get_printer_state().set_hardware(hw);
    }

    ~FitNoPluginFixture() override {
        get_printer_state().set_hardware(PrinterDiscovery{});
        set_moonraker_api(nullptr);
        drain();
    }

    /// Open @p file in the detail view; the card's severity (3 = blocks).
    int open(const PlantedGcode& file) {
        panel_->refresh_files(/*force=*/true);
        drain();
        REQUIRE(panel_->select_file_by_name(file.name()));
        drain();
        auto* detail = PrintSelectPanelTestAccess::detail_view(*panel_);
        REQUIRE(detail != nullptr);
        // Its reads of the file run on worker threads.
        REQUIRE(wait_until([this, detail]() {
            drain();
            return detail->is_print_start_ready();
        }));
        return lv_subject_get_int(lv_xml_get_subject(nullptr, "detail_fit_check_severity"));
    }

    /// The fit gate at Print from the open detail view.
    CheckResult::Verdict start_from_view(const PlantedGcode& file) {
        auto* controller = PrintSelectPanelTestAccess::print_controller(*panel_);
        REQUIRE(controller != nullptr);
        controller->set_file(file.name(), "", {}, "");
        const PrintStartContext ctx = PrintStartControllerTestAccess::gather(*controller);
        REQUIRE(ctx.fit_machine.has_value());
        return gate_fit_check(ctx).verdict;
    }

    /// The fit gate of a start with no detail view (the print queue's facts).
    CheckResult::Verdict start_queued(const PlantedGcode& file) {
        FileStartFactsLoader loader(api_.get());
        std::optional<FileStartFacts> facts;
        loader.load(file.name(), [&facts](FileStartFacts f) { facts = std::move(f); });
        REQUIRE(wait_until([this, &facts]() {
            drain();
            return facts.has_value();
        }));
        PrintStartContext ctx;
        fill_file_context(ctx, *facts);
        ctx.fit_machine = current_fit_machine();
        REQUIRE(ctx.fit_machine.has_value());
        return gate_fit_check(ctx).verdict;
    }
};

} // namespace

TEST_CASE_METHOD(FitNoPluginFixture,
                 "without the plugin a one-extruder printer judges the tools a file sends",
                 "[plugin_fitcheck][2236]") {
    SECTION("a manual filament change prints from the view and from the queue") {
        PlantedGcode file("swap_manual.gcode", "", kManualSwap);
        CHECK(open(file) == 0);
        CHECK(start_from_view(file) != CheckResult::Verdict::Block);
        CHECK(start_queued(file) != CheckResult::Verdict::Block);
    }
    SECTION("a file that sends T0 and T1 is stopped from the view and from the queue") {
        PlantedGcode file("swap_tools.gcode", "", kToolChange);
        CHECK(open(file) == 3);
        CHECK(start_from_view(file) == CheckResult::Verdict::Block);
        CHECK(start_queued(file) == CheckResult::Verdict::Block);
    }
}

TEST_CASE_METHOD(FitNoPluginFixture,
                 "an earlier read of a file leaves the detail view judging what it sends",
                 "[plugin_fitcheck][2236]") {
    PlantedGcode file("swap_earlier.gcode", "", kManualSwap);
    SECTION("a queued start read it first") {
        CHECK(start_queued(file) != CheckResult::Verdict::Block);
    }
    SECTION("a cached read names only the filaments used") {
        FileStartFactsLoader loader(api_.get());
        std::optional<FileStartFacts> facts;
        loader.load(
            file.name(), [&facts](FileStartFacts f) { facts = std::move(f); }, nullptr, nullptr,
            FileRead::MetadataOnly);
        drain();
        REQUIRE(facts.has_value());
        REQUIRE(facts->metadata.has_value());
        tools_used_cache().store(file.name(), file_version_of(facts->metadata), {0, 1});
    }
    CHECK(open(file) == 0);
    CHECK(start_from_view(file) != CheckResult::Verdict::Block);
}

TEST_CASE_METHOD(FitNoPluginFixture,
                 "a read of what a file sends that fails is tried once per open",
                 "[plugin_fitcheck][2236]") {
    PlantedGcode file("swap_unreadable.gcode", "", kManualSwap);
    FileStartFactsLoader loader(api_.get());
    std::optional<FileStartFacts> facts;
    loader.load(
        file.name(), [&facts](FileStartFacts f) { facts = std::move(f); }, nullptr, nullptr,
        FileRead::MetadataOnly);
    drain();
    REQUIRE(facts.has_value());
    tools_used_cache().store(file.name(), file_version_of(facts->metadata), {0, 1});
    // Nowhere to keep a copy: every read of the file fails.
    static_cast<MoonrakerAPIMock&>(*api_).transfers_mock().mock_no_local_copies(true);

    TextLogCapture log;
    CHECK(open(file) == 3); // judged on the filaments it uses
    auto* detail = PrintSelectPanelTestAccess::detail_view(*panel_);
    for (int i = 0; i < 3; ++i) {
        detail->refresh_fit_check();
        drain();
    }
    const std::string text = log.get_captured();
    const std::string attempt = "Reading what " + file.name() + " sends";
    size_t attempts = 0;
    for (size_t at = text.find(attempt); at != std::string::npos; at = text.find(attempt, at + 1)) {
        ++attempts;
    }
    CHECK(attempts == 1);
    CHECK(start_from_view(file) == CheckResult::Verdict::Block);
}
