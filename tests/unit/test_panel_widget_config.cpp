// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../test_helpers/config_dir_guard.h"
#include "../test_helpers/config_test_access.h"
#include "../test_helpers/page_default_record.h"
#include "../test_helpers/scoped_breakpoint.h"
#include "../test_helpers/scoped_runtime_config.h"
#include "config.h"
#include "home_layout_share.h"
#include "panel_widget_config.h"
#include "panel_widget_registry.h"
#include "theme_manager.h"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <map>
#include <set>
#include <utility>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using helix::test::has_page_default;
using helix::test::page_arrangement_hash;
using helix::test::page_default;

using namespace helix;

/// Count of widget defs included in the default grid.
/// build_default_grid() includes ALL defs (multi-instance widgets appear once as base ID).
static size_t default_grid_widget_count() {
    return get_all_widget_defs().size();
}

/// The enabled state build_default_grid() actually produces for `id`.
///
/// Not the registry's default_enabled: bed_temperature is flipped on when no AMS
/// is present, and the shipped layout's per-breakpoint "disabled" map switches a
/// widget off on a tier with no room for it.
static bool default_enabled_for(const std::string& id) {
    for (const auto& e : PanelWidgetConfig::build_default_grid()) {
        if (e.id == id) {
            return e.enabled;
        }
    }
    return false;
}

/// What a save-and-reload must preserve: every widget's enabled state, and the
/// order of the enabled ones. Disabled unplaced widgets may come back in
/// registry order, since nothing reads their position.
static void require_same_widget_state(const std::vector<PanelWidgetEntry>& a,
                                      const std::vector<PanelWidgetEntry>& b) {
    REQUIRE(a.size() == b.size());
    std::map<std::string, bool> state_a, state_b;
    std::vector<std::string> enabled_a, enabled_b;
    for (const auto& e : a) {
        state_a[e.id] = e.enabled;
        if (e.enabled)
            enabled_a.push_back(e.id);
    }
    for (const auto& e : b) {
        state_b[e.id] = e.enabled;
        if (e.enabled)
            enabled_b.push_back(e.id);
    }
    REQUIRE(state_a == state_b);
    REQUIRE(enabled_a == enabled_b);
}

namespace helix {
class PanelWidgetConfigFixture {
  protected:
    Config config;

    void setup_empty_config() {
        ConfigTestAccess::data(config) = json::object();
    }

    /// Set up per-panel config under /printers/default/panel_widgets/<panel_id>
    /// Accepts either a flat JSON array (legacy format) or a pages object (new format)
    void setup_with_widgets(const json& widgets_json, const std::string& panel_id = "home") {
        ConfigTestAccess::data(config) = json::object();
        ConfigTestAccess::data(config)["printers"]["default"]["panel_widgets"][panel_id] =
            widgets_json;
    }

    /// Set up multi-page config in new format
    void setup_with_pages(const std::vector<std::pair<std::string, json>>& pages,
                          size_t main_page_index = 0, int next_page_id = -1,
                          const std::string& panel_id = "home") {
        ConfigTestAccess::data(config) = json::object();
        json root;
        json pages_arr = json::array();
        for (const auto& [id, widgets] : pages) {
            json page;
            page["id"] = id;
            page["widgets"] = widgets;
            pages_arr.push_back(std::move(page));
        }
        root["pages"] = std::move(pages_arr);
        root["main_page_index"] = main_page_index;
        root["next_page_id"] = next_page_id >= 0 ? next_page_id : static_cast<int>(pages.size());
        ConfigTestAccess::data(config)["printers"]["default"]["panel_widgets"][panel_id] = root;
    }

    /// Set up legacy flat home_widgets key (for migration testing)
    void setup_with_legacy_widgets(const json& widgets_json) {
        ConfigTestAccess::data(config) = json::object();
        ConfigTestAccess::data(config)["home_widgets"] = widgets_json;
    }

    json& get_data() {
        return ConfigTestAccess::data(config);
    }

    /// Get the per-printer data where PanelWidgetConfig reads/writes
    json& get_printer_data() {
        return ConfigTestAccess::data(config)["printers"]["default"];
    }

    /// Get the saved data after save(), as a JSON object with pages format
    json get_saved_root(const std::string& panel_id = "home") {
        return get_printer_data()["panel_widgets"][panel_id];
    }

    /// Get the saved widgets array for page 0 after save()
    json get_saved_page0_widgets(const std::string& panel_id = "home") {
        auto root = get_saved_root(panel_id);
        if (root.is_object() && root.contains("pages") && root["pages"].is_array() &&
            !root["pages"].empty()) {
            return root["pages"][0].value("widgets", json::array());
        }
        return json::array();
    }
};
} // namespace helix

namespace {

/// Find an entry by id within a vector. Returns nullptr if missing.
const PanelWidgetEntry* find_entry(const std::vector<PanelWidgetEntry>& v, const char* id) {
    auto it =
        std::find_if(v.begin(), v.end(), [id](const PanelWidgetEntry& e) { return e.id == id; });
    return it == v.end() ? nullptr : &*it;
}

} // namespace

TEST_CASE("PanelWidgetRegistry: every def is complete, unique and findable by id",
          "[panel_widget][widget_config]") {
    const auto& defs = get_all_widget_defs();
    // At least the core widgets must exist; exact count grows as widgets are added
    REQUIRE(defs.size() >= 14);
    REQUIRE(defs.size() == widget_def_count());

    std::set<std::string> ids;
    for (const auto& def : defs) {
        CAPTURE(def.id);
        REQUIRE(def.id != nullptr);
        REQUIRE(def.display_name != nullptr);
        REQUIRE(def.icon != nullptr);
        REQUIRE(def.description != nullptr);
        REQUIRE(std::string_view(def.id).size() > 0);
        REQUIRE(std::string_view(def.display_name).size() > 0);
        REQUIRE(std::string_view(def.icon).size() > 0);
        REQUIRE(std::string_view(def.description).size() > 0);
        REQUIRE(ids.insert(def.id).second);
        const auto* found = find_widget_def(def.id);
        REQUIRE(found != nullptr);
        REQUIRE(found->id == std::string_view(def.id));
        // A gate subject and its hint come together or not at all.
        REQUIRE((def.hardware_gate_subject != nullptr) == (def.hardware_gate_hint != nullptr));
        REQUIRE(find_widget_category(def.category) != nullptr);
    }

    const auto* temperature = find_widget_def("temperature");
    REQUIRE(temperature != nullptr);
    REQUIRE(std::string(temperature->display_name) == "Nozzle Temperature");
    REQUIRE(find_widget_def("nonexistent_widget") == nullptr);
}

/// Every registry widget is present once, with the enabled state the defaults
/// builder gives it (bed_temperature's is breakpoint- and AMS-dependent).
static void require_default_set(const std::vector<PanelWidgetEntry>& entries) {
    REQUIRE(entries.size() == default_grid_widget_count());
    for (const auto& def : get_all_widget_defs()) {
        CAPTURE(def.id);
        const auto it = std::find_if(entries.begin(), entries.end(),
                                     [&def](const PanelWidgetEntry& e) { return e.id == def.id; });
        REQUIRE(it != entries.end());
        if (def.id != std::string("bed_temperature")) {
            REQUIRE(it->enabled == default_enabled_for(def.id));
        }
    }
}

TEST_CASE_METHOD(PanelWidgetConfigFixture,
                 "PanelWidgetConfig: no usable layout, or a reset, gives an unedited default",
                 "[panel_widget][widget_config][default_block]") {
    const json two_pages = {
        {"pages",
         {{{"id", "p0"}, {"widgets", {{{"id", "shutdown"}, {"col", 0}, {"row", 0}}}}},
          {{"id", "p1"}, {"widgets", {{{"id", "network"}, {"col", 0}, {"row", 0}}}}}}},
        {"main_page_index", 1},
        {"next_page_id", 2}};
    struct Row {
        const char* what;
        json saved; // null: nothing on disk
        bool reset;
    };
    const Row rows[] = {
        {"no config", nullptr, false},
        {"a corrupt value", "corrupted", false},
        {"an empty array", json::array(), false},
        {"a reset after two pages", two_pages, true},
    };
    for (const auto& row : rows) {
        DYNAMIC_SECTION(row.what) {
            setup_empty_config();
            if (!row.saved.is_null()) {
                setup_with_widgets(row.saved);
            }
            PanelWidgetConfig wc("home", config);
            wc.load();
            if (row.reset) {
                REQUIRE(wc.page_count() == 2);
                REQUIRE(wc.main_page_index() == 1);
                wc.reset_to_defaults();
            }
            require_default_set(wc.entries());
            CHECK(wc.page_count() == 1);
            CHECK(wc.main_page_index() == 0);
            CHECK(wc.page_id(0) == "main");
            CHECK(wc.is_unedited_default());
            CHECK(wc.has_pending_anchors());
            CHECK(wc.default_signature().empty());

            wc.save();
            const json saved = get_saved_root();
            REQUIRE(has_page_default(saved));
            CHECK(page_default(saved).value("hash", "") == page_arrangement_hash(saved));
            CHECK_FALSE(saved.contains("anchors"));
        }
    }
}

TEST_CASE_METHOD(PanelWidgetConfigFixture,
                 "PanelWidgetConfig: a saved list loads in order, drops what it cannot use, and "
                 "appends the rest of the registry",
                 "[panel_widget][widget_config]") {
    struct Lead {
        const char* id;
        bool enabled;
    };
    struct Row {
        const char* what;
        json widgets;
        std::vector<Lead> lead;
        bool appended_at_registry_default;
    };
    // Grid coords on usable entries keep the pre-grid reset away.
    const Row rows[] = {
        {"explicit order and enabled state",
         json::array({{{"id", "temperature"}, {"enabled", true}, {"col", 0}, {"row", 0}},
                      {{"id", "led"}, {"enabled", false}, {"col", 1}, {"row", 0}},
                      {{"id", "network"}, {"enabled", true}, {"col", 2}, {"row", 0}}}),
         {{"temperature", true}, {"led", false}, {"network", true}},
         true},
        {"a subset: the other registry widgets are appended",
         json::array({{{"id", "shutdown"}, {"enabled", true}, {"col", 0}, {"row", 0}},
                      {{"id", "network"}, {"enabled", false}, {"col", 1}, {"row", 0}}}),
         {{"shutdown", true}, {"network", false}},
         true},
        {"an unknown id is dropped",
         json::array({{{"id", "shutdown"}, {"enabled", true}, {"col", 0}, {"row", 0}},
                      {{"id", "bogus_widget"}, {"enabled", true}, {"col", 1}, {"row", 0}},
                      {{"id", "network"}, {"enabled", false}, {"col", 2}, {"row", 0}}}),
         {{"shutdown", true}, {"network", false}},
         false},
        {"a duplicate id keeps its first occurrence",
         json::array({{{"id", "shutdown"}, {"enabled", true}, {"col", 0}, {"row", 0}},
                      {{"id", "network"}, {"enabled", true}, {"col", 1}, {"row", 0}},
                      {{"id", "shutdown"}, {"enabled", false}, {"col", 2}, {"row", 0}},
                      {{"id", "temperature"}, {"enabled", true}, {"col", 3}, {"row", 0}}}),
         {{"shutdown", true}, {"network", true}, {"temperature", true}},
         false},
        {"a malformed id or enabled skips that entry",
         json::array(
             {{{"id", "shutdown"}, {"enabled", true}, {"config", 7}, {"col", 0}, {"row", 0}},
              {{"id", 42}, {"enabled", true}},
              {{"id", "network"}, {"enabled", "yes"}},
              {{"id", "temperature"}, {"enabled", false}, {"col", 1}, {"row", 0}}}),
         {{"shutdown", true}, {"temperature", false}},
         false},
    };
    for (const auto& row : rows) {
        DYNAMIC_SECTION(row.what) {
            setup_with_widgets(row.widgets);
            PanelWidgetConfig wc("home", config);
            wc.load();

            // One entry per registry widget: a duplicate or unknown id adds none.
            const auto& entries = wc.entries();
            REQUIRE(entries.size() == default_grid_widget_count());
            for (size_t i = 0; i < row.lead.size(); ++i) {
                CAPTURE(i);
                REQUIRE(entries[i].id == row.lead[i].id);
                REQUIRE(entries[i].enabled == row.lead[i].enabled);
                CHECK(entries[i].config == json::object()); // a non-object "config" reads empty
            }
            if (row.appended_at_registry_default) {
                for (size_t i = row.lead.size(); i < entries.size(); ++i) {
                    CAPTURE(entries[i].id);
                    const auto* def = find_widget_def(entries[i].id);
                    REQUIRE(def != nullptr);
                    REQUIRE(entries[i].enabled == def->default_enabled);
                }
            }
        }
    }
}

TEST_CASE_METHOD(
    PanelWidgetConfigFixture,
    "PanelWidgetConfig: crash-loop safe mode shows defaults and keeps the saved layout",
    "[panel_widget][widget_config][crash_loop]") {
    json widgets = json::array({
        {{"id", "temperature"}, {"enabled", true}, {"col", 0}, {"row", 0}},
        {{"id", "led"}, {"enabled", false}, {"col", 1}, {"row", 0}},
        {{"id", "network"}, {"enabled", true}, {"col", 2}, {"row", 0}},
    });
    setup_with_widgets(widgets);
    const json saved_before = get_saved_root();

    {
        ScopedRuntimeConfig scoped_config;
        get_runtime_config()->crash_loop_safe_mode = true;

        PanelWidgetConfig wc("home", config);
        wc.load();
        const auto defaults = PanelWidgetConfig::build_default_grid();
        REQUIRE(wc.entries().size() == defaults.size());
        for (size_t i = 0; i < defaults.size(); ++i) {
            CHECK(wc.entries()[i].id == defaults[i].id);
            CHECK(wc.entries()[i].enabled == defaults[i].enabled);
        }

        // Edits made in safe mode are not persisted over the user's layout.
        wc.set_enabled(0, !wc.entries()[0].enabled);
        wc.save();
        CHECK(get_saved_root() == saved_before);
    }

    // Normal mode reads the saved layout again.
    PanelWidgetConfig wc("home", config);
    wc.load();
    REQUIRE_FALSE(wc.entries().empty());
    CHECK(wc.entries()[0].id == "temperature");
    CHECK(wc.entries()[1].id == "led");
    CHECK_FALSE(wc.entries()[1].enabled);
}

TEST_CASE_METHOD(PanelWidgetConfigFixture,
                 "PanelWidgetConfig: pages are added and removed around the main page",
                 "[panel_widget][widget_config][multipage][1638]") {
    setup_empty_config();
    PanelWidgetConfig wc("home", config);
    wc.load();
    REQUIRE(wc.page_count() == 1);
    CHECK(wc.can_add_page());
    CHECK_FALSE(wc.remove_page(0)); // the only page cannot go
    const std::string first_id = wc.page_id(0);

    // An append, then an insert before the first page. Names sit outside the
    // page_N series generate_page_id() mints, so no id repeats.
    REQUIRE(wc.add_page("extra_a") == 1);
    CHECK(wc.page_entries(1).empty());
    CHECK(wc.entries().size() == default_grid_widget_count());
    REQUIRE(wc.add_page("extra_b", 0) == 0);
    REQUIRE(wc.page_id(0) == "extra_b");
    REQUIRE(wc.page_id(1) == first_id);
    // The main page keeps its place when a page lands before it, taking its entries with it.
    REQUIRE(wc.main_page_index() == 1);
    CHECK(wc.page_entries(0).empty());
    CHECK_FALSE(wc.page_entries(1).empty());

    // The main page is not removable, nor is a page past the end.
    CHECK_FALSE(wc.remove_page(1));
    CHECK_FALSE(wc.remove_page(99));
    CHECK(wc.page_count() == 3);

    // A position past the end appends; a negative one is the default append, with a minted id.
    REQUIRE(wc.add_page("extra_c", 99) == 3);
    REQUIRE(wc.add_page("", -1) == 4);
    CHECK(wc.page_id(4).substr(0, 5) == "page_");

    // Removing a page before the main one shifts the main index back down.
    REQUIRE(wc.remove_page(0));
    CHECK(wc.main_page_index() == 0);
    CHECK(wc.page_id(0) == first_id);
    CHECK(wc.page_id(1) == "extra_a");

    while (wc.add_page() >= 0) {
    }
    REQUIRE(wc.page_count() == kMaxPages);
    CHECK_FALSE(wc.can_add_page());
    CHECK(wc.add_page("", 0) == -1); // at the cap nothing is added, wherever it would land
    REQUIRE(wc.remove_page(wc.page_count() - 1));
    CHECK(wc.can_add_page());
    REQUIRE(wc.add_page("front", 0) == 0);

    wc.save();
    PanelWidgetConfig reloaded("home", config);
    reloaded.load();
    REQUIRE(reloaded.page_count() == wc.page_count());
    for (size_t i = 0; i < wc.page_count(); ++i) {
        CHECK(reloaded.page_id(i) == wc.page_id(i));
    }
    CHECK(reloaded.main_page_index() == 1);
}

TEST_CASE_METHOD(PanelWidgetConfigFixture,
                 "PanelWidgetConfig: toggles and a second page survive save and reload",
                 "[panel_widget][widget_config][multipage]") {
    setup_empty_config();
    PanelWidgetConfig wc1("home", config);
    wc1.load();
    const std::string id = wc1.entries()[0].id;

    REQUIRE(wc1.entries()[0].enabled);
    wc1.set_enabled(0, false);
    CHECK_FALSE(wc1.is_enabled(id));
    wc1.set_enabled(0, true);
    CHECK(wc1.is_enabled(id));
    const auto before = wc1.entries();
    wc1.set_enabled(999, false);
    CHECK(wc1.entries() == before);
    CHECK_FALSE(wc1.is_enabled("nonexistent"));
    wc1.set_enabled(0, false);
    wc1.set_enabled(4, false);

    REQUIRE(wc1.add_page("second") == 1);
    wc1.page_entries_mut(1).push_back({"shutdown", true, {}, 0, 0, 1, 1});
    wc1.page_entries_mut(1).push_back({"network", false, {}, 1, 0, 1, 1});
    wc1.save();

    PanelWidgetConfig wc2("home", config);
    wc2.load();
    REQUIRE(wc2.page_count() == 2);
    CHECK(wc2.page_id(0) == "main");
    CHECK(wc2.page_id(1) == "second");
    CHECK(wc2.main_page_index() == 0);
    require_same_widget_state(wc1.entries(), wc2.entries());
    require_same_widget_state(wc1.page_entries(1), wc2.page_entries(1));
}

// A flat array is the single-page format of older versions, under panel_widgets.<panel> or the
// still older home_widgets key. One without grid cells predates the grid: the defaults replace
// it, and nothing is written over it before the next save.
TEST_CASE_METHOD(PanelWidgetConfigFixture,
                 "PanelWidgetConfig: what each older layout on disk loads and saves as",
                 "[panel_widget][widget_config][multipage][migration]") {
    const json uncelled = json::array(
        {{{"id", "temperature"}, {"enabled", true}}, {{"id", "network"}, {"enabled", false}}});
    const json celled =
        json::array({{{"id", "network"}, {"enabled", true}, {"col", 0}, {"row", 0}},
                     {{"id", "temperature"}, {"enabled", true}, {"col", 1}, {"row", 0}}});
    enum class Loads { Defaults, TheArray };
    struct Row {
        const char* what;
        json old_key, per_panel; // null: absent
        const char* panel;
        Loads loads;
        bool old_key_left; // home_widgets still on disk after save
    };
    const Row rows[] = {
        {"home_widgets", uncelled, nullptr, "home", Loads::Defaults, false},
        {"a flat array without cells", nullptr, uncelled, "home", Loads::Defaults, false},
        {"a flat array with cells", nullptr, celled, "home", Loads::TheArray, false},
        {"both keys", uncelled, celled, "home", Loads::TheArray, true},
        {"another panel leaves home_widgets", uncelled, nullptr, "controls", Loads::Defaults, true},
    };
    for (const auto& row : rows) {
        DYNAMIC_SECTION(row.what) {
            setup_empty_config();
            if (!row.old_key.is_null()) {
                setup_with_legacy_widgets(row.old_key);
            }
            if (!row.per_panel.is_null()) {
                get_printer_data()["panel_widgets"]["home"] = row.per_panel;
            }
            PanelWidgetConfig wc(row.panel, config);
            wc.load();
            REQUIRE(wc.page_count() == 1);
            CHECK(wc.page_id(0) == "main");
            CHECK(wc.entries().size() == default_grid_widget_count());

            if (row.loads == Loads::TheArray) {
                CHECK(wc.entries()[0].id == "network");
                CHECK(wc.entries()[1].id == "temperature");
                CHECK_FALSE(wc.is_unedited_default());
                CHECK_FALSE(wc.has_pending_anchors());
                CHECK(get_saved_root().is_object()); // converted at load
            } else {
                CHECK(wc.is_unedited_default());
                CHECK(wc.has_pending_anchors());
                CHECK_FALSE(get_saved_root(row.panel).is_object());
            }

            wc.save();
            const json saved = get_saved_root(row.panel);
            REQUIRE(saved.is_object());
            REQUIRE(saved["pages"].size() == 1);
            CHECK(saved["pages"][0]["id"] == "main");
            CHECK(saved["main_page_index"] == 0);
            CHECK(saved.contains("next_page_id"));
            CHECK(get_data().contains("home_widgets") == row.old_key_left);
        }
    }
}

TEST_CASE_METHOD(PanelWidgetConfigFixture,
                 "PanelWidgetConfig: grid coordinates load, default to -1 when missing, and "
                 "round-trip",
                 "[panel_widget][widget_config][grid]") {
    // A placed entry keeps the pre-grid reset away from the unplaced one.
    json widgets = json::array({
        {{"id", "network"},
         {"enabled", true},
         {"col", 1},
         {"row", 0},
         {"colspan", 1},
         {"rowspan", 1}},
        {{"id", "temperature"},
         {"enabled", true},
         {"col", 2},
         {"row", 1},
         {"colspan", 2},
         {"rowspan", 2}},
        {{"id", "shutdown"}, {"enabled", true}},
    });
    setup_with_widgets(widgets);

    const auto check_placed = [](const PanelWidgetConfig& wc) {
        REQUIRE(wc.entries()[0].id == "network");
        CHECK(wc.entries()[0].col == 1);
        CHECK(wc.entries()[0].row == 0);
        CHECK(wc.entries()[0].colspan == 1);
        CHECK(wc.entries()[0].rowspan == 1);
        CHECK(wc.entries()[0].has_grid_position());
        REQUIRE(wc.entries()[1].id == "temperature");
        CHECK(wc.entries()[1].col == 2);
        CHECK(wc.entries()[1].row == 1);
        CHECK(wc.entries()[1].colspan == 2);
        CHECK(wc.entries()[1].rowspan == 2);
    };

    PanelWidgetConfig wc("home", config);
    wc.load();
    check_placed(wc);
    // No coordinates: unplaced, with the registry's span for the widget.
    const auto* shutdown = find_entry(wc.entries(), "shutdown");
    REQUIRE(shutdown != nullptr);
    CHECK(shutdown->col == -1);
    CHECK(shutdown->row == -1);
    CHECK(shutdown->colspan == 2);
    CHECK(shutdown->rowspan == 2);
    CHECK_FALSE(shutdown->has_grid_position());

    // Every entry writes col/row so a position survives a reload; an unplaced
    // one writes -1.
    wc.save();
    const json saved = get_saved_page0_widgets();
    const auto it = std::find_if(saved.begin(), saved.end(),
                                 [](const json& item) { return item["id"] == "shutdown"; });
    REQUIRE(it != saved.end());
    REQUIRE(it->contains("col"));
    REQUIRE(it->contains("row"));
    CHECK(it->at("col").get<int>() == -1);
    CHECK(it->at("row").get<int>() == -1);

    PanelWidgetConfig reloaded("home", config);
    reloaded.load();
    check_placed(reloaded);
}

TEST_CASE_METHOD(PanelWidgetConfigFixture,
                 "PanelWidgetConfig: id lookups and edits search every page",
                 "[panel_widget][widget_config][multipage]") {
    // Multi-instance ids exist only on page 1, so a lookup that stops at page 0
    // finds nothing (or the registry default appended to page 0).
    json w0 = json::array({{{"id", "shutdown"}, {"enabled", false}, {"col", 0}, {"row", 0}}});
    json w1 = json::array({
        {{"id", "thermistor:1"},
         {"enabled", true},
         {"config", {{"sensor", "bed"}}},
         {"col", 0},
         {"row", 0}},
        {{"id", "thermistor:2"}, {"enabled", false}, {"col", 1}, {"row", 0}},
        {{"id", "thermistor:5"}, {"enabled", true}, {"col", 2}, {"row", 0}},
    });
    setup_with_pages({{"p0", w0}, {"p1", w1}}, 0, 2);

    PanelWidgetConfig wc("home", config);
    wc.load();

    REQUIRE_FALSE(wc.is_enabled("shutdown"));
    REQUIRE(wc.is_enabled("thermistor:1"));
    REQUIRE_FALSE(wc.is_enabled("thermistor:2"));
    REQUIRE_FALSE(wc.is_enabled("nonexistent"));

    auto cfg = wc.get_widget_config("thermistor:1");
    REQUIRE(cfg.contains("sensor"));
    REQUIRE(cfg["sensor"] == "bed");
    wc.set_widget_config("thermistor:1", {{"sensor", "extruder"}});
    REQUIRE(wc.get_widget_config("thermistor:1")["sensor"] == "extruder");

    // The highest instance number across all pages is 5.
    REQUIRE(wc.mint_instance_id("thermistor") == "thermistor:6");

    REQUIRE(wc.page_entries(1).size() == 3);
    wc.delete_entry("thermistor:1");
    REQUIRE(wc.page_entries(1).size() == 2);
    REQUIRE(wc.page_entries(1)[0].id == "thermistor:2");
    REQUIRE(wc.page_entries(0)[0].id == "shutdown");
}

TEST_CASE_METHOD(PanelWidgetConfigFixture,
                 "PanelWidgetConfig: remove_from_page deletes an added instance, parks a built-in",
                 "[panel_widget][widget_config][multipage]") {
    json w0 = json::array({{{"id", "shutdown"}, {"enabled", true}, {"col", 0}, {"row", 0}}});
    json w1 = json::array({
        {{"id", "shutdown"}, {"enabled", true}, {"col", 0}, {"row", 0}},
        {{"id", "thermistor:1"}, {"enabled", true}, {"col", 2}, {"row", 0}},
    });
    setup_with_pages({{"p0", w0}, {"p1", w1}}, 0, 2);
    PanelWidgetConfig wc("home", config);
    wc.load();
    REQUIRE(wc.page_entries(1).size() == 2);

    wc.remove_from_page(1, 1);
    REQUIRE(wc.page_entries(1).size() == 1);
    CHECK(wc.page_entries(1)[0].id == "shutdown");

    // A built-in stays listed for the catalog, off the grid, and only on the
    // page it was removed from.
    wc.remove_from_page(1, 0);
    REQUIRE(wc.page_entries(1).size() == 1);
    CHECK_FALSE(wc.page_entries(1)[0].enabled);
    CHECK_FALSE(wc.page_entries(1)[0].is_placed());
    CHECK(wc.page_entries(0)[0].enabled);
}

/// The page of every entry named @p id, one element per entry, in page order.
static std::vector<size_t> pages_holding(const PanelWidgetConfig& wc, const std::string& id) {
    std::vector<size_t> found;
    for (size_t p = 0; p < wc.page_count(); ++p) {
        for (const auto& e : wc.page_entries(p)) {
            if (e.id == id) {
                found.push_back(p);
            }
        }
    }
    return found;
}

TEST_CASE_METHOD(PanelWidgetConfigFixture,
                 "PanelWidgetConfig: page_is_populated asks for a placed entry",
                 "[panel_widget][widget_config][multipage][1638]") {
    json w0 = json::array({{{"id", "shutdown"}, {"enabled", true}, {"col", 0}, {"row", 0}}});
    json w1 = json::array({
        {{"id", "thermistor:1"}, {"enabled", false}, {"col", 0}, {"row", 0}},
        {{"id", "thermistor:2"}, {"enabled", true}},
    });
    setup_with_pages({{"p0", w0}, {"p1", w1}, {"p2", json::array()}}, 0, 3);

    PanelWidgetConfig wc("home", config);
    wc.load();
    CHECK(wc.page_is_populated(0));
    CHECK_FALSE(wc.page_is_populated(1)); // a disabled entry with a cell, an enabled one without
    CHECK_FALSE(wc.page_is_populated(2)); // no entries at all
    CHECK_FALSE(wc.page_is_populated(3)); // past the last page

    wc.page_entries_mut(1)[1].col = 1;
    wc.page_entries_mut(1)[1].row = 0;
    CHECK(wc.page_is_populated(1));
}

TEST_CASE_METHOD(
    PanelWidgetConfigFixture,
    "PanelWidgetConfig: place_entry leaves one entry per id, with its config, where told",
    "[panel_widget][widget_config][multipage][1638]") {
    const json shutdown = {{"id", "shutdown"}, {"enabled", true}, {"col", 0}, {"row", 0}};
    const json other = {{"id", "thermistor:2"}, {"enabled", true}, {"col", 0}, {"row", 0}};
    const json placed = {{"id", "thermistor:1"}, {"enabled", true}, {"col", 1}, {"row", 0}};
    json bed = placed;
    bed["config"] = {{"sensor", "bed"}};
    const json parked = {{"id", "thermistor:1"}, {"enabled", false}, {"col", -1}, {"row", -1}};
    json chamber = parked;
    chamber["config"] = {{"sensor", "chamber"}};

    struct Row {
        const char* what;
        std::vector<json> pages; // each a widget array
        const char* id;
        size_t page;
        int landed;          // index on the landing page; -1: refused
        size_t landing_size; // its entries afterwards
        const char* sensor;  // the placed entry's configured sensor
    };
    const Row rows[] = {
        {"moved from another page, appended with its config",
         {json::array({shutdown, bed}), json::array({other})},
         "thermistor:1",
         1,
         1,
         2,
         "bed"},
        {"already on the page, updated where it stands",
         {json::array({shutdown}), json::array({parked, other})},
         "thermistor:1",
         1,
         0,
         2,
         ""},
        {"held by no page, created",
         {json::array({shutdown}), json::array({other})},
         "thermistor:7",
         1,
         1,
         2,
         ""},
        {"the landing entry keeps its own config over a duplicate's",
         {json::array({shutdown, bed}), json::array({chamber})},
         "thermistor:1",
         1,
         0,
         1,
         "chamber"},
        {"an unconfigured landing entry takes a duplicate's config",
         {json::array({shutdown, bed}), json::array({parked})},
         "thermistor:1",
         1,
         0,
         1,
         "bed"},
        {"copies on three pages",
         {json::array({shutdown, parked}), json::array({parked, other}), json::array({parked})},
         "thermistor:1",
         1,
         0,
         2,
         ""},
        {"a page past the last",
         {json::array({shutdown, placed}), json::array()},
         "thermistor:1",
         2,
         -1,
         0,
         ""},
    };
    for (const auto& row : rows) {
        DYNAMIC_SECTION(row.what) {
            std::vector<std::pair<std::string, json>> pages;
            for (const auto& widgets : row.pages) {
                pages.push_back({"p" + std::to_string(pages.size()), widgets});
            }
            setup_with_pages(pages);
            PanelWidgetConfig wc("home", config);
            wc.load();
            // load() drops an id repeated within one page, so a landing page's twin is added
            // in memory.
            if (row.pages.size() == 3) {
                wc.page_entries_mut(1).push_back(
                    {"thermistor:1", false, json::object(), -1, -1, 1, 1});
            }
            const auto page0_before = wc.page_entries(0);

            REQUIRE(wc.place_entry(row.id, row.page, 2, 1, 2, 2) == row.landed);

            CHECK(wc.page_count() == row.pages.size());
            if (row.landed < 0) {
                CHECK(wc.page_entries(0) == page0_before); // not taken from its page
                continue;
            }
            CHECK(pages_holding(wc, row.id) == std::vector<size_t>{row.page});
            CHECK(wc.page_entries(row.page).size() == row.landing_size);
            const auto& e = wc.page_entries(row.page)[static_cast<size_t>(row.landed)];
            CHECK(e.id == row.id);
            CHECK(e.enabled);
            CHECK(e.col == 2);
            CHECK(e.row == 1);
            CHECK(e.colspan == 2);
            CHECK(e.rowspan == 2);
            CHECK(e.config.value("sensor", "") == row.sensor);
            CHECK(wc.page_entries(0).front().id == "shutdown");
        }
    }
}

TEST_CASE_METHOD(PanelWidgetConfigFixture,
                 "PanelWidgetConfig: a stuck ams(-1,-1) beside a placed filament swaps, and only "
                 "that shape",
                 "[panel_widget][widget_config][migration]") {
    struct Slot {
        bool enabled;
        int col, row;
    };
    struct Row {
        const char* what;
        const char* panel;
        Slot ams_in, fil_in;
        Slot ams_out, fil_out;
    };
    // Rows after the first break one condition of the stuck shape: ams enabled
    // but unplaced, filament enabled and placed, on the home panel.
    const Row rows[] = {
        {"stuck: ams takes filament's cell",
         "home",
         {true, -1, -1},
         {true, 3, 3},
         {true, 3, 3},
         {false, -1, -1}},
        {"ams disabled", "home", {false, -1, -1}, {true, 3, 3}, {false, -1, -1}, {true, 3, 3}},
        {"ams already placed", "home", {true, 2, 1}, {true, 3, 3}, {true, 2, 1}, {true, 3, 3}},
        {"filament disabled", "home", {true, -1, -1}, {false, 3, 3}, {true, -1, -1}, {false, 3, 3}},
        {"filament unplaced",
         "home",
         {true, -1, -1},
         {true, -1, -1},
         {true, -1, -1},
         {true, -1, -1}},
        {"a non-home panel",
         "other_panel",
         {true, -1, -1},
         {true, 3, 3},
         {true, -1, -1},
         {true, 3, 3}},
    };
    const auto check = [](const PanelWidgetEntry* e, const Slot& want) {
        REQUIRE(e != nullptr);
        CHECK(e->enabled == want.enabled);
        CHECK(e->col == want.col);
        CHECK(e->row == want.row);
    };
    for (const auto& row : rows) {
        DYNAMIC_SECTION(row.what) {
            const json widgets = json::array({
                {{"id", "ams"},
                 {"enabled", row.ams_in.enabled},
                 {"col", row.ams_in.col},
                 {"row", row.ams_in.row}},
                {{"id", "filament"},
                 {"enabled", row.fil_in.enabled},
                 {"col", row.fil_in.col},
                 {"row", row.fil_in.row}},
                {{"id", "printer_image"}, {"enabled", true}, {"col", 0}, {"row", 0}},
            });
            setup_with_pages({{"main", widgets}}, 0, -1, row.panel);

            PanelWidgetConfig wc(row.panel, config);
            wc.load();
            check(find_entry(wc.entries(), "ams"), row.ams_out);
            check(find_entry(wc.entries(), "filament"), row.fil_out);
        }
    }
}

namespace {

/// Writes panel_widgets/<preset>/home.json under the guard's config dir.
void write_seed(const ConfigDirGuard& guard, const std::string& preset, const json& seed) {
    std::filesystem::create_directories(guard.dir / "panel_widgets" / preset);
    std::ofstream out(guard.dir / "panel_widgets" / preset / "home.json");
    out << seed.dump();
}

const json* find_placed_widget(const json& widgets, const std::string& id) {
    for (const auto& w : widgets) {
        if (w.value("id", std::string{}) == id && w.value("enabled", false) &&
            w.value("col", -1) >= 0) {
            return &w;
        }
    }
    return nullptr;
}

/// A seed that removes the temperature graph and replaces the spool slot's large placement.
const json kOverlaySeed = {
    {"anchors",
     {{{"id", "temp_graph"}, {"remove", true}},
      {{"slot", "spool_env"},
       {"placements", {{"large", {{"col", 8}, {"row", 0}, {"colspan", 4}, {"rowspan", 2}}}}},
       {"alternatives", {{{"cells", {{{"candidates", {"clock"}}, {"at", {0, 0, 4, 2}}}}}}}}}}},
    {"disabled", {{"large", {"temp_graph"}}}}};

} // namespace

TEST_CASE_METHOD(PanelWidgetConfigFixture,
                 "a preset seed overlays the default and stays on it through every rebuild",
                 "[panel_widget_config][preset]") {
    ConfigDirGuard guard("preset-overlay");
    helix::test::ScopedBreakpoint bp(UiBreakpoint::Large);

    auto load_preset = [&](PanelWidgetConfig& wc, const char* preset) {
        setup_empty_config();
        if (preset) {
            ConfigTestAccess::data(config)["printers"]["default"]["preset"] = preset;
        }
        wc.load();
    };
    auto placed = [](const PanelWidgetConfig& wc, const char* id) -> const PanelWidgetEntry* {
        const auto* e = find_entry(wc.page_entries(0), id);
        return e && e->enabled && e->has_grid_position() ? e : nullptr;
    };
    auto expect_overlay = [&](const PanelWidgetConfig& wc) {
        CHECK(placed(wc, "temp_graph") == nullptr);
        const auto* clock = placed(wc, "clock");
        REQUIRE(clock != nullptr);
        CHECK(clock->col == 8);
        CHECK(clock->row == 0);
        CHECK(clock->colspan == 4);
        CHECK(clock->rowspan == 2);
        CHECK(placed(wc, "printer_image") != nullptr); // the rest of the base table stands
        CHECK(placed(wc, "print_status") != nullptr);
    };

    // Without a seed the large table places the temperature graph and no clock.
    PanelWidgetConfig plain("home", config);
    load_preset(plain, nullptr);
    plain.save();
    const json base = get_saved_page0_widgets();
    plain.apply_pending_anchors(24, 12);
    REQUIRE(placed(plain, "temp_graph") != nullptr);
    REQUIRE(placed(plain, "clock") == nullptr);

    write_seed(guard, "testp", kOverlaySeed);
    PanelWidgetConfig unknown("home", config);
    load_preset(unknown, "no_such_seed");
    unknown.save();
    CHECK(get_saved_page0_widgets() == base);

    PanelWidgetConfig wc("home", config);
    load_preset(wc, "testp");
    // The default block is what lets the layout re-resolve and what a Reset re-arms; an
    // unstamped seed would read as a user edit.
    CHECK(wc.is_unedited_default());
    expect_overlay(wc);
    wc.save();
    const json saved = get_printer_data()["panel_widgets"]["home"];
    REQUIRE(has_page_default(saved));
    CHECK(page_default(saved).contains("hash"));

    REQUIRE(wc.has_pending_anchors());
    wc.apply_pending_anchors(24, 12);
    CHECK_FALSE(wc.has_pending_anchors());
    CHECK(wc.is_unedited_default());
    expect_overlay(wc);

    REQUIRE(wc.reresolve_default_if_changed(20, 12));
    CHECK(wc.is_unedited_default());
    CHECK(placed(wc, "temp_graph") == nullptr);

    wc.add_page();
    REQUIRE_FALSE(wc.is_unedited_default());
    wc.reset_to_defaults();
    CHECK(wc.is_unedited_default());
    expect_overlay(wc);
    wc.apply_pending_anchors(24, 12);
    expect_overlay(wc);
}

// A layout that names no coordinate system
//
// From config version 24 on, a panel node that places widgets also says which
// system its numbers count in: `grid` for tracks, `layout_units` for pre-v22
// cells. A node carrying `pages` with a placed widget and neither key is one a
// build older than its own version stamp re-serialized — those builds write
// `pages`/`main_page_index`/`next_page_id` and drop everything else, leaving
// coordinates behind with nothing to read them against.
//
// Detection is conservative in one direction: a missed case scrambles a
// dashboard, but a false one resets a dashboard that was fine. The negatives
// below are the shapes that legitimately reach load() and must be left alone.

namespace {

/// A widget the defaults builder turns ON, so a saved layout that turns it OFF
/// reads differently depending on whether the layout survived the load.
std::string an_enabled_default_widget() {
    for (const auto& e : PanelWidgetConfig::build_default_grid()) {
        if (e.enabled) {
            return e.id;
        }
    }
    return {};
}

/// One home node in the pages format, placing @p id at (3,5) and hiding it.
json placed_home_node(const std::string& id) {
    json widgets = json::array({json{
        {"id", id}, {"enabled", false}, {"col", 3}, {"row", 5}, {"colspan", 2}, {"rowspan", 2}}});
    return json{{"main_page_index", 0},
                {"next_page_id", 1},
                {"pages", json::array({json{{"id", "main"}, {"widgets", widgets}}})}};
}

} // namespace

TEST_CASE("PanelWidgetConfig: has_uninterpretable_coordinates flags only a placed, unnamed "
          "layout at version 24 or later",
          "[panel_widget_config][unnamed_units]") {
    struct Row {
        const char* what;
        json node;
        int version;
        bool detected;
    };
    const json placed = placed_home_node("printer_image");
    json with_grid = placed;
    with_grid["grid"] = "12x24";
    json with_cells = placed;
    with_cells["layout_units"] = "cells_v21";
    with_cells["legacy_rows"] = 14;
    json unplaced = placed;
    unplaced["pages"][0]["widgets"][0].erase("col");
    unplaced["pages"][0]["widgets"][0].erase("row");
    const Row rows[] = {
        {"placed, unnamed, version 24", placed, 24, true},
        // The keys stay mandatory as the version climbs: a later stamp is no escape.
        {"placed, unnamed, version 30", placed, 30, true},
        {"a grid signature names the tracks", with_grid, 24, false},
        {"a cells tag names pre-v22 units", with_cells, 24, false},
        {"below version 24 nothing is named, as expected", placed, 23, false},
        {"version 0", placed, 0, false},
        {"a fresh install has no panel node (null)", json(), 24, false},
        {"a fresh install has no panel node (object)", json::object(), 24, false},
        {"a fresh install has no panel node (array)", json::array(), 24, false},
        {"a layout that places nothing has no coordinate to misread", unplaced, 24, false},
    };
    for (const auto& row : rows) {
        CAPTURE(row.what);
        CHECK(PanelWidgetConfig::has_uninterpretable_coordinates(row.node, row.version) ==
              row.detected);
    }
}

TEST_CASE_METHOD(PanelWidgetConfigFixture,
                 "PanelWidgetConfig: a layout naming no coordinate system re-anchors from defaults",
                 "[panel_widget_config][unnamed_units]") {
    const std::string id = an_enabled_default_widget();
    REQUIRE_FALSE(id.empty());

    setup_with_widgets(placed_home_node(id));
    get_data()["config_version"] = 24;

    PanelWidgetConfig wc("home", config);
    wc.load();

    // The saved layout is gone, replaced by the defaults: the widget it hid is
    // back on, and the anchors are pending because no grid has been measured.
    CHECK(wc.is_enabled(id));
    CHECK(wc.has_pending_anchors());
    CHECK(wc.grid_signature().empty());

    // ...and the rebuild is what a later load reads, not a one-run repair.
    wc.save();
    auto root = get_saved_root();
    REQUIRE(root.is_object());
    REQUIRE(has_page_default(root));
    CHECK(page_default(root).value("signature", "x").empty());
    CHECK_FALSE(root.contains("anchors"));
    bool found = false;
    for (const auto& w : get_saved_page0_widgets()) {
        if (w.value("id", "") == id) {
            found = true;
            CHECK(w.value("enabled", false));
        }
    }
    CHECK(found);
}

// A node that outlived the build that wrote it

TEST_CASE_METHOD(PanelWidgetConfigFixture,
                 "PanelWidgetConfig: save keeps panel keys this build does not know",
                 "[panel_widget_config][migration][1460]") {
    // A newer build keeps its layout state as siblings of "pages" in this same
    // node, and a config it wrote reaches this build whenever someone rolls
    // back an update channel. Nothing above this level protects the subtree:
    // the version guard leaves the document unmigrated, but save() runs on
    // roughly the first populate of every panel, so a node assigned wholesale
    // here drops those keys with no user action at all
    // (prestonbrown/helixscreen#1460).
    json node = placed_home_node("printer_image");
    node["grid"] = "12x24";
    node["future_layout_v99"] = json{{"rails", json::array({1, 2, 3})}, {"origin", "centre"}};
    node["future_scalar"] = 7;
    setup_with_widgets(node);

    PanelWidgetConfig wc("home", config);
    wc.load();
    wc.save();

    // Each key is proven present before it is read: operator[] on a missing key
    // of a const object aborts, which would bury the name that went missing.
    const json saved = get_saved_root();
    REQUIRE(saved.contains("future_layout_v99"));
    CHECK(saved["future_layout_v99"]["origin"] == "centre");
    CHECK(saved["future_layout_v99"]["rails"].size() == 3);
    REQUIRE(saved.contains("future_scalar"));
    CHECK(saved["future_scalar"] == 7);

    // The keys this build owns still come from its own state, not from what
    // the node happened to arrive holding.
    REQUIRE(saved.contains("grid"));
    CHECK(saved["grid"] == "12x24");
    REQUIRE(saved.contains("pages"));
}

// Unknown widget ids: a plugin's placement outlives the plugin
//
// A plugin widget id (gone-plug__tile) has a definition only while its plugin
// is loaded. The layout must keep the entry verbatim across any number of
// saves, so the widget returns to its cell when the plugin comes back.

TEST_CASE_METHOD(PanelWidgetConfigFixture,
                 "an unknown widget id survives save, page removal and a parked-grid restore",
                 "[panel_widget][widget_config]") {
    const json unknown = {{"id", "gone-plug__tile"},
                          {"enabled", true},
                          {"col", 2},
                          {"row", 0},
                          {"colspan", 2},
                          {"rowspan", 2}};
    // How many saved entries, on any page, are exactly the unknown one.
    const auto saved_copies = [this, &unknown]() {
        int n = 0;
        const json root = get_saved_root();
        for (const auto& page : root["pages"]) {
            for (const auto& item : page["widgets"]) {
                n += item == unknown;
            }
        }
        return n;
    };

    SECTION("load and save, twice") {
        setup_with_pages(
            {{"main", json::array({{{"id", "print_status"}, {"enabled", true}}, unknown})}});
        PanelWidgetConfig wc("home", config);
        wc.load();
        for (const auto& e : wc.page_entries(0)) {
            CHECK(e.id != "gone-plug__tile"); // not rendered
        }
        wc.save();
        CHECK(saved_copies() == 1);

        PanelWidgetConfig again("home", config);
        again.load();
        again.save();
        CHECK(saved_copies() == 1); // kept once, not duplicated per save
    }
    SECTION("removing the page that holds it") {
        setup_with_pages({{"main", json::array()}, {"extra", json::array({unknown})}});
        PanelWidgetConfig wc("home", config);
        wc.load();
        REQUIRE(wc.remove_page(1));
        wc.save();
        CHECK(saved_copies() == 1);
    }
    SECTION("restoring a parked layout") {
        setup_with_pages(
            {{"main", json::array({{{"id", "print_status"}, {"enabled", true}}, unknown})}});
        // Stamp the grid the layout was arranged on, or the first switch adopts
        // it without parking anything.
        get_printer_data()["panel_widgets"]["home"]["grid"] = "24x12";
        PanelWidgetConfig wc("home", config);
        wc.load();
        wc.switch_to_grid(12, 6);  // parks the 24x12 arrangement, seeds 12x6 from it
        wc.switch_to_grid(24, 12); // restores the parked 24x12 arrangement
        CHECK(saved_copies() == 1);
    }
}

TEST_CASE_METHOD(PanelWidgetConfigFixture,
                 "PanelWidgetConfig: a new printer's default is written at READY, not at load",
                 "[panel_widget_config][unnamed_units][multi-printer]") {
    // A default built at load can hold the previous printer's capability values after a
    // live switch, so nothing is saved until the READY resolve; the next load must then
    // read what that wrote.
    setup_empty_config();
    get_data()["config_version"] = 30;
    PanelWidgetConfig first("home", config);
    first.load();
    CHECK(first.has_pending_anchors());
    CHECK_FALSE(get_printer_data().contains("panel_widgets"));

    REQUIRE(first.reresolve_default_if_changed(12, 8, /*persist=*/true));
    first.flush_pending_save();
    const json saved = get_printer_data()["panel_widgets"]["home"];
    REQUIRE(has_page_default(saved));
    REQUIRE_FALSE(page_default(saved).value("signature", "").empty());
    REQUIRE(saved.contains("grid"));

    CHECK_FALSE(PanelWidgetConfig::has_uninterpretable_coordinates(saved, 30));
}

namespace {
const PanelWidgetDef* first_def_where(bool default_enabled, bool multi_instance) {
    for (const auto& def : get_all_widget_defs()) {
        if (def.default_enabled == default_enabled && def.multi_instance == multi_instance) {
            return &def;
        }
    }
    return nullptr;
}

const PanelWidgetDef* first_default_off_def() {
    for (const auto& def : get_all_widget_defs()) {
        if (!def.default_enabled) {
            return &def;
        }
    }
    return nullptr;
}

json widget_json(const std::string& id, bool enabled, int col, int row, int colspan, int rowspan,
                 const json& config = json()) {
    json item = {{"id", id},   {"enabled", enabled}, {"col", col},
                 {"row", row}, {"colspan", colspan}, {"rowspan", rowspan}};
    if (!config.is_null()) {
        item["config"] = config;
    }
    return item;
}
} // namespace

// Save omits only what the reader re-appends: an entry off by default, disabled, unplaced,
// unconfigured, at its registry spans, under its base id, on the first page. Each other row
// breaks one of those, so it must survive a save and reload field for field.
TEST_CASE_METHOD(PanelWidgetConfigFixture,
                 "PanelWidgetConfig: save omits only the appended default's own shape",
                 "[panel_widget][widget_config]") {
    const auto* off_def = first_default_off_def();
    // Every widget on by default may also be copied; the base id is the one kept.
    const auto* on_def = first_def_where(true, true);
    const auto* multi_def = first_def_where(false, true);
    REQUIRE(off_def != nullptr);
    REQUIRE(on_def != nullptr);
    REQUIRE(multi_def != nullptr);
    const std::string off = off_def->id;
    const int cs = off_def->colspan;
    const int rs = off_def->rowspan;

    struct Case {
        const char* why;
        json entry;
        size_t page;
        bool omitted = false;
    };
    const std::vector<Case> cases = {
        {"left at its appended default", widget_json(off, false, -1, -1, cs, rs), 0, true},
        {"enabled, awaiting auto-place", widget_json(off, true, -1, -1, cs, rs), 0},
        {"column only", widget_json(off, false, 0, -1, cs, rs), 0},
        {"row only", widget_json(off, false, -1, 0, cs, rs), 0},
        {"configured", widget_json(off, false, -1, -1, cs, rs, {{"k", "v"}}), 0},
        {"non-default colspan", widget_json(off, false, -1, -1, cs + 1, rs), 0},
        {"non-default rowspan", widget_json(off, false, -1, -1, cs, rs + 1), 0},
        {"on by default", widget_json(on_def->id, false, -1, -1, on_def->colspan, on_def->rowspan),
         0},
        {"multi-instance id",
         widget_json(std::string(multi_def->id) + ":3", false, -1, -1, multi_def->colspan,
                     multi_def->rowspan),
         0},
        {"second page", widget_json(off, false, -1, -1, cs, rs), 1},
    };

    for (const auto& c : cases) {
        CAPTURE(c.why);
        const std::string id = c.entry["id"].get<std::string>();
        json page0 = json::array();
        json page1 = json::array();
        (c.page == 0 ? page0 : page1).push_back(c.entry);
        setup_with_pages({{"main", page0}, {"p2", page1}});

        PanelWidgetConfig wc1("home", config);
        wc1.load();
        wc1.save();

        const json saved = get_saved_root()["pages"][c.page]["widgets"];
        auto in_saved = std::find_if(saved.begin(), saved.end(),
                                     [&](const json& item) { return item["id"] == id; });
        REQUIRE((in_saved == saved.end()) == c.omitted);
        if (c.omitted) {
            continue;
        }

        PanelWidgetConfig wc2("home", config);
        wc2.load();
        const auto& entries = wc2.page_entries(c.page);
        auto it = std::find_if(entries.begin(), entries.end(),
                               [&](const PanelWidgetEntry& e) { return e.id == id; });
        REQUIRE(it != entries.end());
        CHECK(it->enabled == c.entry["enabled"].get<bool>());
        CHECK(it->col == c.entry["col"].get<int>());
        CHECK(it->row == c.entry["row"].get<int>());
        CHECK(it->colspan == c.entry["colspan"].get<int>());
        CHECK(it->rowspan == c.entry["rowspan"].get<int>());
        CHECK(it->config == c.entry.value("config", json::object()));
    }
}

TEST_CASE_METHOD(
    PanelWidgetConfigFixture,
    "PanelWidgetConfig: the default block says whether the arrangement is the builder's",
    "[panel_widget_config][default_block][unnamed_units]") {
    setup_empty_config();
    PanelWidgetConfig wc("home", config);
    wc.load();
    REQUIRE(wc.has_pending_anchors());

    wc.apply_pending_anchors(12, 8);
    CHECK_FALSE(wc.has_pending_anchors());
    const std::string sig = wc.default_signature();
    CHECK(sig.find("|12|8|") != std::string::npos);
    CHECK(wc.is_unedited_default());

    // The builder's page resolves for a new grid rather than keeping a port; the old
    // arrangement is parked with its grid and comes back with it.
    wc.switch_to_grid(10, 8);
    CHECK(wc.default_signature().empty());
    CHECK(wc.has_pending_anchors());
    CHECK(wc.is_unedited_default());
    REQUIRE(has_page_default(get_saved_root()));
    CHECK(page_default(get_saved_root()).value("signature", "x").empty());
    const json parked = get_saved_root()["parked_grids"]["12x8"];
    REQUIRE(has_page_default(parked));
    CHECK(page_default(parked).value("signature", "") == sig);
    wc.switch_to_grid(12, 8);
    CHECK(wc.default_signature() == sig);

    // A reload reads the block back; moving a placed widget makes the layout the user's.
    PanelWidgetConfig again("home", config);
    again.load();
    CHECK(again.default_signature() == sig);
    CHECK(again.is_unedited_default());
    const auto& page = again.page_entries(0);
    auto placed = std::find_if(page.begin(), page.end(),
                               [](const PanelWidgetEntry& e) { return e.is_placed(); });
    REQUIRE(placed != page.end());
    const std::string id = placed->id;
    again.place_entry(id, 0, placed->col, placed->row + 1, placed->colspan, placed->rowspan);
    CHECK_FALSE(again.is_unedited_default());
    // Per-widget config is outside the hash.
    PanelWidgetConfig third("home", config);
    third.load();
    third.set_widget_config(id, json{{"style", "x"}});
    CHECK(third.is_unedited_default());

    // A pending default saves placed widgets and a block but no grid. The block names the
    // coordinates, so the layout loads as written.
    const std::string on = an_enabled_default_widget();
    REQUIRE_FALSE(on.empty());
    json node = placed_home_node(on);
    node["default"] = json{{"signature", ""}, {"hash", ""}};
    REQUIRE_FALSE(node.contains("grid"));
    setup_with_widgets(node);
    get_data()["config_version"] = 30;
    CHECK_FALSE(PanelWidgetConfig::has_uninterpretable_coordinates(node, 30));
    PanelWidgetConfig pending("home", config);
    pending.load();
    CHECK(pending.has_pending_anchors());
    CHECK_FALSE(pending.is_enabled(on));

    // A layout with no block is the user's.
    node = placed_home_node("printer_image");
    node["grid"] = "12x8";
    setup_with_widgets(node);
    PanelWidgetConfig users("home", config);
    users.load();
    CHECK_FALSE(users.is_unedited_default());
    CHECK(users.default_signature().empty());
    CHECK_FALSE(users.has_pending_anchors());
}

TEST_CASE_METHOD(PanelWidgetConfigFixture,
                 "PanelWidgetConfig: the older pending tag reads as a pending default block",
                 "[panel_widget_config][default_block]") {
    json node = placed_home_node("printer_image");
    node["anchors"] = "pending";
    setup_with_widgets(node);
    get_data()["config_version"] = 30;

    PanelWidgetConfig wc("home", config);
    wc.load();
    CHECK(wc.has_pending_anchors());
    CHECK(wc.default_signature().empty());

    wc.save();
    const json saved = get_saved_root();
    CHECK_FALSE(saved.contains("anchors"));
    REQUIRE(has_page_default(saved));
    CHECK(page_default(saved).value("signature", "x").empty());
}

namespace {

json import_widget(const char* id, int col, int row, int colspan, int rowspan,
                   const json& config = json::object()) {
    json w{{"id", id},   {"enabled", true},    {"col", col},
           {"row", row}, {"colspan", colspan}, {"rowspan", rowspan}};
    if (!config.empty()) {
        w["config"] = config;
    }
    return w;
}

helix::home_layout::ParsedLayout make_import(int cols, int rows, const json& widgets,
                                             int main_page_index = 0) {
    json payload{{"pages", json::array({json{{"id", "main"}, {"widgets", widgets}}})},
                 {"main_page_index", main_page_index}};
    return {cols, rows, payload};
}

/// A 12x8 arrangement holding a widget with per-widget config.
json source_widgets_12x8() {
    return json::array({import_widget("printer_image", 0, 0, 4, 4),
                        import_widget("print_status", 4, 0, 6, 4, json{{"style", "compact"}}),
                        import_widget("temperature", 0, 4, 2, 2),
                        import_widget("fan", 2, 4, 2, 2)});
}

const PanelWidgetEntry* find_entry(const PanelWidgetConfig& wc, const std::string& id) {
    for (const auto& page : wc.pages()) {
        for (const auto& e : page.widgets) {
            if (e.id == id) {
                return &e;
            }
        }
    }
    return nullptr;
}

/// Everything the pages hold, for an exact before/after comparison.
json pages_json(const PanelWidgetConfig& wc) {
    json out = json::array();
    for (const auto& page : wc.pages()) {
        json widgets = json::array();
        for (const auto& e : page.widgets) {
            widgets.push_back({e.id, e.enabled, e.config, e.col, e.row, e.colspan, e.rowspan});
        }
        out.push_back({page.id, widgets, page.retained});
    }
    return json{{"pages", out}, {"main", wc.main_page_index()}};
}

/// A client holding its own default on 16x10, now showing 12x8: one parked grid.
void prepare_client_with_parked_grid(PanelWidgetConfig& wc) {
    wc.load();
    wc.apply_pending_anchors(16, 10);
    wc.switch_to_grid(12, 8);
}

} // namespace

TEST_CASE_METHOD(PanelWidgetConfigFixture,
                 "import_layout: the import lands in bounds on any grid and is the user's layout",
                 "[widget_config][import_layout]") {
    std::set<std::string> screen_defaults;
    for (const auto& e : PanelWidgetConfig::build_default_grid()) {
        if (e.enabled && is_screen_scoped(e.id)) {
            screen_defaults.insert(e.id);
        }
    }
    REQUIRE_FALSE(screen_defaults.empty());

    // Oversized spans and negative origins are clamped, never left off-grid.
    const json off_grid =
        json::array({import_widget("print_status", 0, 0, 999, 4),
                     import_widget("temperature", -5, 4, 2, 2), import_widget("fan", 4, 4, 2, 2)});
    struct Row {
        const char* what;
        json src; // authored for 12x8
        int cols, rows;
        bool copied; // every placement lands exactly as authored
    };
    const Row rows[] = {
        {"the same grid", source_widgets_12x8(), 12, 8, true},
        {"a narrower grid", source_widgets_12x8(), 10, 8, false},
        {"a larger grid", source_widgets_12x8(), 16, 10, false},
        {"off-grid placements", off_grid, 12, 8, false},
    };
    for (const auto& row : rows) {
        DYNAMIC_SECTION(row.what) {
            setup_empty_config();
            PanelWidgetConfig wc("home", config);
            prepare_client_with_parked_grid(wc);
            REQUIRE(get_saved_root().contains("parked_grids"));

            json with_unknown = row.src;
            with_unknown.push_back(import_widget("no_such_widget", 10, 0, 2, 2));
            REQUIRE(wc.import_layout(make_import(12, 8, with_unknown), row.cols, row.rows));

            const std::string grid = std::to_string(row.cols) + "x" + std::to_string(row.rows);
            CHECK(wc.grid_signature() == grid);
            CHECK(get_saved_root().value("grid", "") == grid);
            CHECK_FALSE(get_saved_root().contains("parked_grids"));
            CHECK_FALSE(wc.is_unedited_default());
            CHECK_FALSE(wc.has_pending_anchors());
            CHECK(wc.default_signature().empty());
            CHECK_FALSE(wc.reresolve_default_if_changed(row.cols, row.rows));
            CHECK_FALSE(has_page_default(get_saved_root()));

            for (const auto& w : row.src) {
                const std::string id = w["id"].get<std::string>();
                INFO("widget " << id);
                const auto* e = find_entry(wc, id);
                REQUIRE(e != nullptr);
                CHECK(e->enabled);
                CHECK(e->config == w.value("config", json::object()));
                if (row.copied) {
                    CHECK(e->col == w["col"].get<int>());
                    CHECK(e->row == w["row"].get<int>());
                    CHECK(e->colspan == w["colspan"].get<int>());
                    CHECK(e->rowspan == w["rowspan"].get<int>());
                }
            }
            int placed = 0;
            for (const auto& page : wc.pages()) {
                for (const auto& e : page.widgets) {
                    if (!e.has_grid_position()) {
                        continue;
                    }
                    INFO("widget " << e.id << " at " << e.col << "," << e.row << " span "
                                   << e.colspan << "x" << e.rowspan);
                    CHECK(e.col >= 0);
                    CHECK(e.row >= 0);
                    CHECK(e.col + e.colspan <= row.cols);
                    CHECK(e.row + e.rowspan <= row.rows);
                    ++placed;
                }
            }
            CHECK(placed > 0);

            // The client's own screen-scoped defaults are appended unplaced.
            const auto& main = wc.pages()[wc.main_page_index()].widgets;
            for (const auto& id : screen_defaults) {
                INFO("widget " << id);
                CHECK(std::count_if(main.begin(), main.end(),
                                    [&](const PanelWidgetEntry& e) { return e.id == id; }) == 1);
                CHECK(wc.is_enabled(id));
                CHECK_FALSE(wc.is_placed(id));
            }

            // An id with no definition is kept aside for its plugin, not placed.
            CHECK(find_entry(wc, "no_such_widget") == nullptr);
            const json& retained = wc.pages()[0].retained;
            REQUIRE(retained.is_array());
            REQUIRE(retained.size() == 1);
            CHECK(retained[0]["id"] == "no_such_widget");
        }
    }
}

TEST_CASE_METHOD(PanelWidgetConfigFixture,
                 "import_layout: an unusable import is rejected and changes nothing",
                 "[widget_config][import_layout]") {
    setup_empty_config();
    PanelWidgetConfig wc("home", config);
    prepare_client_with_parked_grid(wc);

    const auto pages_before = pages_json(wc);
    const std::string grid_before = wc.grid_signature();
    const std::string signature_before = wc.default_signature();
    const bool unedited_before = wc.is_unedited_default();
    const json saved_before = get_saved_root();
    REQUIRE(saved_before.contains("parked_grids"));

    SECTION("import of only screen-scoped widgets is rejected") {
        CHECK_FALSE(wc.import_layout(
            make_import(12, 8, json::array({import_widget("clock", 0, 0, 4, 2)})), 12, 8));
    }
    SECTION("import whose pages are all empty is rejected") {
        json payload{{"pages", json::array({json{{"id", "main"}, {"widgets", json::array()}},
                                            json{{"id", "p2"}, {"widgets", json::array()}}})},
                     {"main_page_index", 0}};
        CHECK_FALSE(wc.import_layout({12, 8, payload}, 12, 8));
    }
    SECTION("import holding only unknown widgets is rejected") {
        CHECK_FALSE(wc.import_layout(
            make_import(12, 8, json::array({import_widget("no_such_widget", 0, 0, 2, 2)})), 12, 8));
    }
    SECTION("a non-positive grid is rejected") {
        CHECK_FALSE(wc.import_layout(make_import(12, 8, source_widgets_12x8()), 0, 8));
        CHECK_FALSE(wc.import_layout(make_import(12, 8, source_widgets_12x8()), 12, -1));
        CHECK_FALSE(wc.import_layout(make_import(0, 8, source_widgets_12x8()), 12, 8));
    }

    CHECK(pages_json(wc) == pages_before);
    CHECK(wc.grid_signature() == grid_before);
    CHECK(wc.default_signature() == signature_before);
    CHECK(wc.is_unedited_default() == unedited_before);
    CHECK(get_saved_root() == saved_before);
}
