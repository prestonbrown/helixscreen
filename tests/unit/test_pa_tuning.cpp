// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_print_start_controller.h"

#include "../lvgl_test_fixture.h"
#include "../test_helpers/backend_harness.h"
#include "../test_helpers/registered_backend.h"
#include "ams_backend_snapmaker.h"
#include "core/update_queue.h"
#include "moonraker_api.h"
#include "moonraker_client_mock.h"
#include "pa_tuning.h"
#include "printer_state.h"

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

int count_occurrences(const std::string& haystack, const std::string& needle) {
    int n = 0;
    for (size_t pos = haystack.find(needle); pos != std::string::npos;
         pos = haystack.find(needle, pos + needle.size())) {
        ++n;
    }
    return n;
}

} // namespace

TEST_CASE("K is clamped, sent by extruder name, and ramps by extruder kind", "[pa_tuning]") {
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

    const Ramp dd = default_ramp(ExtruderKind::DirectDrive);
    CHECK(dd.start_k == 0.0f);
    CHECK(dd.end_k == Catch::Approx(0.1f));
    CHECK(dd.bands == 10);
    CHECK(default_ramp(ExtruderKind::Bowden).end_k == Catch::Approx(1.0f));
}

TEST_CASE("a tower layer has its height, band and ramp K", "[pa_tuning]") {
    TowerGeometry g; // 0.25 first, 0.2 layers, 1mm base, 3mm bands
    Ramp r{0.02f, 0.11f, 10};
    // 1 first layer + 5 base layers + 10 bands of 15 layers
    CHECK(layer_count(g, 10) == 156);
    struct Row {
        int layer;
        float z; // 0: not checked
        int band;
        float k;
    };
    // Past the end stays in the last band.
    for (const Row row :
         {Row{1, 0.25f, -1, 0.02f}, Row{2, 0.45f, -1, 0.02f}, Row{6, 0.0f, -1, 0.02f},
          Row{7, 0.0f, 0, 0.02f}, Row{21, 0.0f, 0, 0.02f}, Row{22, 0.0f, 1, 0.03f},
          Row{156, 31.25f, 9, 0.11f}, Row{500, 0.0f, 9, 0.11f}}) {
        CAPTURE(row.layer);
        if (row.z > 0) {
            CHECK(layer_z(g, row.layer) == Catch::Approx(row.z));
        }
        CHECK(band_for_layer(g, 10, row.layer) == row.band);
        CHECK(ramp_k_for_layer(g, r, row.layer) == Catch::Approx(row.k));
    }
    // A single band holds start_k.
    CHECK(ramp_k_for_layer(g, Ramp{0.05f, 0.5f, 1}, 100) == Catch::Approx(0.05f));
}

TEST_CASE("the generated tower reports layers, heats, and never sets K", "[pa_tuning][prime]") {
    TestPrintParams p;
    p.nozzle_temp = 215;
    p.bed_temp = 65;
    p.material = "PETG";
    const std::string gcode = generate_test_gcode(p);
    const int layers = layer_count(p.geometry, p.bands);

    CHECK(gcode.find("SET_PRESSURE_ADVANCE") == std::string::npos);
    CHECK(gcode.find("SET_PRINT_STATS_INFO TOTAL_LAYER=156") != std::string::npos);
    // Every layer, plus the one past the last that marks the end gcode.
    CHECK(count_occurrences(gcode, "SET_PRINT_STATS_INFO CURRENT_LAYER=") == layers + 1);
    CHECK(gcode.find("SET_PRINT_STATS_INFO CURRENT_LAYER=157\n") != std::string::npos);
    CHECK(gcode.find("SET_PRINT_STATS_INFO CURRENT_LAYER=1\n") != std::string::npos);
    CHECK(gcode.find("SET_PRINT_STATS_INFO CURRENT_LAYER=156\n") != std::string::npos);
    CHECK(gcode.find("TEMPERATURE_WAIT SENSOR=heater_bed MINIMUM=63") != std::string::npos);
    CHECK(gcode.find("SET_HEATER_TEMPERATURE HEATER=extruder TARGET=215") != std::string::npos);
    CHECK(gcode.find("TEMPERATURE_WAIT SENSOR=extruder MINIMUM=213") != std::string::npos);
    // No T parameter on a heater command: on lanes it is an error.
    CHECK(gcode.find("M104") == std::string::npos);
    CHECK(gcode.find("M109") == std::string::npos);
    CHECK(gcode.find("G28") != std::string::npos);
    CHECK(gcode.find("; total layer number: 156") != std::string::npos);
    CHECK(gcode.find("; filament_type = PETG") != std::string::npos);
    // Heat goes off at the end.
    CHECK(gcode.rfind("SET_HEATER_TEMPERATURE HEATER=extruder TARGET=0") >
          gcode.rfind("CURRENT_LAYER="));

    // The default file has a prime line; a start macro that purged takes it away.
    TestPrintParams plain;
    const std::string with_prime = generate_test_gcode(plain);
    // The prime line ends in a retract; the tower's own first layer never retracts early.
    CHECK(with_prime.find("G1 E-0.8 F2100") != std::string::npos);
    CHECK(with_prime.find("G1 E0.8 F2100") != std::string::npos);

    plain.skip_prime = true;
    const std::string without = generate_test_gcode(plain);
    CHECK(without.find("G1 E-0.8 F2100") == std::string::npos);
    // Nothing was retracted, so layer 1 has nothing to un-retract.
    CHECK(without.find("G1 E0.8 F2100") == std::string::npos);
    // The tower itself is untouched.
    CHECK(count_occurrences(without, "SET_PRINT_STATS_INFO CURRENT_LAYER=") ==
          count_occurrences(with_prime, "SET_PRINT_STATS_INFO CURRENT_LAYER="));

    // A chosen tool: its extruder heats by name before the tool is selected.
    TestPrintParams head;
    head.tool = 3;
    head.select_head_gcode = "T3";
    head.heater = "extruder2";
    const std::string tooled = generate_test_gcode(head);
    const size_t wait = tooled.find("TEMPERATURE_WAIT SENSOR=extruder2");
    const size_t select = tooled.find("\nT3\n");
    REQUIRE(wait != std::string::npos);
    REQUIRE(select != std::string::npos);
    CHECK(wait < select);
    CHECK(tooled.find("SET_HEATER_TEMPERATURE HEATER=extruder2 TARGET=0") != std::string::npos);

    head.tool = -1;
    head.select_head_gcode.clear();
    const std::string none = generate_test_gcode(head);
    CHECK(none.find("\nT0") == std::string::npos);
    CHECK(none.find("\nT3") == std::string::npos);

    // Centred on the bed and inside it.
    TestPrintParams bed;
    bed.bed_x_min = 0;
    bed.bed_x_max = 300;
    bed.bed_y_min = 0;
    bed.bed_y_max = 200;
    const std::string centred = generate_test_gcode(bed);
    // Outer wall centreline: 20 - 0.225 from centre (150, 100).
    CHECK(centred.find("X129.775 Y79.775") != std::string::npos);
    CHECK(centred.find("X170.225 Y120.225") != std::string::npos);
}

namespace {

struct SessionRig {
    std::vector<float> sent;
    TuningSession session{[this](float k) { sent.push_back(k); }};
    TowerGeometry g;
    Ramp r{0.0f, 0.09f, 10};

    /// Feed a layer change plus the printer echoing back the last command.
    void layer_and_echo(int layer) {
        session.on_layer(layer);
        if (!sent.empty()) {
            session.on_k_reported(sent.back());
        }
    }
};

} // namespace

TEST_CASE("the ramp sends K only when a layer enters a new band", "[pa_tuning][pa_session]") {
    SessionRig rig;
    rig.session.start(rig.g, rig.r, 0.04f);
    CHECK(rig.session.state() == TuningSession::State::Starting);
    CHECK(rig.sent.empty());

    rig.session.on_print_started();
    CHECK(rig.session.state() == TuningSession::State::Printing);
    REQUIRE(rig.sent.size() == 1);
    CHECK(rig.sent[0] == Catch::Approx(0.0f));

    for (int layer = 1; layer <= 21; ++layer) {
        rig.layer_and_echo(layer);
    }
    CHECK(rig.sent.size() == 1); // still band 0
    rig.layer_and_echo(22);
    REQUIRE(rig.sent.size() == 2);
    CHECK(rig.sent[1] == Catch::Approx(0.01f));

    // A print that never reported printing starts on its first layer report.
    SessionRig quiet;
    quiet.session.start(quiet.g, quiet.r, 0.04f);
    quiet.session.on_layer(1);
    CHECK(quiet.session.state() == TuningSession::State::Printing);
    CHECK(quiet.session.layer() == 1);
}

TEST_CASE("a print that ends before any layer is void", "[pa_tuning][pa_session]") {
    SessionRig rig;
    rig.session.start(rig.g, rig.r, 0.04f);
    rig.session.on_print_started();
    rig.session.on_print_ended();
    CHECK(rig.session.state() == TuningSession::State::Idle);
    // The start K it sent is taken back.
    CHECK(rig.sent.back() == Catch::Approx(0.04f));
}

TEST_CASE("nudges and picks outside their state do nothing", "[pa_tuning][pa_session]") {
    SessionRig rig;
    rig.session.nudge(0.01f);
    CHECK(rig.sent.empty());
    CHECK_FALSE(rig.session.pick_band(0));
    rig.session.keep_current();
    CHECK_FALSE(rig.session.result());
    rig.session.on_layer(5);
    CHECK(rig.session.layer() == 0);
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

TEST_CASE("the tower calls the printer's start macro with the parameters it reads",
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
        {"PRINT_START", {"MESH"}, 60, 215, "", "PRINT_START"},
        {"PRINT_START",
         {"BED", "EXTRUDER", "MATERIAL"},
         60,
         205,
         "PLA",
         "PRINT_START BED=60 EXTRUDER=205 MATERIAL=PLA"},
        {"START_PRINT", {"FILAMENT_TYPE"}, 60, 205, "PETG-CF", "START_PRINT FILAMENT_TYPE=PETG-CF"},
        {"PRINT_START", {"BED"}, 60, 205, "PLA", "PRINT_START BED=60"},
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
        {"PRINT_START",
         {"BED", "EXTRUDER", "MATERIAL"},
         60,
         205,
         "PLA;x",
         "PRINT_START BED=60 EXTRUDER=205"},
    };
    for (const Row& row : rows) {
        INFO(row.call << " from " << row.material);
        MachineSetup m;
        m.bed_temp = row.bed;
        m.nozzle_temp = row.nozzle;
        m.material = row.material;
        m.macros = pick_machine_macros(kStart, kEnd, lookup({{row.macro, row.params}}));
        CHECK(start_macro_call(m) == row.call);
        CHECK(m.macros.end.empty());
    }

    // From the macro's own text: which reads are the temperature and which the tool, and
    // what the macro cannot run without.
    struct Template {
        const char* gcode;
        int start_tool;
        const char* call;
        const char* unfilled;
    };
    const Template templates[] = {
        // QIDI Plus 4: EXTRUDER is the first tool, HOTEND the temperature.
        {"{% set bedtemp = params.BED|int %}\n{% set hotendtemp = params.HOTEND|int %}\n"
         "{% set chambertemp = params.CHAMBER|default(0)|int %}\n"
         "{% set extruder = params.EXTRUDER|default(0)|int %}",
         2, "PRINT_START BED=60 HOTEND=210 EXTRUDER=2", ""},
        // QIDI Q2, and nothing says which tool: the macro's default stands.
        {"{% set b = params.get('BED')|int %}{% set h = params.get('HOTEND')|int %}\n"
         "{% set c = params.get('CHAMBER', 0)|int %}{% set e = params.get('EXTRUDER', 0)|int %}",
         -1, "PRINT_START BED=60 HOTEND=210", ""},
        {"M190 S{params.BED_TEMP}\nM109 S{params.EXTRUDER|default(0)|int}", 1,
         "PRINT_START BED_TEMP=60 EXTRUDER=210", ""},
        {"M140 S{params.BED|int}\nM104 S{params.TOOL_TEMP|int}\nT{params.TOOL|int}", -1,
         "PRINT_START BED=60 TOOL_TEMP=210 TOOL=0", ""},
        // Both spellings are read with no default, so both go.
        {"M140 S{params.BED_TEMP}\n_WAIT BED={params.BED}", -1, "PRINT_START BED_TEMP=60 BED=60",
         ""},
        {"M117 {params.LAYERS|int}", -1, "PRINT_START", "LAYERS"},
        {"{% set size = params.SIZE %}\nG1 X{size * 2}", -1, "PRINT_START", "SIZE"},
        // Not sure to fail: only a run that needs the value reads it.
        {"{% set s = params.SOAK|int if params.SOAK else 0 %}G4 P{s}", -1, "PRINT_START", ""},
        {"{% set s = params.SOAK %}G4 P{s|int if s else 3}", -1, "PRINT_START", ""},
        {"{% if printer.idle %}G4 P{params.SOAK|int}{% endif %}", -1, "PRINT_START", ""},
        {"{% if params.X|length > 0 %}G1 X{params.X|int}{% endif %}", -1, "PRINT_START", ""},
        {"{% if 'A' not in params and 'B' not in params %}{action_raise_error('A or B')}{% endif "
         "%}",
         -1, "PRINT_START", ""},
        {"{% if printer.idle and params.X|int > 1 %}G28{% endif %}\nMESH A={params.X}", -1,
         "PRINT_START", ""},
        // A temperature under a tool's name, and a diameter under the nozzle's.
        {"{% set t = params.TOOL|default(210)|int %}", 2, "PRINT_START", ""},
        {"M109 S{params.EXTRUDER|default(0)|int}\n{% set d = params.NOZZLE|default(0.4) %}", 2,
         "PRINT_START EXTRUDER=210", ""},
        {"{% if not 'AREA' in params %}{action_raise_error('AREA')}{% endif %}", -1, "PRINT_START",
         "AREA"},
        // Checked before it is used, or only shown.
        {"{% if params.LAYERS %}G1 Z{params.LAYERS|int}{% endif %}\nM117 Hi {params.WHO}", -1,
         "PRINT_START", ""},
        {"{% set size = params.SIZE %}{% if size is defined %}G1 X{size}{% endif %}", -1,
         "PRINT_START", ""},
    };
    for (const Template& t : templates) {
        INFO(t.gcode);
        const auto params = [&t](const std::string& name) {
            return name == "PRINT_START" ? std::optional(helix::parse_macro_params(t.gcode))
                                         : std::nullopt;
        };
        MachineSetup m;
        m.start_tool = t.start_tool;
        m.macros = pick_machine_macros(kStart, kEnd, params);
        CHECK(start_macro_call(m) == t.call);
        CHECK(m.macros.unfilled_param == t.unfilled);
    }

    // A printer's own commands win over its macros, each on its own.
    PrintCommands entry;
    entry.start = "WARM B={bed_temp} N={nozzle_temp} C={chamber_temp}\n"
                  "GO T={tool} M={material} X={x_min}:{x_max} Y={y_min}:{y_max}";
    entry.filament_change = "SWAP TO={tool}";
    MachineSetup own;
    own.material = "PLA Matte";
    own.start_tool = 1;
    own.covers = {10.0f, 20.0f, 30.0f, 40.0f};
    own.macros = choose_print_commands(entry, kStart, kEnd,
                                       lookup({{"PRINT_START", {"BED"}}, {"PRINT_END", {}}}));
    const auto ready = machine_ready_lines(own);
    REQUIRE(ready.size() > 3);
    CHECK(ready[1] == "WARM B=60 N=210 C=0");
    CHECK(ready[2] == "GO T=1 M=PLA X=10.0:20.0 Y=30.0:40.0");
    CHECK(std::find(ready.begin(), ready.end(), "G28") == ready.end());
    CHECK(filament_change_lines(own, 3).front() == "SWAP TO=3");
    CHECK(machine_finish_lines(own).front() == "PRINT_END");
    CHECK(unknown_placeholder(entry).empty());
    entry.end = "BYE {speed}";
    CHECK(unknown_placeholder(entry) == "{speed}");
    entry.end = "BYE T={tool";
    CHECK(unknown_placeholder(entry) == "{tool");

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

TEST_CASE("the tower starts through the start macro and ends through the end macro",
          "[pa_tuning][pa_macros]") {
    TestPrintParams p;
    p.bed_temp = 60;
    p.nozzle_temp = 215;
    p.macros = MachineMacros{"PRINT_START",
                             {{"BED_TEMP", StartArg::Bed}, {"EXTRUDER_TEMP", StartArg::Nozzle}},
                             "PRINT_END"};
    const std::string gcode = generate_test_gcode(p);
    CHECK(gcode.find("\nPRINT_START BED_TEMP=60 EXTRUDER_TEMP=215\n") != std::string::npos);
    CHECK(gcode.find("\nG28\n") == std::string::npos);
    // The macro heats in its own order: nothing heats before it.
    CHECK(gcode.find("SET_HEATER_TEMPERATURE") > gcode.find("PRINT_START"));
    CHECK(gcode.find("M140 S60") > gcode.find("PRINT_START"));
    CHECK(gcode.find("\nPRINT_END\n") != std::string::npos);
    // The cooldown still follows the end macro.
    CHECK(gcode.rfind("TARGET=0") > gcode.find("\nPRINT_END\n"));

    SECTION("a macro that takes no temperatures gets the heaters started first") {
        p.macros = MachineMacros{"PRINT_START", {}, ""};
        const std::string bare = generate_test_gcode(p);
        CHECK(bare.find("SET_HEATER_TEMPERATURE HEATER=extruder TARGET=215") <
              bare.find("\nPRINT_START\n"));
    }
    SECTION("a macro that reads the material gets the tower's") {
        p.macros.start_params.push_back({"MATERIAL", StartArg::Material});
        p.material = "PLA";
        CHECK(generate_test_gcode(p).find(
                  "\nPRINT_START BED_TEMP=60 EXTRUDER_TEMP=215 MATERIAL=PLA\n") !=
              std::string::npos);
    }
    SECTION("no start macro homes and heats itself") {
        p.macros = MachineMacros{};
        const std::string plain = generate_test_gcode(p);
        CHECK(plain.find("\nG28\n") != std::string::npos);
        CHECK(plain.find("M140 S60") < plain.find("\nG28\n"));
    }
}

TEST_CASE("the end gcode restores the original K before the end macro", "[pa_tuning]") {
    TestPrintParams p;
    p.heater = "extruder1";
    p.restore_k = 0.045f;
    p.macros.end = "PRINT_END";
    const std::string gcode = generate_test_gcode(p);
    const size_t restore = gcode.find("SET_PRESSURE_ADVANCE EXTRUDER=extruder1 ADVANCE=0.0450");
    REQUIRE(restore != std::string::npos);
    CHECK(restore > gcode.find("CURRENT_LAYER=157"));
    CHECK(restore < gcode.find("\nPRINT_END\n"));

    p.restore_k.reset();
    CHECK(generate_test_gcode(p).find("SET_PRESSURE_ADVANCE") == std::string::npos);
}

TEST_CASE("the printable area keeps the tower on the plate", "[pa_tuning][pa_area]") {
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
        TestPrintParams p;
        p.bed_x_min = a->x_min;
        p.bed_x_max = a->x_max;
        p.bed_y_min = a->y_min;
        p.bed_y_max = a->y_max;
        CHECK(generate_test_gcode(p).find("Y-65.711") != std::string::npos);
    }
    SECTION("no axes, no area") {
        CHECK_FALSE(printable_area(AreaSources{}));
    }
}

TEST_CASE("fit_bands merges the closest neighbours and keeps late nudges", "[pa_tuning]") {
    std::vector<Band> bands;
    for (int i = 0; i < 6; ++i) {
        bands.push_back(Band{i * 10 + 1, i * 10 + 10, i * 2.0f, i * 2.0f + 2.0f, 0.01f * i});
    }
    bands.push_back(Band{61, 62, 12.0f, 12.4f, 0.051f}); // a late nudge, close to its neighbour
    bands.push_back(Band{63, 70, 12.4f, 14.0f, 0.090f});
    const auto fitted = fit_bands(bands, 7);
    REQUIRE(fitted.size() == 7);
    // 0.050 and 0.051 merged, taking the taller band's K; the last stays.
    CHECK(fitted[5].value == Catch::Approx(0.05f));
    CHECK(fitted[5].last == 62);
    CHECK(fitted.back().value == Catch::Approx(0.09f));
    CHECK(fit_bands(bands, 100).size() == bands.size());
    CHECK(fit_bands(bands, 0).empty());
}

TEST_CASE("a newly active spool targets the extruder its tool holds", "[pa_tuning]") {
    const std::vector<SpoolOnExtruder> mounted = {{7, "extruder"}, {9, "extruder2"}};
    CHECK(extruder_for_spool(9, mounted, "extruder") == "extruder2");
    CHECK(extruder_for_spool(4, mounted, "extruder1") == "extruder1");
    CHECK(extruder_for_spool(0, {{0, "extruder3"}}, "extruder") == "extruder");
}

TEST_CASE("at the end of the tower the restore is not logged and nothing more is sent",
          "[pa_tuning][pa_session]") {
    SessionRig rig;
    rig.session.start(rig.g, rig.r, 0.04f);
    rig.session.on_print_started();
    for (int layer = 1; layer <= 156; ++layer) {
        rig.layer_and_echo(layer);
    }
    // One status frame carries the end gcode's restore and its layer marker,
    // and the extruder is parsed before print_stats: K first, then the layer.
    rig.session.on_k_reported(0.04f);
    rig.session.on_layer(157);
    const size_t sent = rig.sent.size();
    CHECK_FALSE(rig.session.nudge(0.01f));
    CHECK(rig.sent.size() == sent);
    // A later report of the restore is not logged either.
    rig.session.on_k_reported(0.04f);
    rig.session.on_print_ended();
    REQUIRE(rig.session.state() == TuningSession::State::Picking);
    CHECK(rig.session.bands().back().value == Catch::Approx(0.09f));
    CHECK(rig.session.ending_k() == Catch::Approx(0.09f));

    // A nudge back to the original while the top layer prints is sent and logged.
    SessionRig top;
    top.session.start(top.g, top.r, 0.04f);
    top.session.on_print_started();
    top.layer_and_echo(156);
    REQUIRE(top.session.nudge(0.04f - 0.09f));
    top.session.on_k_reported(0.04f);
    CHECK(top.session.bands().back().value == Catch::Approx(0.04f));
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
        "helix_pa_tuning.gcode", {2}, {{2, 2}}, []() {}, []() {});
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
