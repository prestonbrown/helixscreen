// SPDX-License-Identifier: GPL-3.0-or-later

// When a file's bed temperature may be changed for the plate on the printer:
// each row breaks one of the conditions and the offer must go.

#include "build_plate.h"
#include "gcode_file_modifier.h"
#include "gcode_footer_summary.h"

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using namespace helix::build_plate;
using helix::MacroBedUse;
using helix::gcode::GCodeFileModifier;
using helix::gcode::Modification;

namespace {

constexpr const char* kStart = "START_PRINT EXTRUDER_TEMP=220 BED_TEMP=55 PROCESS=\"0.2 mm Fine\"";

FilePlate sliced_for_smooth_pei() {
    FilePlate file;
    read_plate_setting(file, "curr_bed_type", "High Temp Plate");
    read_plate_setting(file, "support_multi_bed_types", "1");
    read_plate_setting(file, "hot_plate_temp", "50,50");
    read_plate_setting(file, "hot_plate_temp_initial_layer", "55,55");
    read_plate_setting(file, "textured_plate_temp", "60,60");
    read_plate_setting(file, "textured_plate_temp_initial_layer", "65,65");
    return file;
}

/// A file every check passes: Orca's start line and its second-layer M140.
Inputs changeable() {
    Inputs in;
    in.file = sliced_for_smooth_pei();
    in.on_printer = Plate::TexturedPei;
    in.tools_used = {0, 1};
    in.edit_route = EditRoute::Plugin;
    in.max_bed_temp = 120.0;
    in.scan = BedScan{true,
                      240,
                      {{3, "M140 S0", 0},
                       {7, kStart, 0},
                       {90, "M140 S50 ; set bed temperature", 2},
                       {900, "M140 S0", 240}},
                      {"M140", "START_PRINT", "G28", "PRINT_END"}};
    in.macro_use = [](const std::string& command) {
        MacroBedUse use;
        use.kind = MacroBedUse::Kind::NotAMacro;
        if (command == "START_PRINT") {
            use = {MacroBedUse::Kind::Known, true, false, {"BED_TEMP", "EXTRUDER_TEMP"}};
        }
        return use;
    };
    return in;
}

void set_macro(Inputs& in, const std::string& name, MacroBedUse use) {
    in.macro_use = [base = in.macro_use, name, use](const std::string& command) {
        return command == name ? use : base(command);
    };
}

} // namespace

TEST_CASE("the bed change is offered only when every check passes", "[build_plate]") {
    const Check good = check(changeable());
    REQUIRE(good.change);
    CHECK(good.change->temps == BedTemps{65.0, 60.0});
    REQUIRE(good.change->edits.size() == 2);
    CHECK(good.change->edits[0].line_number == 7);
    CHECK(good.change->edits[0].to == 65.0);
    CHECK(good.change->edits[1].line_number == 90);
    CHECK(good.change->edits[1].to == 60.0);

    using Use = MacroBedUse::Kind;
    struct Row {
        const char* name;
        void (*break_it)(Inputs&);
        NoChange why = NoChange::Other;
    };
    // clang-format off
    const Row rows[] = {
        {"no plugin edits", [](Inputs& in) { in.edit_route = EditRoute::None; }},
        {"no plugin", [](Inputs& in) { in.edit_route = EditRoute::PluginMissing; }, NoChange::PluginMissing},
        {"no record", [](Inputs& in) { in.scan.reset(); }},
        {"a cut-short record", [](Inputs& in) { in.scan->complete = false; }},
        {"no layers", [](Inputs& in) { in.scan->layer_count = 0; }},
        {"a start value that is not the plate's",
         [](Inputs& in) { in.scan->lines[1].text = "M190 S60"; }},
        {"a later value that is not the plate's",
         [](Inputs& in) { in.scan->lines[2].text = "M140 S55"; }},
        {"nothing sets the later layers",
         [](Inputs& in) { in.scan->lines.erase(in.scan->lines.begin() + 2); }},
        {"nothing sets the first layer",
         [](Inputs& in) {
             in.scan->lines.erase(in.scan->lines.begin() + 1);
             in.scan->commands.erase("START_PRINT");
         }},
        {"a start macro called with no bed value",
         [](Inputs& in) { in.scan->lines.erase(in.scan->lines.begin() + 1); }, NoChange::MacroBed},
        {"a bed value behind a #",
         [](Inputs& in) { in.scan->lines[1].text = "START_PRINT # BED_TEMP=55"; }},
        {"a bed value inside quotes",
         [](Inputs& in) { in.scan->lines[1].text = "START_PRINT NOTE=\"a BED_TEMP=55\""; }},
        {"an M140 with a #", [](Inputs& in) { in.scan->lines[2].text = "M140 S50 # bed"; }},
        {"M190S55 with no space", [](Inputs& in) { in.scan->lines.push_back({5, "M190S55", 0}); }},
        {"M190 R", [](Inputs& in) { in.scan->lines.push_back({91, "M190 R50", 2}); }},
        {"an unknown bed parameter",
         [](Inputs& in) { in.scan->lines.push_back({4, "PREHEAT SOAK_BED=55", 0}); }},
        {"a bed wait",
         [](Inputs& in) {
             in.scan->lines.push_back({8, "TEMPERATURE_WAIT SENSOR=heater_bed MINIMUM=54", 0});
         }},
        {"two bed values on one line",
         [](Inputs& in) { in.scan->lines[1].text = "START_PRINT BED=55 BED_TEMP=55"; }},
        {"an unreadable start macro", [](Inputs& in) { set_macro(in, "START_PRINT", {}); }, NoChange::MacroBed},
        {"a start command that is no macro",
         [](Inputs& in) { set_macro(in, "START_PRINT", {Use::NotAMacro, false, false, {}}); }, NoChange::MacroBed},
        {"a start macro that ignores the value",
         [](Inputs& in) { set_macro(in, "START_PRINT", {Use::Known, true, false, {"MATERIAL"}}); }, NoChange::MacroBed},
        {"a start macro with its own number",
         [](Inputs& in) { set_macro(in, "START_PRINT", {Use::Known, true, true, {"BED_TEMP"}}); }, NoChange::MacroBed},
        {"another macro heats the bed",
         [](Inputs& in) { set_macro(in, "G28", {Use::Known, true, false, {}}); }, NoChange::MacroBed},
        {"filaments disagree",
         [](Inputs& in) { read_plate_setting(in.file, "textured_plate_temp", "60,70"); }, NoChange::FilamentsDiffer},
        {"not for this plate, on a file cool enough for 0 to be near",
         [](Inputs& in) {
             for (const char* layer : {"", "_initial_layer"}) {
                 read_plate_setting(in.file, std::string("hot_plate_temp") + layer, "25,25");
                 read_plate_setting(in.file, std::string("textured_plate_temp") + layer, "0,0");
             }
             in.scan->lines[1].text = "START_PRINT BED_TEMP=25";
             in.scan->lines[2].text = "M140 S25";
         }},
        {"past the bed's limit on the first layer", [](Inputs& in) { in.max_bed_temp = 62.0; }, NoChange::BedLimit},
        {"past the bed's limit after it",
         [](Inputs& in) {
             read_plate_setting(in.file, "textured_plate_temp", "70,70");
             in.max_bed_temp = 67.0;
             in.edit_route = EditRoute::PluginMissing; // installing it would not help
         }, NoChange::BedLimit},
        {"no known limit", [](Inputs& in) { in.max_bed_temp.reset(); }},
        {"over 30 degrees away",
         [](Inputs& in) { read_plate_setting(in.file, "textured_plate_temp", "81,81"); }},
        {"a mapping rewrites the file", [](Inputs& in) { in.remap_rewrites_file = true; }, NoChange::Mapping},
    };
    // clang-format on
    for (const Row& row : rows) {
        Inputs in = changeable();
        row.break_it(in);
        const Check c = check(in);
        INFO(row.name);
        CHECK(c.temps_differ); // the warning stays
        CHECK_FALSE(c.change);
        CHECK(c.why == row.why);
        CHECK(c.macro.empty() == (row.why != NoChange::MacroBed)); // the dialog names it
    }

    // Nothing set, a plate the profile only defaults to, and a match say nothing.
    Inputs quiet = changeable();
    quiet.on_printer = Plate::NotSet;
    CHECK_FALSE(check(quiet).other_plate);
    quiet = changeable();
    read_plate_setting(quiet.file, "support_multi_bed_types", "0");
    CHECK_FALSE(check(quiet).other_plate);
    quiet = changeable();
    quiet.on_printer = Plate::SmoothPei;
    CHECK_FALSE(check(quiet).other_plate);
}

TEST_CASE("a start line another edit rewrites keeps both changes", "[build_plate]") {
    const Check c = check(changeable());
    REQUIRE(c.change);
    GCodeFileModifier edits;
    edits.add_modification(
        Modification::replace(7, std::string(kStart) + " SKIP_BED_MESH=1").expecting(kStart));
    REQUIRE(edits.change_bed_targets(*c.change));
    const auto& mods = edits.modifications();
    REQUIRE(mods.size() == 2);
    CHECK(mods[0].gcode ==
          "START_PRINT EXTRUDER_TEMP=220 BED_TEMP=65 PROCESS=\"0.2 mm Fine\" SKIP_BED_MESH=1");
    CHECK(mods[1].gcode == "M140 S60 ; set bed temperature");
    CHECK(mods[1].expected_line == "M140 S50 ; set bed temperature");

    // An edit made from other G-code than the record's is refused.
    GCodeFileModifier other;
    other.add_modification(
        Modification::replace(7, "START_PRINT BED_TEMP=55").expecting("START_PRINT BED_TEMP=55"));
    CHECK_FALSE(other.change_bed_targets(*c.change));
}

TEST_CASE("the footer read names the plate and its temperatures", "[build_plate]") {
    // An Orca file keeps them about 8 KB from its end, inside the default window.
    const auto tail = helix::gcode::read_file_tail("assets/test_gcodes/vaso_voronoi_V2_abajo.gcode",
                                                   helix::gcode::kGcodeTailWindowDefault);
    REQUIRE_FALSE(tail.empty());
    const FilePlate plate = helix::gcode::parse_gcode_footer_summary(tail).plate;
    CHECK(plate.known());
    CHECK(plate_from_slicer(plate.slicer_name) == Plate::SmoothPei);
    const auto& hot = plate.temps[static_cast<size_t>(Plate::SmoothPei)];
    CHECK(hot.first == std::vector<double>{55, 55, 55, 55});
    CHECK(hot.rest == std::vector<double>{50, 50, 50, 50});
    CHECK(plate.temps[static_cast<size_t>(Plate::TexturedCool)].first ==
          std::vector<double>{40, 40, 40, 40});
}

TEST_CASE("a macro's own bed temperature is told from the one it is given", "[build_plate]") {
    struct Row {
        const char* body;
        const char* callee; ///< _HEAT's template; null leaves it unreadable
        MacroBedUse::Kind kind;
        bool heats;
        bool fixed;
    };
    using Kind = MacroBedUse::Kind;
    const Row rows[] = {
        {"M190 S{params.BED_TEMP}", "G28", Kind::Known, true, false},
        {"M140 S0\nG28", "G28", Kind::Known, false, false},
        {"M190 S{params.BED_TEMP}\nM140 S60", "G28", Kind::Known, true, true},
        {"SET_HEATER_TEMPERATURE HEATER=heater_bed TARGET=70", "G28", Kind::Known, true, true},
        {"_HEAT BED={params.BED_TEMP}", "M190 S{params.BED}", Kind::Known, true, false},
        {"_HEAT", "M190 S{params.BED|default(60)}", Kind::Known, true, true},
        {"_HEAT BED={params.BED_TEMP}", nullptr, Kind::Unreadable, false, false},
    };
    auto& cache = helix::MacroParamCache::instance();
    for (const Row& row : rows) {
        nlohmann::json config = {{"gcode_macro START_PRINT", {{"gcode", row.body}}}};
        if (row.callee) {
            config["gcode_macro _HEAT"] = {{"gcode", row.callee}};
        }
        cache.populate_from_configfile(config, {"START_PRINT", "_HEAT"});
        const MacroBedUse use = cache.bed_use("start_print");
        INFO(row.body);
        CHECK(use.kind == row.kind);
        CHECK(use.heats == row.heats);
        CHECK(use.fixed == row.fixed);
    }
    CHECK(cache.bed_use("M140").kind == Kind::NotAMacro);
    cache.clear();
    CHECK(cache.bed_use("M140").kind == Kind::Unreadable);
}
