// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_print_start_controller.h"

#include "../lvgl_test_fixture.h"
#include "../test_helpers/backend_harness.h"
#include "../test_helpers/registered_backend.h"
#include "../test_helpers/scoped_macros_read.h"
#include "ams_backend_snapmaker.h"
#include "core/update_queue.h"
#include "moonraker_api.h"
#include "moonraker_client_mock.h"
#include "pa_tower_start.h"
#include "pa_tuning.h"
#include "printer_state.h"

#include <algorithm>
#include <map>
#include <string>
#include <utility>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using namespace helix::pa;
using namespace helix;
using namespace helix::tuning;

namespace {

std::string file_text(const std::vector<std::string>& lines) {
    std::string out = "\n";
    for (const auto& l : lines) {
        out += l + "\n";
    }
    return out;
}

} // namespace

TEST_CASE("K is clamped and sent by extruder name", "[pa_tuning]") {
    const std::pair<float, float> clamps[] = {{-0.01f, kMinK},
                                              {0.042f, 0.042f},
                                              {5.0f, kMaxK},
                                              {std::numeric_limits<float>::quiet_NaN(), kMinK}};
    for (const auto& [in, out] : clamps) {
        CAPTURE(in);
        CHECK(clamp_k(in) == Catch::Approx(out));
    }
    CHECK(set_pa_gcode("extruder", 0.042f) ==
          "SET_PRESSURE_ADVANCE EXTRUDER=extruder ADVANCE=0.0420");
    CHECK(set_pa_gcode("extruder1", 0.5f) ==
          "SET_PRESSURE_ADVANCE EXTRUDER=extruder1 ADVANCE=0.5000");
    // A runaway value is clamped before it reaches the printer.
    CHECK(set_pa_gcode("extruder", -1.0f) ==
          "SET_PRESSURE_ADVANCE EXTRUDER=extruder ADVANCE=0.0000");
}

TEST_CASE("the Moonraker record keeps every filament and extruder it has seen", "[pa_tuning]") {
    SavedK first;
    first.k = 0.04213f;
    first.extruder = "extruder";
    first.material = "PLA";
    first.filament_id = 7;
    first.updated = "2026-10-16T20:00:00Z";
    auto rec = merge_moonraker_record(nullptr, first);
    CHECK(rec["version"] == 1);
    CHECK(rec["last"]["k"].get<double>() == Catch::Approx(0.0421));
    CHECK(rec["filaments"]["7"]["material"] == "PLA");
    CHECK(rec["extruders"]["extruder"]["k"].get<double>() == Catch::Approx(0.0421));

    SavedK second;
    second.k = 0.5f;
    second.extruder = "extruder1";
    rec = merge_moonraker_record(rec, second);
    CHECK(rec["last"]["extruder"] == "extruder1");
    // No filament: nothing new under filaments, and the old entry survives.
    CHECK(rec["filaments"].size() == 1);
    CHECK(rec["filaments"]["7"]["k"].get<double>() == Catch::Approx(0.0421));
    CHECK(rec["extruders"].size() == 2);

    // Garbage in the key is replaced, not merged into.
    CHECK(merge_moonraker_record("junk", second)["last"]["k"].get<double>() == Catch::Approx(0.5));
}

namespace {

/// Each param is "NAME", or "NAME|default" for one the macro reads with a default.
MacroParamsLookup lookup(std::map<std::string, std::vector<std::string>> macros) {
    return [macros](const std::string& name) -> std::optional<std::vector<helix::MacroParam>> {
        auto it = macros.find(name);
        if (it == macros.end()) {
            return std::nullopt;
        }
        std::vector<helix::MacroParam> params;
        for (const auto& spec : it->second) {
            const auto bar = spec.find('|');
            helix::MacroParam p;
            p.name = spec.substr(0, bar);
            if (bar != std::string::npos) {
                p.default_value = spec.substr(bar + 1);
            }
            params.push_back(p);
        }
        return params;
    };
}

const std::vector<std::string> kStart = {"PRINT_START", "START_PRINT"};
const std::vector<std::string> kEnd = {"PRINT_END", "END_PRINT"};

} // namespace

TEST_CASE("a test print calls the printer's start macro with the parameters it reads",
          "[pa_tuning][pa_macros]") {
    struct Row {
        const char* macro;
        std::vector<std::string> params;
        int bed, nozzle;
        const char* material;
        const char* call;
    };
    const Row rows[] = {
        {"START_PRINT",
         {"BED", "EXTRUDER", "CHAMBER"},
         60,
         215,
         "",
         "START_PRINT BED=60 EXTRUDER=215 CHAMBER=0"},
        // A chamber target the macro defaults keeps its own default.
        {"PRINT_START",
         {"BED", "EXTRUDER", "CHAMBER|45"},
         100,
         250,
         "",
         "PRINT_START BED=100 EXTRUDER=250"},
        {"PRINT_START",
         {"BED", "EXTRUDER", "MATERIAL"},
         60,
         205,
         "PLA",
         "PRINT_START BED=60 EXTRUDER=205 MATERIAL=PLA"},
        {"START_PRINT", {"FILAMENT_TYPE"}, 60, 205, "PETG-CF", "START_PRINT FILAMENT_TYPE=PETG-CF"},
        // A material a gcode parameter cannot carry is left out.
        {"PRINT_START",
         {"BED", "EXTRUDER", "MATERIAL"},
         60,
         205,
         "",
         "PRINT_START BED=60 EXTRUDER=205"},
        {"PRINT_START",
         {"BED", "EXTRUDER", "MATERIAL"},
         60,
         205,
         "PLA Matte",
         "PRINT_START BED=60 EXTRUDER=205"},
    };
    for (const Row& row : rows) {
        INFO(row.call << " from " << row.material);
        MachineSetup m{row.nozzle, row.bed};
        m.material = row.material;
        m.macros = pick_machine_macros(kStart, kEnd, lookup({{row.macro, row.params}}));
        CHECK(start_macro_call(m) == row.call);
        CHECK(m.macros.end.empty());
    }

    // From the macro's own text: its call, then the parameter no test print can fill.
    const std::array<const char*, 3> templates[] = {
        // QIDI Plus 4 and Q2: EXTRUDER is the first tool, HOTEND the temperature.
        {"{% set b = params.BED|int %}{% set h = params.HOTEND|int %}"
         "{% set e = params.EXTRUDER|default(0)|int %}",
         "S BED=60 HOTEND=210 EXTRUDER=2", ""},
        {"{% set b = params.get('BED')|int %}{% set h = params.get('HOTEND')|int %}"
         "{% set e = params.get('EXTRUDER', 0)|int %}",
         "S BED=60 HOTEND=210 EXTRUDER=2", ""},
        // A temperature under a tool's name, and a diameter under the nozzle's.
        {"{% set t = params.TOOL|default(210)|int %}", "S", ""},
        {"M109 S{params.EXTRUDER|default(0)|int}\n{% set d = params.NOZZLE|default(0.4) %}",
         "S EXTRUDER=210", ""},
        {"{% set size = params.SIZE %}\nG1 X{size * 2}", "S", "SIZE"},
        // Not sure to fail: only a run that needs the value reads it.
        {"{% set s = params.X|int if params.X else 0 %}G4 P{s}", "S", ""},
        {"{% if printer.idle %}G4 P{params.X|int}{% endif %}", "S", ""},
        {"{% if params.X|length > 0 %}G1 X{params.X|int}{% endif %}", "S", ""},
        {"{% if 'A' not in params and 'B' not in params %}{action_raise_error('')}{% endif %}", "S",
         ""},
    };
    MachineSetup own;
    own.start_tool = 2;
    for (const auto& [text, call, unfilled] : templates) {
        INFO(text);
        own.macros = pick_machine_macros({"S"}, {}, [t = text](const std::string&) {
            return std::optional(helix::parse_macro_params(t));
        });
        CHECK(start_macro_call(own) == call);
        CHECK(own.macros.unfilled_param == unfilled);
    }
    // Homing goes first only when the macro and all it calls are seen not to home.
    for (const auto& [body, homes_first] :
         {std::pair{"M117 G28\n# G28", true}, {"PREP", false}, {"UNREAD", false}}) {
        INFO(body);
        const test::ScopedMacrosRead macros(
            {{"gcode_macro PRINT_START", {{"gcode", body}}},
             {"gcode_macro PREP", {{"gcode", "{% if 1 %}G28{% endif %}"}}}},
            {"UNREAD"});
        MachineSetup m;
        helix::ui::add_test_print_commands(m, "");
        const auto lines = machine_ready_lines(m);
        const auto call = std::find(lines.begin(), lines.end(), "PRINT_START");
        REQUIRE(call != lines.end());
        CHECK((std::count(lines.begin(), call, "G28") == 1) == homes_first);
        // Speed and flow factors left by an earlier print are gone once the macro has run.
        CHECK(std::vector<std::string>(lines.end() - 2, lines.end()) ==
              std::vector<std::string>{"M220 S100", "M221 S100"});
    }
    // A purge the start macro always runs stands in for the print's own prime line, unless a
    // filament change the macro was not told of follows it.
    for (const auto& [body, purges] : {std::pair{"{% if 1 %}\nM117\n{% endif %}\nPREP", true},
                                       {"M117 PURGE", false},
                                       {"{% if 0 %}\nPREP\n{% endif %}", false},
                                       {"{% if 0 %}M117{% else %}PREP{% endif %}", false}}) {
        INFO(body);
        const test::ScopedMacrosRead macros({{"gcode_macro PRINT_START", {{"gcode", body}}},
                                             {"gcode_macro PREP", {{"gcode", "LINE_PURGE"}}}},
                                            {});
        MachineSetup m;
        helix::ui::add_test_print_commands(m, "");
        CHECK(open_test_print(m, {}).retracted == !purges);
        PrintOpening lane;
        lane.filament_tool = 1;
        CHECK(open_test_print(m, lane).retracted);
    }
    // A macro that only hands its parameters on is told what the one behind it reads.
    for (const auto& [body, call] :
         {std::pair{"START_PRINT {rawparams}", "PRINT_START BED_TEMP=95 EXTRUDER_TEMP=260"},
          {"START_PRINT", "PRINT_START"}}) {
        const test::ScopedMacrosRead macros(
            {{"gcode_macro PRINT_START", {{"gcode", body}}},
             {"gcode_macro START_PRINT",
              {{"gcode", "M190 S{params.BED_TEMP|default(60)}\n"
                         "M109 S{params.EXTRUDER_TEMP|default(190)}"}}}},
            {});
        MachineSetup m;
        m.bed_temp = 95;
        m.nozzle_temp = 260;
        helix::ui::add_test_print_commands(m, "");
        CHECK(start_macro_call(m) == call);
    }
    // A printer's own start command replaces the macro's, and only that.
    own.macros = choose_print_commands({"GO N={nozzle_temp} T={tool}", "", ""}, kStart, kEnd,
                                       lookup({{"PRINT_START", {"BED"}}, {"PRINT_END", {}}}));
    CHECK(machine_ready_lines(own).at(1) == "GO N=210 T=2");
    CHECK(machine_finish_lines(own).front() == "PRINT_END");
    CHECK(unknown_placeholder({"", "", "BYE T={tool"}) == "{tool");

    CHECK(pick_machine_macros(kStart, kEnd, lookup({{"END_PRINT", {}}})).end == "END_PRINT");
    // The explicit spelling wins when a macro takes both.
    CHECK(pick_machine_macros(kStart, kEnd,
                              lookup({{"PRINT_START", {"BED", "BED_TEMP", "EXTRUDER_TEMP"}}}))
              .start_params.front()
              .name == "BED_TEMP");
    // No macro at all, and no lookup, mean no call.
    CHECK(pick_machine_macros(kStart, kEnd, lookup({})).start.empty());
    CHECK(pick_machine_macros(kStart, kEnd, nullptr).start.empty());
    CHECK(start_macro_call(MachineSetup{}).empty());
}

TEST_CASE("a test print starts through the start macro and ends through the end macro",
          "[pa_tuning][pa_macros]") {
    MachineSetup p;
    p.bed_temp = 60;
    p.nozzle_temp = 215;
    p.macros = MachineMacros{"PRINT_START",
                             {{"BED_TEMP", StartArg::Bed}, {"EXTRUDER_TEMP", StartArg::Nozzle}},
                             "PRINT_END"};
    const std::string ready = file_text(machine_ready_lines(p));
    CHECK(ready.find("\nPRINT_START BED_TEMP=60 EXTRUDER_TEMP=215\n") != std::string::npos);
    CHECK(ready.find("\nG28\n") == std::string::npos);
    // The macro heats in its own order: nothing heats before it.
    CHECK(ready.find("SET_HEATER_TEMPERATURE") > ready.find("PRINT_START"));
    CHECK(ready.find("M140 S60") > ready.find("PRINT_START"));
    const std::string finish = file_text(machine_finish_lines(p));
    REQUIRE(finish.find("\nPRINT_END\n") != std::string::npos);
    // The cooldown still follows the end macro.
    CHECK(finish.rfind("HEATER=extruder TARGET=0") > finish.find("\nPRINT_END\n"));

    SECTION("a macro that takes no temperatures gets the heaters started first") {
        p.macros = MachineMacros{"PRINT_START", {}, ""};
        const std::string bare = file_text(machine_ready_lines(p));
        CHECK(bare.find("SET_HEATER_TEMPERATURE HEATER=extruder TARGET=215") <
              bare.find("\nPRINT_START\n"));
    }
    SECTION("no start macro homes and heats itself") {
        p.macros = MachineMacros{};
        const std::string plain = file_text(machine_ready_lines(p));
        CHECK(plain.find("\nG28\n") != std::string::npos);
        CHECK(plain.find("M140 S60") < plain.find("\nG28\n"));
        CHECK(plain.find("TEMPERATURE_WAIT SENSOR=heater_bed MINIMUM=58") != std::string::npos);
        // No T parameter on a heater command: on lanes it is an error.
        CHECK(plain.find("M104") == std::string::npos);
        CHECK(plain.find("M109") == std::string::npos);
    }
    SECTION("a chosen tool's extruder heats by name before the tool is selected") {
        p.macros = MachineMacros{};
        p.tool = 3;
        p.select_head_gcode = "T3";
        p.heater = "extruder2";
        const std::string tooled = file_text(machine_ready_lines(p));
        const size_t wait = tooled.find("TEMPERATURE_WAIT SENSOR=extruder2");
        REQUIRE(wait != std::string::npos);
        CHECK(tooled.find("\nT3\n") != std::string::npos);
        CHECK(wait < tooled.find("\nT3\n"));
        CHECK(file_text(machine_finish_lines(p))
                  .find("SET_HEATER_TEMPERATURE HEATER=extruder2 TARGET=0") != std::string::npos);
    }
}

TEST_CASE("the printable area keeps a test print on the plate", "[pa_tuning][pa_area]") {
    SECTION("a negative position_min reaching a purge bucket is cut to the plate") {
        AreaSources src;
        src.has_axes = true;
        src.axis_x_min = 0;
        src.axis_x_max = 300;
        src.axis_y_min = -15;
        src.axis_y_max = 305;
        src.has_plate = true;
        src.plate_x_min = 5;
        src.plate_x_max = 295;
        src.plate_y_min = 5;
        src.plate_y_max = 295;
        const auto a = printable_area(src);
        REQUIRE(a);
        CHECK(a->y_min == Catch::Approx(5.0f));
        CHECK(a->x_max == Catch::Approx(295.0f));
    }
    SECTION("a delta uses the square inside its round bed") {
        AreaSources src;
        src.has_axes = true;
        src.axis_x_min = -100;
        src.axis_x_max = 100;
        src.axis_y_min = -100;
        src.axis_y_max = 100;
        src.round_bed = true;
        const auto a = printable_area(src);
        REQUIRE(a);
        CHECK(a->x_max == Catch::Approx(70.71f).epsilon(0.001));
        CHECK(a->y_min == Catch::Approx(-70.71f).epsilon(0.001));
        // The prime line lands inside the circle too.
        PrintOpening o;
        o.area = *a;
        CHECK(file_text(open_test_print(MachineSetup{}, o).lines).find("Y-65.711") !=
              std::string::npos);
    }
    SECTION("no axes, no area") {
        CHECK_FALSE(printable_area(AreaSources{}));
    }
}

TEST_CASE("a newly active spool targets the extruder its tool holds", "[pa_tuning]") {
    const std::vector<SpoolOnExtruder> mounted = {{7, "extruder"}, {9, "extruder2"}};
    CHECK(extruder_for_spool(9, mounted, "extruder") == "extruder2");
    CHECK(extruder_for_spool(4, mounted, "extruder1") == "extruder1");
    CHECK(extruder_for_spool(0, {{0, "extruder3"}}, "extruder") == "extruder");
}

#if HELIX_HAS_SNAPMAKER
// A file whose routing is known writes that routing in the pre-print send,
// not the previous job's crossover.
TEST_CASE("a reprint with an explicit routing sends that map", "[pa_tune][preprint]") {
    LVGLTestFixture fx;
    MoonrakerClientMock client{MoonrakerClientMock::PrinterType::VORON_24};
    PrinterState ps;
    ps.init_subjects(false);
    ps.set_klippy_state_sync(KlippyState::READY);
    client.connect("ws://mock/websocket", []() {}, []() {});
    MoonrakerAPI api{client, ps};
    helix::ui::PrintStartController controller{ps, &api};
    test::RegisteredBackend<test::WiredBackend<AmsBackendSnapmaker>> backend;
    REQUIRE(backend->requires_preprint_send());

    controller.initiate_reprint_with_routing(
        "helix_first_layer_coach.gcode", {2}, {{2, 2}}, []() {}, []() {});
    // The reprint reads the file for its pre-print checks first.
    for (int i = 0; i < 8; ++i) {
        helix::ui::UpdateQueue::instance().drain();
    }
    CHECK(client.last_send_script().find(
              "SET_PRINT_EXTRUDER_MAP CONFIG_EXTRUDER=2 MAP_EXTRUDER=2") != std::string::npos);
    client.stop_temperature_simulation();
    client.disconnect();
}
#endif // HELIX_HAS_SNAPMAKER
