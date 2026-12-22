// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_preprint_adaptive.cpp
 * @brief Adaptive bed mesh as a property of the SINGLE bed_mesh pre-print option.
 *
 * When adaptive meshing is available (the option declares an adaptive_param, the
 * firmware has [exclude_object], no custom bed_mesh_gcode template),
 * apply_dynamic_options() sets PrePrintOption::adaptive_active, and an enabled
 * option then sends both the enable parameter and the adaptive one.
 */

#include "ui_print_preparation_manager.h"

#include "../helix_test_fixture.h"
#include "../test_helpers/print_preparation_manager_test_access.h"
#include "../test_helpers/printer_state_test_access.h"
#include "../ui_test_utils.h"
#include "app_globals.h"
#include "core/update_queue.h"
#include "macro_param_cache.h"
#include "pre_print_option.h"
#include "preprint_skip_wrappers.h"
#include "printer_detector.h"
#include "printer_state.h"

#include <map>
#include <string>

#include "../catch_amalgamated.hpp"

using namespace helix;
using helix::ui::PrintPreparationManager;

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
// plugin (or a pre-start mechanism — see the setup_gcode case below). Default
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
    // test must be updated in lockstep — that coupling is the point.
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
