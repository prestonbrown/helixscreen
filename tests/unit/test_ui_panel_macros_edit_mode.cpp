// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
//
// MacrosPanel edit-mode model: the pure per-row decision logic
// (macro_edit_logic.h), the SettingsManager hidden-set round-trip, and the
// panel model methods (enter/exit edit mode, toggle_row) driven through a
// friend test accessor. Rows here are the values a row binds, not widgets;
// test_ui_panel_macros_rows.cpp drives the real row widgets.

#include "ui_panel_macros.h"

#include "../lvgl_test_fixture.h"
#include "../test_helpers/macros_panel_test_access.h"
#include "config.h"
#include "core/update_queue.h"
#include "macro_edit_logic.h"
#include "macro_param_cache.h"
#include "settings_manager.h"

#include <algorithm>
#include <string>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using namespace helix::macros;

static size_t index_of(MacrosPanel& p, const std::string& name) {
    const auto& d = MacrosPanelTestAccess::displayed(p);
    auto it = std::find(d.begin(), d.end(), name);
    REQUIRE(it != d.end());
    return static_cast<size_t>(it - d.begin());
}

// Panel model methods (friend-driven; subjects only, no row widgets)

TEST_CASE_METHOD(LVGLTestFixture, "exit(save=false) discards; exit(save=true) persists",
                 "[macros][editmode]") {
    auto& sm = helix::SettingsManager::instance();
    auto& p = get_global_macros_panel();

    // --- discard path ---
    MacrosPanelTestAccess::prepare(p, {"CLEAN_NOZZLE", "LOAD", "_HOME_Z"});
    MacrosPanelTestAccess::enter(p);
    MacrosPanelTestAccess::toggle(p, index_of(p, "CLEAN_NOZZLE")); // hide CLEAN_NOZZLE
    MacrosPanelTestAccess::exit(p, /*save=*/false);
    helix::ui::UpdateQueue::instance().drain();
    REQUIRE_FALSE(MacrosPanelTestAccess::edit_mode(p));
    REQUIRE_FALSE(sm.hidden_macros_key_exists()); // nothing written

    // --- save path (seed hides _HOME_Z; we additionally hide CLEAN_NOZZLE) ---
    MacrosPanelTestAccess::prepare(p, {"CLEAN_NOZZLE", "LOAD", "_HOME_Z"});
    MacrosPanelTestAccess::enter(p);
    MacrosPanelTestAccess::toggle(p, index_of(p, "CLEAN_NOZZLE"));
    MacrosPanelTestAccess::exit(p, /*save=*/true);
    helix::ui::UpdateQueue::instance().drain();

    REQUIRE(MacrosPanelTestAccess::edit_mode_subject(p) == 0);
    REQUIRE(MacrosPanelTestAccess::save_hidden_subject(p) == 1); // Save hidden again
    REQUIRE(sm.hidden_macros_key_exists());
    auto hidden = sm.get_hidden_macros();
    REQUIRE(std::find(hidden.begin(), hidden.end(), "CLEAN_NOZZLE") != hidden.end());
    REQUIRE(std::find(hidden.begin(), hidden.end(), "_HOME_Z") != hidden.end()); // seed kept

    MacrosPanelTestAccess::teardown(p);
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "edit mode offers the defaults editor only on rows that take parameters",
                 "[macros][editmode]") {
    auto& cache = helix::MacroParamCache::instance();
    cache.clear();
    nlohmann::json config;
    config["gcode_macro WITH_PARAMS"]["gcode"] = "G1 E{params.TEMP|default(10)}";
    config["gcode_macro NO_PARAMS"]["gcode"] = "G28";
    const std::string with_params = "WITH_PARAMS";
    const std::string no_params = "NO_PARAMS";
    // Registered with Klipper but absent from configfile: a Python command.
    const std::string unknown = "PY_LOAD";
    cache.populate_from_configfile(config, {with_params, no_params, unknown});

    auto& p = get_global_macros_panel();
    MacrosPanelTestAccess::prepare(p, {"WITH_PARAMS", "NO_PARAMS", "PY_LOAD"});

    MacrosPanelTestAccess::enter(p);
    const size_t i_params = index_of(p, "WITH_PARAMS");
    const size_t i_plain = index_of(p, "NO_PARAMS");
    const size_t i_unknown = index_of(p, "PY_LOAD");
    REQUIRE(MacrosPanelTestAccess::defaults_hidden_int(p, i_params) == 0);
    REQUIRE(MacrosPanelTestAccess::defaults_hidden_int(p, i_plain) == 1);
    REQUIRE(MacrosPanelTestAccess::defaults_hidden_int(p, i_unknown) == 0);

    // Leaving edit mode hides the affordance on every row again.
    MacrosPanelTestAccess::exit(p, /*save=*/false);
    helix::ui::UpdateQueue::instance().drain();
    REQUIRE(MacrosPanelTestAccess::defaults_hidden_int(p, i_params) == 1);

    MacrosPanelTestAccess::teardown(p);
    cache.clear();
}

TEST_CASE_METHOD(LVGLTestFixture, "opening the panel builds its rows once", "[macros][editmode]") {
    // destroy_on_close: create() builds the rows for every open, so activation rebuilds
    // only when the discovered macros have changed since.
    MacrosPanel p;
    MacrosPanelTestAccess::prepare(p, {"CLEAN_NOZZLE"});
    MacrosPanelTestAccess::rebuild(p);
    REQUIRE(MacrosPanelTestAccess::displayed(p).size() == 1);

    // A list that differs from what was built but did not come from discovery: a rebuild
    // here would pick it up.
    MacrosPanelTestAccess::set_macros(p, {"CLEAN_NOZZLE", "PRINT_START"});
    p.on_activate();
    helix::ui::UpdateQueue::instance().drain();

    CHECK(MacrosPanelTestAccess::displayed(p).size() == 1);
    MacrosPanelTestAccess::teardown(p);
}
