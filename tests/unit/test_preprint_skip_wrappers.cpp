// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_print_preparation_manager.h"

#include "../helix_test_fixture.h"
#include "../test_helpers/print_preparation_manager_test_access.h"
#include "../test_helpers/printer_state_test_access.h"
#include "../ui_test_utils.h"
#include "app_globals.h"
#include "bed_mesh_presence.h"
#include "core/text_io.h"
#include "core/update_queue.h"
#include "macro_param_cache.h"
#include "pre_print_option.h"
#include "preprint_skip_wrappers.h"
#include "printer_detector.h"
#include "printer_discovery.h"
#include "printer_state.h"

#include <algorithm>
#include <map>
#include <sstream>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using nlohmann::json;
namespace sw = helix::skip_wrappers;
using sw::Op;
using namespace helix;
using helix::ui::PrintPreparationManager;

// The helix_skips.cfg generator and the conflict check that reads it back.
//
// Settings are built by loading config text the way Klipper does (sections and
// option names lowercased, continuation lines stripped, same-named sections
// merged with the later file winning per option), so ours_intact() is checked
// against what generate() actually produces once Klipper has parsed it.

namespace {

/// Merge config text into a configfile.settings-shaped object.
void load(json& settings, const std::string& text) {
    std::istringstream in(text);
    std::string raw;
    std::string sect;
    std::string opt;
    while (std::getline(in, raw)) {
        std::string line(helix::text_io::trim(raw));
        if (line.empty() || line[0] == '#') {
            continue;
        }
        bool continuation = raw[0] == ' ' || raw[0] == '\t';
        if (continuation && !opt.empty()) {
            std::string v = settings[sect][opt].get<std::string>();
            settings[sect][opt] = v + "\n" + line;
            continue;
        }
        if (line.front() == '[') {
            sect = helix::text_io::to_lower(line.substr(1, line.size() - 2));
            if (!settings.contains(sect)) {
                settings[sect] = json::object();
            }
            opt.clear();
            continue;
        }
        auto colon = line.find(':');
        opt = helix::text_io::to_lower(std::string(helix::text_io::trim(line.substr(0, colon))));
        settings[sect][opt] = std::string(helix::text_io::trim(line.substr(colon + 1)));
    }
}

json settings_with(std::initializer_list<const char*> sections) {
    json s = json::object();
    for (const char* name : sections) {
        s[name] = json::object();
    }
    return s;
}

/// The Voron 2.4 shape: bed mesh and QGL, no Z-tilt, PRINT_START a user macro.
json voron() {
    json s = settings_with({"bed_mesh", "quad_gantry_level", "probe", "stepper_z"});
    s["gcode_macro print_start"] = {{"gcode", "\nG28\nQUAD_GANTRY_LEVEL\nBED_MESH_CALIBRATE"}};
    return s;
}

json installed(json s) {
    load(s, sw::generate(sw::wrappable(s)));
    return s;
}

const std::string kKampStyle = "[gcode_macro BED_MESH_CALIBRATE]\n"
                               "rename_existing: _BED_MESH_CALIBRATE\n"
                               "gcode:\n"
                               "    _BED_MESH_CALIBRATE {rawparams}\n";

} // namespace

TEST_CASE("wrappable picks the leveling steps the printer has", "[skip_wrappers]") {
    SECTION("a Voron wraps bed mesh and QGL") {
        CHECK(sw::wrappable(voron()) == std::vector<Op>{Op::BedMesh, Op::Qgl});
    }
    SECTION("z_tilt and z_tilt_ng both wrap Z-tilt") {
        CHECK(sw::wrappable(settings_with({"z_tilt"})) == std::vector<Op>{Op::ZTilt});
        CHECK(sw::wrappable(settings_with({"z_tilt_ng"})) == std::vector<Op>{Op::ZTilt});
    }
    SECTION("no bed_mesh section, no bed mesh wrapper") {
        CHECK(sw::wrappable(settings_with({"quad_gantry_level"})) == std::vector<Op>{Op::Qgl});
    }
    SECTION("settings that are not an object wrap nothing") {
        CHECK(sw::wrappable(json()).empty());
        CHECK(sw::wrappable(json::array()).empty());
    }
}

TEST_CASE("wrappable leaves a user's own macro alone", "[skip_wrappers]") {
    // Either mesh command in the user's config, in any case, drops bed mesh.
    for (const char* macro :
         {"[gcode_macro Bed_Mesh_Calibrate]\ngcode:\n    G28\n",
          "[gcode_macro BED_MESH_CLEAR]\nrename_existing: _BMC\ngcode:\n    _BMC\n"}) {
        CAPTURE(macro);
        json s = voron();
        load(s, macro);
        CHECK(sw::wrappable(s) == std::vector<Op>{Op::Qgl});
    }
}

TEST_CASE("a step stays ours until a merged macro replaces its wrapper", "[skip_wrappers]") {
    const std::vector<Op> both = {Op::BedMesh, Op::Qgl};
    struct Row {
        const char* name;
        std::string merged; ///< config loaded after ours
        std::vector<Op> ours;
    };
    const Row rows[] = {
        {"as generated", "", both},
        {"a user macro wins gcode and rename_existing", kKampStyle, {Op::Qgl}},
        {"only the gcode replaced",
         "[gcode_macro QUAD_GANTRY_LEVEL]\ngcode:\n    G28\n",
         {Op::BedMesh}},
        {"only rename_existing replaced",
         "[gcode_macro QUAD_GANTRY_LEVEL]\nrename_existing: _QGL\n",
         {Op::BedMesh}},
        {"only an option added", "[gcode_macro BED_MESH_CALIBRATE]\nvariable_note: 1\n", both},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        json s = installed(voron());
        load(s, row.merged);
        for (Op op : {Op::BedMesh, Op::Qgl, Op::ZTilt}) {
            CHECK(sw::ours_intact(s, op) ==
                  (std::find(row.ours.begin(), row.ours.end(), op) != row.ours.end()));
        }
        CHECK(sw::wrappable(s) == row.ours);
        CHECK(sw::active(s) == row.ours);
    }
}

TEST_CASE("generate writes one-shot wrappers Klipper can parse", "[skip_wrappers]") {
    CHECK(sw::generate({}).empty());

    const std::string text = sw::generate({Op::BedMesh, Op::Qgl});

    SECTION("each wrapped command renames its built-in and forwards the params") {
        CHECK(text.find("[gcode_macro BED_MESH_CALIBRATE]\n"
                        "rename_existing: _HELIX_BASE_BED_MESH_CALIBRATE\n") != std::string::npos);
        CHECK(text.find("_HELIX_BASE_BED_MESH_CALIBRATE {rawparams}") != std::string::npos);
        CHECK(text.find("_HELIX_BASE_QUAD_GANTRY_LEVEL {rawparams}") != std::string::npos);
        CHECK(text.find("_HELIX_BASE_BED_MESH_CLEAR {rawparams}") != std::string::npos);
        CHECK(text.find("Z_TILT_ADJUST") == std::string::npos);
    }
    SECTION("no command shares a line: ';' would comment out the rest") {
        CHECK(text.find(';') == std::string::npos);
    }
    SECTION("_HELIX_PREP holds one flag per wrapped step and resets each to 1") {
        json s = json::object();
        load(s, text);
        const json& prep = s["gcode_macro _helix_prep"];
        CHECK(prep["variable_run_bed_mesh"] == "1");
        CHECK(prep["variable_run_qgl"] == "1");
        CHECK_FALSE(prep.contains("variable_run_z_tilt"));
        const std::string reset = prep["gcode"].get<std::string>();
        CHECK(reset.find("VARIABLE=run_bed_mesh VALUE=1") != std::string::npos);
        CHECK(reset.find("VARIABLE=run_qgl VALUE=1") != std::string::npos);
    }
    SECTION("a skipped step restores its flag; BED_MESH_CLEAR only guards") {
        json s = json::object();
        load(s, text);
        const std::string cal = s["gcode_macro bed_mesh_calibrate"]["gcode"];
        const std::string clear = s["gcode_macro bed_mesh_clear"]["gcode"];
        CHECK(cal.find("run_bed_mesh|int == 0") != std::string::npos);
        CHECK(cal.find("VARIABLE=run_bed_mesh VALUE=1") != std::string::npos);
        CHECK(clear.find("run_bed_mesh|int == 1") != std::string::npos);
        CHECK(clear.find("VALUE=") == std::string::npos);
    }
}

TEST_CASE("active needs the loaded file and every wrapper of a step", "[skip_wrappers]") {
    CHECK(sw::active(voron()).empty()); // before the file loads

    json without_prep = installed(voron());
    without_prep.erase("gcode_macro _helix_prep");
    CHECK(sw::active(without_prep).empty());

    json without_clear = installed(voron());
    without_clear.erase("gcode_macro bed_mesh_clear");
    CHECK_FALSE(sw::ours_intact(without_clear, Op::BedMesh));
    CHECK(sw::active(without_clear) == std::vector<Op>{Op::Qgl});
}

TEST_CASE("LoadWatch judges the restart that loads helix_skips.cfg", "[skip_wrappers]") {
    sw::LoadWatch watch;
    using V = sw::LoadWatch::Verdict;

    SECTION("the READY the restart starts from is not an answer") {
        CHECK(watch.feed(true, false) == V::Waiting);
        CHECK(watch.feed(false, false) == V::Waiting);
        CHECK(watch.feed(true, false) == V::Loaded);
    }
    SECTION("a config error after the restart fails the load") {
        CHECK(watch.feed(true, false) == V::Waiting);
        CHECK(watch.feed(false, false) == V::Waiting);
        CHECK(watch.feed(false, true) == V::Failed);
    }
    SECTION("an error reported straight away fails it too") {
        CHECK(watch.feed(false, true) == V::Failed);
    }
}

TEST_CASE("status_fields subscribes what the gates read", "[skip_wrappers]") {
    CHECK(sw::status_fields({}, false).empty());

    const json f = sw::status_fields({Op::BedMesh, Op::Qgl, Op::ZTilt}, false);
    CHECK(f["quad_gantry_level"] == json::array({"applied"}));
    CHECK(f["z_tilt_ng"] == json::array({"applied"}));
    CHECK_FALSE(f.contains("z_tilt"));
    CHECK(f["gcode_macro _HELIX_PREP"] == json::array({"run_bed_mesh", "run_qgl", "run_z_tilt"}));

    CHECK(sw::status_fields({Op::ZTilt}, true).contains("z_tilt"));
}

// Adaptive bed mesh as a property of the SINGLE bed_mesh pre-print option.
//
// When adaptive meshing is available (the option declares an adaptive_param, the
// firmware has [exclude_object], no custom bed_mesh_gcode template),
// apply_dynamic_options() sets PrePrintOption::adaptive_active, and an enabled
// option then sends both the enable parameter and the adaptive one.

namespace {

// Mock option-state provider: 1=ENABLED, 0=DISABLED, -1/absent=not bound.
struct MockOptionState {
    std::map<std::string, int> values;
    [[nodiscard]] std::function<int(const std::string&)> provider() {
        return [this](const std::string& id) -> int {
            auto it = values.find(id);
            return (it != values.end()) ? it->second : -1;
        };
    }
};

// Build a bed_mesh option set. `adaptive_param` empty => no adaptive support.
// `adaptive_active` is the runtime flag normally set by apply_dynamic_options().
PrePrintOptionSet make_bed_mesh_set(const std::string& adaptive_param, bool adaptive_active,
                                    const std::string& adaptive_value = "1") {
    PrePrintOptionSet set;
    set.macro_name = "START_PRINT";

    PrePrintOption bed;
    bed.id = "bed_mesh";
    bed.category = PrePrintCategory::Mechanical;
    bed.order = 10;
    bed.default_enabled = true;
    bed.strategy_kind = PrePrintStrategyKind::MacroParam;
    PrePrintStrategyMacroParam mp;
    mp.param_name = "SKIP_LEVELING";
    mp.enable_value = "0";
    mp.skip_value = "1";
    mp.adaptive_param = adaptive_param;
    mp.adaptive_value = adaptive_value;
    bed.strategy = mp;
    bed.adaptive_active = adaptive_active;
    set.options.push_back(std::move(bed));
    return set;
}

// Configure an existing manager against a synthetic option set + provider.
// (PrintPreparationManager is non-movable, so we configure in place.)
//
// `has_plugin` decides whether the adaptive params can be DELIVERED: emitting
// them rewrites the START_PRINT call in the file, which needs the HelixPrint
// plugin (or a pre-start mechanism, see the setup_gcode case below). Default
// true so the emission tests state the params' content, not their gating.
void configure_manager(PrintPreparationManager& manager, PrinterState& ps, PrePrintOptionSet set,
                       MockOptionState& state, bool has_plugin = true) {
    // set_helix_plugin_installed() defers through UpdateQueue (it also refreshes
    // composite visibility subjects), so the subject is unchanged until the queue
    // runs. Without this drain service_has_helix_plugin() still reads -1 and every
    // plugin-present case silently tests the plugin-absent path.
    ps.set_helix_plugin_installed(has_plugin);
    helix::ui::UpdateQueue::instance().drain();
    PrinterStateTestAccess::set_option_set(ps, std::move(set));
    manager.set_dependencies(nullptr, &ps);
    manager.set_option_state_provider(state.provider());
}

} // namespace

TEST_CASE_METHOD(HelixTestFixture, "PrePrint adaptive: the bed mesh option's parameters",
                 "[adaptive][preprint][1269]") {
    using Params = std::map<std::string, std::string>;
    struct Row {
        const char* name;
        const char* adaptive_param;
        const char* adaptive_value;
        bool active; ///< apply_dynamic_options() found adaptive meshing available
        bool enabled;
        bool plugin;
        const char* setup_gcode;
        Params sent;
    };
    // Adaptive is the only emission on ENABLED, so it is withheld where nothing can
    // deliver it (#1269). A printer-level setup_gcode delivers without the plugin and
    // is triggered by the list being non-empty. A DISABLE is always collected.
    const Row row = GENERATE(
        Row{"enabled and active", "ADAPTIVE", "1", true, true, true, "",
            Params{{"SKIP_LEVELING", "0"}, {"ADAPTIVE", "1"}}},
        Row{"custom name and value", "ADAPTIVE_MESH", "true", true, true, true, "",
            Params{{"SKIP_LEVELING", "0"}, {"ADAPTIVE_MESH", "true"}}},
        Row{"not adaptive", "ADAPTIVE", "1", false, true, true, "", Params{}},
        Row{"disabled", "ADAPTIVE", "1", true, false, true, "", Params{{"SKIP_LEVELING", "1"}}},
        Row{"no way to deliver", "ADAPTIVE", "1", true, true, false, "", Params{}},
        Row{"setup_gcode delivers", "ADAPTIVE", "1", true, true, false, "PRINT_PREPARED",
            Params{{"SKIP_LEVELING", "0"}, {"ADAPTIVE", "1"}}},
        Row{"disabled, no plugin", "ADAPTIVE", "1", true, false, false, "",
            Params{{"SKIP_LEVELING", "1"}}});
    CAPTURE(row.name);
    lv_init_safe();
    PrinterState& ps = get_printer_state();
    ps.init_subjects(false);
    MockOptionState state;
    state.values["bed_mesh"] = row.enabled ? 1 : 0;
    PrePrintOptionSet set = make_bed_mesh_set(row.adaptive_param, row.active, row.adaptive_value);
    set.setup_gcode = row.setup_gcode;

    PrintPreparationManager manager;
    configure_manager(manager, ps, std::move(set), state, row.plugin);
    const auto params = PrintPreparationManagerTestAccess::get_skip_params(manager);

    CHECK(params.size() == row.sent.size());
    CHECK(Params(params.begin(), params.end()) == row.sent);
}

// apply_dynamic_options drives adaptive_active end to end

// Full-chain regression guard: the AD5M mock's reported identity (hostname) must
// resolve, via PrinterDetector, to a DB entry whose bed_mesh option carries a
// resolvable adaptive_param. Guards against silently shipping a demo that shows
// no options (a generic mock hostname matches nothing, leaving the printer type
// empty and the options card bare).
TEST_CASE("PrePrint adaptive: AD5M mock identity resolves to adaptive-capable options",
          "[adaptive][preprint]") {
    // EXACT hostname the FLASHFORGE_AD5M mock reports from printer.info
    // (src/mock/moonraker_client_mock_server.cpp). If that string changes, this
    // test must be updated in lockstep, that coupling is the point.
    PrinterHardwareData hardware{};
    hardware.heaters = {"extruder", "heater_bed"};
    hardware.hostname = "ad5m-mock";

    auto result = PrinterDetector::detect(hardware);
    REQUIRE(result.detected());
    REQUIRE(result.type_name == "FlashForge Adventurer 5M");

    auto caps = PrinterDetector::get_pre_print_option_set(result.type_name);
    REQUIRE_FALSE(caps.empty());
    const PrePrintOption* bed = caps.find("bed_mesh");
    REQUIRE(bed != nullptr);
    const auto* mp = std::get_if<PrePrintStrategyMacroParam>(&bed->strategy);
    REQUIRE(mp != nullptr);
    REQUIRE(mp->adaptive_param == "ADAPTIVE");
}

TEST_CASE_METHOD(HelixTestFixture,
                 "PrePrint adaptive: a leveling-skip toggle line delivers no params",
                 "[adaptive][preprint][skip_wrappers]") {
    lv_init_safe();
    PrinterState& ps = get_printer_state();
    ps.init_subjects(false);
    // The toggle's line is live: its _HELIX_PREP gate is open.
    helix::MacroParamCache::instance().populate_from_configfile(
        {{"gcode_macro _helix_prep", {{"gcode", "SET_GCODE_VARIABLE"}}}}, {});

    MockOptionState state;
    state.values["bed_mesh"] = 1;

    // The wrapper sets a flag and has no START_PRINT parameter to carry, so a
    // printer with only it still cannot deliver the adaptive pair.
    PrePrintOptionSet set = make_bed_mesh_set("ADAPTIVE", /*active=*/true);
    set.options.push_back(helix::skip_wrappers::option_for(helix::skip_wrappers::Op::Qgl));
    PrintPreparationManager manager;
    configure_manager(manager, ps, std::move(set), state, /*has_plugin=*/false);
    REQUIRE_FALSE(PrintPreparationManagerTestAccess::get_pre_start_gcode_lines(manager).empty());

    CHECK(PrintPreparationManagerTestAccess::get_skip_params(manager).empty());
    helix::MacroParamCache::instance().clear();
}
