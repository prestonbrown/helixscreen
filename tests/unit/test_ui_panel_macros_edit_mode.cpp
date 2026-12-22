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
#include <set>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using namespace helix::macros;

static size_t index_of(MacrosPanel& p, const std::string& name) {
    const auto& d = MacrosPanelTestAccess::displayed(p);
    auto it = std::find(d.begin(), d.end(), name);
    REQUIRE(it != d.end());
    return static_cast<size_t>(it - d.begin());
}

// Pure decision logic (no LVGL, no singletons)

TEST_CASE("seed hides exactly the _-prefixed macros when key absent", "[macros][editmode]") {
    std::vector<std::string> all = {"CLEAN_NOZZLE", "LOAD", "_HOME_Z", "_CALIBRATE", "PRINT_START"};
    auto hidden = compute_effective_hidden(all, /*key_exists=*/false, /*saved=*/{});
    REQUIRE(hidden.size() == 2);
    REQUIRE(hidden.count("_HOME_Z") == 1);
    REQUIRE(hidden.count("_CALIBRATE") == 1);
    REQUIRE(hidden.count("CLEAN_NOZZLE") == 0);
}

TEST_CASE("saved set is authoritative once the key exists (even if empty)", "[macros][editmode]") {
    std::vector<std::string> all = {"CLEAN_NOZZLE", "_HOME_Z"};
    // Key exists but the saved set is empty -> nothing hidden (user un-hid _*).
    auto none = compute_effective_hidden(all, /*key_exists=*/true, /*saved=*/{});
    REQUIRE(none.empty());
    // Key exists with an explicit set -> exactly that set, ignoring _* seed.
    auto some = compute_effective_hidden(all, /*key_exists=*/true, {"CLEAN_NOZZLE"});
    REQUIRE(some.size() == 1);
    REQUIRE(some.count("CLEAN_NOZZLE") == 1);
    REQUIRE(some.count("_HOME_Z") == 0);
}

// The description stays in edit mode, so the row does not jump between modes. The
// defaults button needs edit mode and a declared parameter list.
TEST_CASE("per-row values follow the mode and the macro's facts", "[macros][editmode]") {
    const struct {
        const char* name;
        bool edit, hidden, has_desc, no_params, has_params;
        int visible, desc_hidden, chevron_hidden, defaults_hidden;
    } rows[] = {
        {"run, described, takes params", false, false, true, false, false, 1, 0, 0, 1},
        {"run, bare", false, false, false, true, false, 1, 1, 1, 1},
        {"run, known params", false, false, true, false, true, 1, 0, 0, 1},
        {"edit, shown", true, false, true, false, false, 1, 0, 1, 1},
        {"edit, no description", true, false, false, false, false, 1, 1, 1, 1},
        {"edit, hidden", true, true, true, false, false, 0, 0, 1, 1},
        {"edit, known params", true, false, true, false, true, 1, 0, 1, 0},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        const auto v =
            compute_row_values(row.edit, row.hidden, row.has_desc, row.no_params, row.has_params);
        CHECK(v.visible == row.visible);
        CHECK(v.desc_hidden == row.desc_hidden);
        CHECK(v.chevron_hidden == row.chevron_hidden);
        CHECK(v.defaults_hidden == row.defaults_hidden);
    }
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

TEST_CASE("panel_macros leaves out the leveling-skip wrappers", "[macros][skip_wrappers]") {
    const std::unordered_set<std::string> macros = {"PRINT_START", "BED_MESH_CALIBRATE",
                                                    "QUAD_GANTRY_LEVEL", "_HELIX_PREP"};
    CHECK(panel_macros(macros, {"BED_MESH_CALIBRATE", "BED_MESH_CLEAR", "QUAD_GANTRY_LEVEL"}) ==
          std::vector<std::string>{"PRINT_START", "_HELIX_PREP"});
    // Not wrapped: the printer's own BED_MESH_CALIBRATE macro stays listed.
    CHECK(panel_macros(macros, {}) == std::vector<std::string>{"BED_MESH_CALIBRATE", "PRINT_START",
                                                               "QUAD_GANTRY_LEVEL", "_HELIX_PREP"});
}
