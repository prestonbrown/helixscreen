// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_widget_catalog_categories.cpp
 * @brief Add Widget catalog: category grouping and two-level teardown (#1016)
 *
 * The catalog is a flat file-static state machine with three teardown paths that
 * must each fire on_close exactly once, and it now has a sub-page pushed on top
 * of it. These tests pin both halves: that the grouping partitions the registry
 * exactly, and that diving in and out never loses or double-fires the callback
 * GridEditMode relies on to un-hide its dots overlay.
 */

#include "ui_modal.h"
#include "ui_nav_manager.h"
#include "ui_widget_catalog_overlay.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/config_test_access.h"
#include "../test_helpers/press_wash_probe.h"
#include "../test_helpers/process_async_timers.h"
#include "../test_helpers/scoped_single_instance_def.h"
#include "config.h"
#include "core/update_queue.h"
#include "display_settings_manager.h"
#include "grid_layout.h"
#include "misc/lv_timer_private.h"
#include "panel_widget_config.h"
#include "panel_widget_manager.h"
#include "panel_widget_registry.h"
#include "scope_exit.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <set>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix;

namespace {

/// Direct children of a container — the catalog builds one row per entry, so the
/// child count IS the row count.
uint32_t child_count(lv_obj_t* obj) {
    return obj ? lv_obj_get_child_count(obj) : 0;
}

/// header_bar renders its title with text_transform="uppercase", so the rendered
/// string is compared case-insensitively against the category name.
std::string upper(std::string s) {
    for (char& c : s) {
        c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    }
    return s;
}

std::string lower(std::string s) {
    for (char& c : s) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return s;
}

/// Independent mirror of the catalog's gate rule: a def is unavailable when its
/// gate subject exists and reads 0. Derived here from the registry and the live
/// subjects so the tests never trust the implementation's own helper.
bool def_is_gated_here(const PanelWidgetDef& def) {
    if (!def.hardware_gate_subject) {
        return false;
    }
    lv_subject_t* gate = lv_xml_get_subject(nullptr, def.hardware_gate_subject);
    return gate && lv_subject_get_int(gate) == 0;
}

/// Open every hardware gate the fixture has subjects for.
void open_all_gates() {
    for (const auto& def : get_all_widget_defs()) {
        if (lv_subject_t* gate = def.hardware_gate_subject
                                     ? lv_xml_get_subject(nullptr, def.hardware_gate_subject)
                                     : nullptr) {
            lv_subject_set_int(gate, 1);
        }
    }
}

/// The label text of a setting_action_row.
std::string row_label(lv_obj_t* row) {
    lv_obj_t* label = lv_obj_find_by_name(row, "label");
    return label ? lv_label_get_text(label) : std::string();
}

/// Find a row inside @p group whose label is exactly @p text (labels render
/// lv_tr'd English under the fixture's reset language).
lv_obj_t* row_with_label(lv_obj_t* group, const std::string& text) {
    if (!group) {
        return nullptr;
    }
    for (uint32_t i = 0; i < lv_obj_get_child_count(group); i++) {
        lv_obj_t* row = lv_obj_get_child(group, static_cast<int32_t>(i));
        if (row && row_label(row) == text) {
            return row;
        }
    }
    return nullptr;
}

/// Defs of @p category readable as available here, in registry order — derived
/// without the overlay's own helpers.
std::vector<std::string> available_ids_in_category(WidgetCategory category) {
    std::vector<std::string> ids;
    for (const auto& def : get_all_widget_defs()) {
        if (def.category == category && !def_is_gated_here(def)) {
            ids.push_back(def.id);
        }
    }
    return ids;
}

/// Every label text anywhere under a widget.
void collect_labels(lv_obj_t* obj, std::vector<std::string>& out) {
    for (uint32_t i = 0; i < lv_obj_get_child_count(obj); i++) {
        lv_obj_t* child = lv_obj_get_child(obj, static_cast<int32_t>(i));
        if (!child) {
            continue;
        }
        if (lv_obj_check_type(child, &lv_label_class)) {
            out.push_back(lv_label_get_text(child) ? lv_label_get_text(child) : "");
        }
        collect_labels(child, out);
    }
}

} // namespace

// Fixture

class WidgetCatalogCategoryFixture : public LVGLUITestFixture {
  public:
    WidgetCatalogCategoryFixture() {
        // Overlay close callbacks reach us either synchronously (animations off)
        // or via lv_async_call after the slide-out completes. Switching
        // animations off takes the wall-clock timing out of the assertions
        // without changing which callback runs — both paths converge on the same
        // registered close callback. Restored in the destructor: it is a
        // process-wide setting and the next test did not ask for it.
        animations_were_enabled_ = DisplaySettingsManager::instance().get_animations_enabled();
        DisplaySettingsManager::instance().set_animations_enabled(false);

        // Production keeps the active root panel at panel_stack_[0], and overlay
        // code reads panel_stack_.back() to find what sits beneath. Without this
        // the second push still looks like the first.
        for (auto& p : root_panels_) {
            p = lv_obj_create(lv_screen_active());
        }
        NavigationManager::instance().set_panels(root_panels_.data());
        NavigationManager::instance().set_active(PanelId::Home);
        settle();

        ConfigTestAccess::data(config_) = json::object();
        widget_config_ = std::make_unique<PanelWidgetConfig>("home", config_);
        widget_config_->load();
    }

    ~WidgetCatalogCategoryFixture() override {
        // Never leave the file-static catalog state open — the next test's
        // show() would warn and no-op.
        force_close();
        // The teardown chain is queue -> queue -> lv_obj_delete_async, so a
        // single drain leaves a deletion armed against widgets this fixture is
        // about to free. settle() runs both halves to exhaustion.
        settle();
        // NavigationManager holds panel_widgets_ / panel_stack_ pointers into the
        // screen the base fixture is about to delete.
        NavigationManager::instance().deinit_subjects();
        DisplaySettingsManager::instance().set_animations_enabled(animations_were_enabled_);
    }

    /// Run the queue until the two-level teardown has fully unwound.
    ///
    /// go_back() runs its whole body through UpdateQueue, and the catalog's own
    /// pop is queued *behind* the sub-page's pop, so the second pop is only
    /// enqueued once the first batch has run. One drain is never enough.
    void settle() {
        for (int i = 0; i < 4; i++) {
            helix::ui::UpdateQueue::instance().drain();
            process_lvgl(10);
        }
    }

    void force_close() {
        auto& nav = NavigationManager::instance();
        for (int i = 0; i < 4 && WidgetCatalogOverlay::active_root(); i++) {
            nav.go_back();
            settle();
        }
    }

    /// Open the catalog and let the push land.
    void open_catalog() {
        WidgetCatalogOverlay::show(
            lv_screen_active(), *widget_config_,
            [this](const std::string& id) { selected_ids_.push_back(id); },
            [this]() { close_count_++; });
        settle();
    }

    /// The <setting_group> holding the top-level category rows.
    static lv_obj_t* category_group() {
        lv_obj_t* root = WidgetCatalogOverlay::active_root();
        return root ? lv_obj_find_by_name(root, "category_group") : nullptr;
    }

    /// The sub-page scroll container holding one row per widget in the category.
    static lv_obj_t* category_scroll() {
        lv_obj_t* page = WidgetCatalogOverlay::active_category_root();
        return page ? lv_obj_find_by_name(page, "catalog_scroll") : nullptr;
    }

    /// Tap the top-level row whose label is a category's display name.
    void dive_category(const WidgetCategoryDef& cat) {
        lv_obj_t* group = category_group();
        REQUIRE(group != nullptr);
        lv_obj_t* row = row_with_label(group, cat.display_name);
        INFO("category row: " << cat.display_name);
        REQUIRE(row != nullptr);
        lv_obj_send_event(row, LV_EVENT_CLICKED, nullptr);
        settle();
    }

    /// Tap the trailing "Unavailable on this printer" row.
    void dive_unavailable() {
        lv_obj_t* group = category_group();
        REQUIRE(group != nullptr);
        lv_obj_t* row = row_with_label(group, "Unavailable on this printer");
        REQUIRE(row != nullptr);
        lv_obj_send_event(row, LV_EVENT_CLICKED, nullptr);
        settle();
    }

    /// Type into the search box — lv_textarea_set_text fires the same
    /// value_changed the XML event_cb listens for.
    void type_query(const std::string& text) {
        lv_obj_t* ta =
            lv_obj_find_by_name(WidgetCatalogOverlay::active_root(), "catalog_search_input");
        REQUIRE(ta != nullptr);
        lv_textarea_set_text(ta, text.c_str());
        settle();
    }

    /// Build the search result rows, which the catalog defers to the first
    /// query, and return to the category list. Rows the query filtered out stay
    /// hidden, so a case reading visibility types its own query.
    void build_search_rows() {
        type_query("zzqq no such widget");
        type_query("");
        REQUIRE(child_count(search_results()) > 0);
    }

    lv_obj_t* browse_list() {
        return lv_obj_find_by_name(WidgetCatalogOverlay::active_root(), "catalog_scroll");
    }

    /// The search level container — the widget the view subject actually hides
    /// and shows. search_results is a child of it and never flips its own flag.
    lv_obj_t* search_level() {
        return lv_obj_find_by_name(WidgetCatalogOverlay::active_root(), "search_level");
    }

    lv_obj_t* search_results() {
        return lv_obj_find_by_name(WidgetCatalogOverlay::active_root(), "search_results");
    }

    lv_obj_t* search_empty_message() {
        return lv_obj_find_by_name(WidgetCatalogOverlay::active_root(), "search_empty");
    }

    /// Children of @p parent not carrying HIDDEN.
    static uint32_t visible_rows(lv_obj_t* parent) {
        uint32_t visible = 0;
        for (uint32_t i = 0; parent && i < lv_obj_get_child_count(parent); i++) {
            lv_obj_t* row = lv_obj_get_child(parent, static_cast<int32_t>(i));
            if (row && !lv_obj_is_hidden(row)) {
                visible++;
            }
        }
        return visible;
    }

    /// Back out of whatever is on top — what the inherited header back button does.
    void header_back() {
        NavigationManager::instance().go_back();
        settle();
    }

    Config config_;
    std::unique_ptr<PanelWidgetConfig> widget_config_;
    std::array<lv_obj_t*, kUiPanelCount> root_panels_{};
    int close_count_ = 0;
    bool animations_were_enabled_ = true;
    std::vector<std::string> selected_ids_;
};

// Grouping — pure, no overlay needed

TEST_CASE("Widget catalog: every def belongs to exactly one category", "[widget_catalog][1016]") {
    const auto& defs = get_all_widget_defs();
    const auto& categories = get_widget_categories();
    REQUIRE_FALSE(defs.empty());
    REQUIRE_FALSE(categories.empty());

    std::multiset<std::string> seen;
    for (const auto& cat : categories) {
        for (const auto* def : WidgetCatalogOverlay::widgets_in_category(cat.id)) {
            seen.insert(def->id);
        }
    }

    // Nothing orphaned, nothing duplicated: the categories partition the registry.
    CHECK(seen.size() == defs.size());
    for (const auto& def : defs) {
        INFO("widget id: " << def.id);
        CHECK(seen.count(def.id) == 1);
    }
}

// Top level

TEST_CASE_METHOD(WidgetCatalogCategoryFixture,
                 "Widget catalog: each category row dives into that category's available widgets",
                 "[widget_catalog][1016]") {
    const auto& categories = get_widget_categories();

    for (const auto& cat : categories) {
        const auto expected_ids = available_ids_in_category(cat.id);
        if (expected_ids.empty()) {
            continue; // no row is rendered for a fully-unavailable category
        }
        open_catalog();
        dive_category(cat);

        lv_obj_t* scroll = category_scroll();
        INFO("category: " << cat.display_name);
        REQUIRE(scroll != nullptr);
        CHECK(child_count(scroll) == expected_ids.size());

        // Rows are named for their def ids, so the page's exact membership is
        // checkable member by member — gated defs must not leak in.
        for (const auto& id : expected_ids) {
            INFO("widget id: " << id);
            CHECK(lv_obj_find_by_name(scroll, id.c_str()) != nullptr);
        }
        size_t gated_here = 0;
        for (const auto& def : get_all_widget_defs()) {
            if (def.category == cat.id && def_is_gated_here(def)) {
                gated_here++;
                CHECK(lv_obj_find_by_name(scroll, def.id) == nullptr);
            }
        }
        CHECK(gated_here + expected_ids.size() ==
              WidgetCatalogOverlay::widgets_in_category(cat.id).size());

        // The sub-page wears the category's own name. overlay_panel bakes the
        // title at parse time, so this only holds if the props reach it.
        lv_obj_t* page = WidgetCatalogOverlay::active_category_root();
        REQUIRE(page != nullptr);
        lv_obj_t* title = lv_obj_find_by_name(page, "header_title");
        REQUIRE(title != nullptr);
        CHECK(upper(lv_label_get_text(title)) == upper(cat.display_name));

        force_close();
        CHECK(WidgetCatalogOverlay::active_root() == nullptr);
    }
}

// Teardown

TEST_CASE_METHOD(WidgetCatalogCategoryFixture,
                 "Widget catalog: backing out of a category keeps the catalog open",
                 "[widget_catalog][1016]") {
    open_catalog();
    lv_obj_t* root = WidgetCatalogOverlay::active_root();
    REQUIRE(root != nullptr);

    const auto& categories = get_widget_categories();
    REQUIRE(categories.size() >= 2);
    dive_category(categories[0]);
    REQUIRE(WidgetCatalogOverlay::active_category_root() != nullptr);
    CHECK(close_count_ == 0);

    header_back();

    // Back at the category list: the sub-page is gone, the catalog survives it,
    // and GridEditMode has NOT been told the catalog closed.
    CHECK(WidgetCatalogOverlay::active_category_root() == nullptr);
    CHECK(WidgetCatalogOverlay::active_root() == root);
    CHECK(close_count_ == 0);
    CHECK(NavigationManager::instance().is_panel_on_top(root));

    // And the category list is still usable — a second dive works.
    dive_category(categories[1]);
    CHECK(WidgetCatalogOverlay::active_category_root() != nullptr);
    CHECK(close_count_ == 0);
}

TEST_CASE_METHOD(WidgetCatalogCategoryFixture,
                 "Widget catalog: every way out fires on_close exactly once",
                 "[widget_catalog][1016]") {
    open_catalog();
    REQUIRE(WidgetCatalogOverlay::active_root() != nullptr);

    SECTION("from the top level") {
        header_back();
    }
    SECTION("from a category: two levels, two backs") {
        dive_category(get_widget_categories()[0]);
        header_back();
        CHECK(close_count_ == 0);
        header_back();
    }
    SECTION("a close after the category page died") {
        dive_category(get_widget_categories()[0]);
        lv_obj_delete(WidgetCatalogOverlay::active_category_root());
        CHECK(WidgetCatalogOverlay::active_category_root() == nullptr);
        WidgetCatalogOverlay::close();
    }
    SECTION("the root dies with the close's second pop still queued") {
        dive_category(get_widget_categories()[0]);
        lv_obj_t* root = WidgetCatalogOverlay::active_root();
        WidgetCatalogOverlay::close();
        lv_obj_delete(root);
    }
    settle();

    CHECK(close_count_ == 1);
    CHECK(WidgetCatalogOverlay::active_root() == nullptr);
    CHECK(WidgetCatalogOverlay::active_category_root() == nullptr);

    // Extra unwinding must not fire it again.
    header_back();
    CHECK(close_count_ == 1);
}

TEST_CASE_METHOD(WidgetCatalogCategoryFixture,
                 "Widget catalog: selecting a widget inside a category closes both levels",
                 "[widget_catalog][1016]") {
    // Find an ungated widget and make sure it reads as unplaced, so its row is
    // clickable rather than dimmed.
    const PanelWidgetDef* target = nullptr;
    const WidgetCategoryDef* target_cat = nullptr;
    for (const auto& cat : get_widget_categories()) {
        for (const auto* def : WidgetCatalogOverlay::widgets_in_category(cat.id)) {
            if (def->hardware_gate_subject == nullptr) {
                target = def;
                target_cat = &cat;
                break;
            }
        }
        if (target) {
            break;
        }
    }
    REQUIRE(target != nullptr);
    REQUIRE(target_cat != nullptr);

    // Force the target off so the catalog treats it as placeable.
    auto& entries = widget_config_->mutable_entries();
    for (size_t i = 0; i < entries.size(); i++) {
        if (entries[i].id == std::string(target->id)) {
            widget_config_->set_enabled(i, false);
        }
    }
    REQUIRE_FALSE(widget_config_->is_enabled(target->id));

    open_catalog();
    dive_category(*target_cat);

    lv_obj_t* scroll = category_scroll();
    REQUIRE(scroll != nullptr);
    // Rows are named for their def ids.
    lv_obj_t* row = lv_obj_find_by_name(scroll, target->id);
    REQUIRE(row != nullptr);
    // An offerable row presses with the shared wash (prestonbrown/helixscreen#1297).
    CHECK(helix::test::paints_press_wash(row));

    lv_obj_send_event(row, LV_EVENT_CLICKED, nullptr);
    settle();

    // The selection is reported exactly once, for the widget whose row was tapped
    // (a placed multi-instance widget comes back as a new copy's instance id).
    REQUIRE(selected_ids_.size() == 1);
    CHECK(std::string(widget_type_id(selected_ids_[0])) == std::string(target->id));

    // And both overlays are gone, with the close reported exactly once.
    CHECK(close_count_ == 1);
    CHECK(WidgetCatalogOverlay::active_root() == nullptr);
    CHECK(WidgetCatalogOverlay::active_category_root() == nullptr);
    CHECK_FALSE(NavigationManager::instance().has_open_overlays());
}

// Hardware gating applies to multi-instance widgets too

TEST_CASE_METHOD(WidgetCatalogCategoryFixture,
                 "Widget catalog: a gated multi-instance widget is dimmed and unselectable",
                 "[widget_catalog][1016]") {
    // power_device and thermistor are the only defs that are BOTH multi_instance
    // and hardware-gated. A multi-instance branch that hardcodes the gate off
    // renders the Power row bright and clickable on a printer with no Moonraker
    // power device, minting an instance that can never work.
    // The target must also have a live gate subject in this fixture — some gate
    // subjects (e.g. temp_sensor_count) are not registered here, and a missing
    // subject reads as available, which is not the branch under test.
    const PanelWidgetDef* target = nullptr;
    const WidgetCategoryDef* target_cat = nullptr;
    for (const auto& def : get_all_widget_defs()) {
        if (def.multi_instance && def.hardware_gate_subject &&
            lv_xml_get_subject(nullptr, def.hardware_gate_subject) != nullptr) {
            target = &def;
            for (const auto& cat : get_widget_categories()) {
                if (cat.id == def.category) {
                    target_cat = &cat;
                }
            }
            break;
        }
    }
    REQUIRE(target != nullptr);
    REQUIRE(target_cat != nullptr);
    INFO("gated multi-instance widget: " << target->id);

    // Close the gate: the subject must exist, or the catalog reads "available"
    // and this test would pass for the wrong reason.
    lv_subject_t* gate = lv_xml_get_subject(nullptr, target->hardware_gate_subject);
    REQUIRE(gate != nullptr);
    lv_subject_set_int(gate, 0);

    // Its own category must not offer it any more — that is the whole point of
    // the unavailable section: categories list only placeable widgets.
    open_catalog();
    REQUIRE(row_with_label(category_group(), "Unavailable on this printer") != nullptr);
    dive_category(*target_cat);
    lv_obj_t* cat_scroll = category_scroll();
    REQUIRE(cat_scroll != nullptr);
    CHECK(lv_obj_find_by_name(cat_scroll, target->id) == nullptr);
    header_back();

    // The unavailable section carries it, dimmed with its reason.
    dive_unavailable();
    lv_obj_t* scroll = category_scroll();
    REQUIRE(scroll != nullptr);
    lv_obj_t* row = lv_obj_find_by_name(scroll, target->id);
    REQUIRE(row != nullptr);

    // The row name carries the gate hint, and the row is dimmed and not tappable.
    std::vector<std::string> labels;
    collect_labels(row, labels);
    CHECK(std::any_of(labels.begin(), labels.end(),
                      [](const std::string& l) { return l.find(" (") != std::string::npos; }));
    CHECK_FALSE(lv_obj_is_clickable(row));
    CHECK(lv_obj_get_style_opa(row, LV_PART_MAIN) < LV_OPA_COVER);

    // Tapping it must not mint an instance.
    lv_obj_send_event(row, LV_EVENT_CLICKED, nullptr);
    settle();
    CHECK(selected_ids_.empty());

    force_close();
}

TEST_CASE_METHOD(WidgetCatalogCategoryFixture,
                 "Widget catalog: no unavailable row while every gate is open",
                 "[widget_catalog][1016]") {
    open_all_gates();
    open_catalog();
    REQUIRE(WidgetCatalogOverlay::active_root() != nullptr);

    lv_obj_t* group = category_group();
    REQUIRE(group != nullptr);
    // One row per category holding an available def, nothing else: the
    // unavailable row only exists to carry gated widgets, and there are none.
    // Plugins holds no def until one registers at runtime, so it renders no row.
    size_t expect_rows = 0;
    for (const auto& cat : get_widget_categories()) {
        expect_rows += available_ids_in_category(cat.id).empty() ? 0 : 1;
    }
    CHECK(child_count(group) == expect_rows);
    CHECK(row_with_label(group, "Unavailable on this printer") == nullptr);
    force_close();
}

// Search (flat type-to-filter over the whole registry)

namespace {

/// Defs whose translated-name group or description contains @p query, derived
/// straight from the registry — the same English the fixture's lv_tr() returns,
/// so the expectation never routes through the implementation.
std::set<std::string> expected_search_hits(const std::string& query) {
    const std::string q = lower(query);
    std::set<std::string> hits;
    for (const auto& def : get_all_widget_defs()) {
        const WidgetCategoryDef* cat = find_widget_category(def.category);
        const std::string label = def.display_name ? def.display_name : def.id;
        const std::string group = cat ? cat->display_name : "";
        const std::string desc = def.description ? def.description : "";
        if (lower(label).find(q) != std::string::npos ||
            lower(group).find(q) != std::string::npos || lower(desc).find(q) != std::string::npos) {
            hits.insert(def.id);
        }
    }
    return hits;
}

} // namespace

TEST_CASE_METHOD(WidgetCatalogCategoryFixture,
                 "Widget catalog: typing flips to search results, clearing returns to categories",
                 "[widget_catalog][1016][search]") {
    open_catalog();
    REQUIRE(WidgetCatalogOverlay::active_root() != nullptr);
    lv_obj_t* browse = browse_list();
    lv_obj_t* level = search_level();
    lv_obj_t* results = search_results();
    lv_obj_t* message = search_empty_message();
    REQUIRE(browse != nullptr);
    REQUIRE(level != nullptr);
    REQUIRE(results != nullptr);
    REQUIRE(message != nullptr);

    // Blank box = browse view.
    CHECK_FALSE(lv_obj_is_hidden(browse));
    CHECK(lv_obj_is_hidden(level));
    CHECK(lv_obj_is_hidden(message));

    // A query that matches some but not everything: the fixture defaults gate
    // several defs, so "nozzle" (two labels, one description) is a real filter.
    const auto expected = expected_search_hits("nozzle");
    REQUIRE(expected.size() > 0);
    REQUIRE(expected.size() < get_all_widget_defs().size());

    type_query("nozzle");
    CHECK(lv_obj_is_hidden(browse));
    CHECK_FALSE(lv_obj_is_hidden(level));
    CHECK(lv_obj_is_hidden(message));
    CHECK(visible_rows(results) == expected.size());
    // Rows carry their def ids, so membership is exact, not just a count.
    for (const auto& id : expected) {
        lv_obj_t* row = lv_obj_find_by_name(results, id.c_str());
        INFO("expected hit: " << id);
        REQUIRE(row != nullptr);
        CHECK_FALSE(lv_obj_is_hidden(row));
    }
    // The match count subject drives the empty-result message.
    lv_subject_t* count = lv_xml_get_subject(nullptr, "widget_catalog_match_count");
    REQUIRE(count != nullptr);
    CHECK(lv_subject_get_int(count) == static_cast<int>(expected.size()));

    REQUIRE(expected_search_hits("zzzqxv").empty());
    type_query("zzzqxv");
    CHECK(visible_rows(results) == 0);
    CHECK_FALSE(lv_obj_is_hidden(message));

    // Clearing the box restores the category list.
    type_query("");
    CHECK_FALSE(lv_obj_is_hidden(browse));
    CHECK(lv_obj_is_hidden(level));

    force_close();
}

TEST_CASE_METHOD(WidgetCatalogCategoryFixture,
                 "Widget catalog: search rows are built by the first query, not at open",
                 "[widget_catalog][1016][search]") {
    open_catalog();
    lv_obj_t* results = search_results();
    REQUIRE(results != nullptr);
    // A row per registry def is most of what the catalog costs to show, and an
    // open that never searches never needs them.
    CHECK(child_count(results) == 0);

    type_query("nozzle");
    CHECK(child_count(results) == get_all_widget_defs().size());

    force_close();
}

TEST_CASE_METHOD(WidgetCatalogCategoryFixture,
                 "Widget catalog: search results keep placed widgets dimmed with their badge",
                 "[widget_catalog][1016][search]") {
    // A placed, ungated widget made single-instance for the case: its search
    // row must be visible but not tappable, and carry the "Placed" marker.
    const PanelWidgetDef* target = nullptr;
    for (const auto& def : get_all_widget_defs()) {
        if (!def_is_gated_here(def) && widget_config_->is_placed(def.id)) {
            target = &def;
            break;
        }
    }
    REQUIRE(target != nullptr); // proves the placed branch is reachable at all
    ScopedSingleInstanceDef single(target->id);
    INFO("placed widget: " << target->id);

    open_catalog();
    type_query(target->display_name ? target->display_name : target->id);
    lv_obj_t* results = search_results();
    REQUIRE(results != nullptr);
    lv_obj_t* row = lv_obj_find_by_name(results, target->id);
    REQUIRE(row != nullptr);
    CHECK_FALSE(lv_obj_is_hidden(row));

    CHECK_FALSE(lv_obj_is_clickable(row));
    CHECK(lv_obj_get_style_opa(row, LV_PART_MAIN) < LV_OPA_COVER);
    std::vector<std::string> labels;
    collect_labels(row, labels);
    CHECK(std::find(labels.begin(), labels.end(), "Placed") != labels.end());

    // Tapping a placed row selects nothing.
    lv_obj_send_event(row, LV_EVENT_CLICKED, nullptr);
    settle();
    CHECK(selected_ids_.empty());

    force_close();
}

TEST_CASE_METHOD(WidgetCatalogCategoryFixture,
                 "Widget catalog: the Reset action survives the catalog rework",
                 "[widget_catalog][1016]") {
    open_catalog();
    lv_obj_t* root = WidgetCatalogOverlay::active_root();
    REQUIRE(root != nullptr);

    lv_obj_t* reset = lv_obj_find_by_name(root, "btn_reset");
    REQUIRE(reset != nullptr);
    CHECK_FALSE(lv_obj_is_hidden(reset));

    // Tapping it opens the reset confirmation, not a silent no-op.
    REQUIRE(ModalStack::instance().empty());
    lv_obj_send_event(reset, LV_EVENT_CLICKED, nullptr);
    settle();
    CHECK_FALSE(ModalStack::instance().empty());

    force_close();
}

// Hardware gates that move while the catalog is open

namespace {

size_t gated_count_here() {
    size_t n = 0;
    for (const auto& def : get_all_widget_defs()) {
        n += def_is_gated_here(def);
    }
    return n;
}

/// The "{N} widgets" subtitle of the top-level row labelled @p label, or "" when
/// there is no such row.
std::string row_subtitle(lv_obj_t* group, const std::string& label) {
    lv_obj_t* row = row_with_label(group, label);
    lv_obj_t* desc = row ? lv_obj_find_by_name(row, "description") : nullptr;
    return desc ? lv_label_get_text(desc) : std::string();
}

/// The category list the live gates call for: one row per category with an
/// available widget, subtitled with that count, plus the unavailable row carrying
/// the gated count while any gate is closed.
void check_category_list_matches_gates(lv_obj_t* group) {
    size_t category_rows = 0;
    for (const auto& cat : get_widget_categories()) {
        const size_t available = available_ids_in_category(cat.id).size();
        INFO("category: " << cat.display_name);
        if (available == 0) {
            CHECK(row_with_label(group, cat.display_name) == nullptr);
            continue;
        }
        category_rows++;
        CHECK(row_subtitle(group, cat.display_name) == std::to_string(available) + " widgets");
    }
    const size_t gated = gated_count_here();
    if (gated > 0) {
        CHECK(row_subtitle(group, "Unavailable on this printer") ==
              std::to_string(gated) + " widgets");
    } else {
        CHECK(row_with_label(group, "Unavailable on this printer") == nullptr);
    }
    CHECK(child_count(group) == category_rows + (gated > 0 ? 1 : 0));
}

/// Power: gated on power_device_count, a capability subject the fixture
/// registers. Multi-instance, so "Placed" never dims it and an ungated row is
/// always tappable.
const PanelWidgetDef& power_device_def() {
    const PanelWidgetDef* def = find_widget_def("power_device");
    REQUIRE(def != nullptr);
    REQUIRE(def->multi_instance);
    REQUIRE(def->hardware_gate_subject != nullptr);
    return *def;
}

} // namespace

TEST_CASE_METHOD(WidgetCatalogCategoryFixture,
                 "Widget catalog: a gate opening while it is open moves the widget into its "
                 "category",
                 "[widget_catalog][1016]") {
    const PanelWidgetDef& target = power_device_def();
    lv_subject_t* gate = lv_xml_get_subject(nullptr, target.hardware_gate_subject);
    REQUIRE(gate != nullptr);
    const WidgetCategoryDef* cat = find_widget_category(target.category);
    REQUIRE(cat != nullptr);

    lv_subject_set_int(gate, 0);
    open_catalog();
    lv_obj_t* group = category_group();
    REQUIRE(group != nullptr);
    const size_t available_closed = available_ids_in_category(cat->id).size();
    const size_t gated_closed = gated_count_here();
    REQUIRE(gated_closed > 0);
    check_category_list_matches_gates(group);

    // Discovery reports the hardware after the catalog was built.
    lv_subject_set_int(gate, 1);
    settle();

    REQUIRE(available_ids_in_category(cat->id).size() == available_closed + 1);
    REQUIRE(gated_count_here() == gated_closed - 1);
    group = category_group();
    REQUIRE(group != nullptr);
    check_category_list_matches_gates(group);

    dive_category(*cat);
    lv_obj_t* scroll = category_scroll();
    REQUIRE(scroll != nullptr);
    lv_obj_t* row = lv_obj_find_by_name(scroll, target.id);
    REQUIRE(row != nullptr);
    CHECK(lv_obj_is_clickable(row));

    force_close();
}

TEST_CASE_METHOD(WidgetCatalogCategoryFixture,
                 "Widget catalog: search results follow a gate opening while it is open",
                 "[widget_catalog][1016][search]") {
    const PanelWidgetDef& target = power_device_def();
    lv_subject_t* gate = lv_xml_get_subject(nullptr, target.hardware_gate_subject);
    REQUIRE(gate != nullptr);

    lv_subject_set_int(gate, 0);
    open_catalog();
    const std::string query = target.display_name;
    type_query(query);
    lv_obj_t* results = search_results();
    REQUIRE(results != nullptr);
    lv_obj_t* row = lv_obj_find_by_name(results, target.id);
    REQUIRE(row != nullptr);
    REQUIRE_FALSE(lv_obj_is_clickable(row));

    lv_subject_set_int(gate, 1);
    settle();

    row = lv_obj_find_by_name(results, target.id);
    REQUIRE(row != nullptr);
    CHECK(lv_obj_is_clickable(row));
    CHECK(lv_obj_get_style_opa(row, LV_PART_MAIN) == LV_OPA_COVER);

    // Still in the search view, filtered by the query still in the box.
    CHECK_FALSE(lv_obj_is_hidden(search_level()));
    const auto expected = expected_search_hits(query);
    CHECK(visible_rows(results) == expected.size());
    for (const auto& id : expected) {
        lv_obj_t* hit = lv_obj_find_by_name(results, id.c_str());
        INFO("expected hit: " << id);
        REQUIRE(hit != nullptr);
        CHECK_FALSE(lv_obj_is_hidden(hit));
    }

    force_close();
}

TEST_CASE_METHOD(WidgetCatalogCategoryFixture,
                 "Widget catalog: an open sub-page follows a gate that moves under it",
                 "[widget_catalog][1016]") {
    const PanelWidgetDef& target = power_device_def();
    lv_subject_t* gate = lv_xml_get_subject(nullptr, target.hardware_gate_subject);
    REQUIRE(gate != nullptr);
    const WidgetCategoryDef* cat = find_widget_category(target.category);
    REQUIRE(cat != nullptr);

    lv_subject_set_int(gate, 0);
    open_catalog();
    dive_unavailable();
    lv_obj_t* scroll = category_scroll();
    REQUIRE(scroll != nullptr);
    REQUIRE(lv_obj_find_by_name(scroll, target.id) != nullptr);

    // Opening the gate takes the widget out of the unavailable page in place.
    lv_subject_set_int(gate, 1);
    settle();
    scroll = category_scroll();
    REQUIRE(scroll != nullptr);
    CHECK(lv_obj_find_by_name(scroll, target.id) == nullptr);
    CHECK(child_count(scroll) == gated_count_here());
    header_back();

    dive_category(*cat);
    scroll = category_scroll();
    REQUIRE(scroll != nullptr);
    REQUIRE(lv_obj_find_by_name(scroll, target.id) != nullptr);

    // Closing it takes the widget out of its category page the same way.
    lv_subject_set_int(gate, 0);
    settle();
    scroll = category_scroll();
    REQUIRE(scroll != nullptr);
    CHECK(lv_obj_find_by_name(scroll, target.id) == nullptr);
    CHECK(child_count(scroll) == available_ids_in_category(cat->id).size());

    force_close();
}

TEST_CASE_METHOD(WidgetCatalogCategoryFixture,
                 "Widget catalog: rows are rebuilt only when what is gated changes",
                 "[widget_catalog][1016]") {
    const PanelWidgetDef& target = power_device_def();
    lv_subject_t* gate = lv_xml_get_subject(nullptr, target.hardware_gate_subject);
    REQUIRE(gate != nullptr);

    lv_subject_set_int(gate, 1);
    WidgetCatalogOverlay::show(
        lv_screen_active(), *widget_config_, [](const std::string&) {}, [] {});
    lv_obj_t* group = category_group();
    REQUIRE(child_count(group) > 0);
    // A rebuild replaces each row with a fresh object, which never carries this.
    // Marked before the first settle, so the rows show() built must also outlive
    // the observers' own registration firing.
    lv_obj_add_state(lv_obj_get_child(group, 0), LV_STATE_USER_1);
    build_search_rows();
    lv_obj_t* results = search_results();
    lv_obj_add_state(lv_obj_get_child(results, 0), LV_STATE_USER_1);
    settle();
    CHECK(lv_obj_has_state(lv_obj_get_child(group, 0), LV_STATE_USER_1));
    CHECK(lv_obj_has_state(lv_obj_get_child(results, 0), LV_STATE_USER_1));

    // A second power device changes the subject but not what can be placed.
    lv_subject_set_int(gate, 2);
    settle();
    CHECK(lv_obj_has_state(lv_obj_get_child(group, 0), LV_STATE_USER_1));
    CHECK(lv_obj_has_state(lv_obj_get_child(results, 0), LV_STATE_USER_1));

    // The mark does see a real rebuild: closing the gate replaces both rows.
    lv_subject_set_int(gate, 0);
    settle();
    CHECK_FALSE(lv_obj_has_state(lv_obj_get_child(group, 0), LV_STATE_USER_1));
    CHECK_FALSE(lv_obj_has_state(lv_obj_get_child(results, 0), LV_STATE_USER_1));

    force_close();
}

TEST_CASE_METHOD(WidgetCatalogCategoryFixture,
                 "Widget catalog: its gate observers live exactly as long as it is open",
                 "[widget_catalog][1016]") {
    const PanelWidgetDef& target = power_device_def();
    lv_subject_t* gate = lv_xml_get_subject(nullptr, target.hardware_gate_subject);
    REQUIRE(gate != nullptr);
    const uint32_t observers_closed = lv_ll_get_len(&gate->subs_ll);

    open_catalog();
    REQUIRE(WidgetCatalogOverlay::active_root() != nullptr);
    CHECK(lv_ll_get_len(&gate->subs_ll) == observers_closed + 1);

    header_back();
    REQUIRE(WidgetCatalogOverlay::active_root() == nullptr);
    CHECK(lv_ll_get_len(&gate->subs_ll) == observers_closed);
}

// Runtime definitions under an open catalog

namespace {

RuntimeWidgetDef make_runtime_def(const char* id, const char* display_name) {
    RuntimeWidgetDef d;
    d.id = id;
    d.display_name = display_name;
    d.icon = "puzzle_outline";
    d.description = "runtime definition";
    return d;
}

/// Deliver a definition-set change to the open catalog: the same coalesced
/// async path notify_widget_defs_changed() queues through.
void deliver_defs_change() {
    PanelWidgetManager::instance().notify_widget_defs_changed();
    process_async_timers();
}

} // namespace

TEST_CASE_METHOD(WidgetCatalogCategoryFixture,
                 "Widget catalog: search follows runtime defs added and removed under it",
                 "[widget_catalog][widget_registry]") {
    open_catalog();
    build_search_rows();
    lv_obj_t* results = search_results();
    REQUIRE(results != nullptr);
    const uint32_t base_rows = child_count(results);
    helix::ScopeExit cleanup([] { unregister_runtime_widget_def("rt-search-tile"); });

    // The count change alone rebuilds the rows; the search index is the half
    // that can go stale, so the assertions lean on the query, not the count.
    RuntimeWidgetDef tile = make_runtime_def("rt-search-tile", "Qz Runtime Tile");
    tile.description = "Shows the flux capacitor";
    REQUIRE(register_runtime_widget_def(tile));
    deliver_defs_change();
    settle();

    lv_obj_t* row = lv_obj_find_by_name(results, "rt-search-tile");
    REQUIRE(row != nullptr);
    CHECK(child_count(results) == base_rows + 1);

    // A query naming the new def leaves exactly its row visible.
    type_query("Qz Runtime Tile");
    CHECK(visible_rows(results) == 1);
    CHECK_FALSE(lv_obj_is_hidden(row));

    // Its description is searched, not just its name.
    type_query("flux capacitor");
    CHECK(visible_rows(results) == 1);
    CHECK_FALSE(lv_obj_is_hidden(row));

    // A query matching nothing must hide it too: entries rebuilt with the rows
    // filter the new def like any built-in.
    type_query("zzqq no such widget");
    CHECK(visible_rows(results) == 0);

    unregister_runtime_widget_def("rt-search-tile");
    deliver_defs_change();
    settle();
    CHECK(lv_obj_find_by_name(results, "rt-search-tile") == nullptr);
    CHECK(child_count(results) == base_rows);
    type_query("Qz Runtime Tile");
    CHECK(visible_rows(results) == 0);
}

TEST_CASE_METHOD(WidgetCatalogCategoryFixture,
                 "Widget catalog: same-count def changes under it still rebuild",
                 "[widget_catalog][widget_registry]") {
    helix::ScopeExit cleanup([] {
        unregister_runtime_widget_def("rt-swap-a");
        unregister_runtime_widget_def("rt-swap-b");
    });
    // Registered before the open, so the rows were built listing it.
    RuntimeWidgetDef d = make_runtime_def("rt-swap-a", "Swap Alpha");
    REQUIRE(register_runtime_widget_def(d));
    open_catalog();
    build_search_rows();
    lv_obj_t* results = search_results();
    REQUIRE(results != nullptr);

    const auto row_labels = [&] {
        std::vector<std::string> labels;
        lv_obj_t* row = lv_obj_find_by_name(results, "rt-swap-a");
        REQUIRE(row != nullptr);
        collect_labels(row, labels);
        return labels;
    };
    const auto has = [](const std::vector<std::string>& labels, const char* text) {
        return std::find(labels.begin(), labels.end(), text) != labels.end();
    };
    CHECK(has(row_labels(), "1x1"));

    // Same id re-registered with a new display name: def count and gate flags
    // are unchanged, only the def's identity moved.
    d.display_name = "Swap Alpha Two";
    REQUIRE(register_runtime_widget_def(d));
    deliver_defs_change();
    settle();
    CHECK(has(row_labels(), "Swap Alpha Two"));
    CHECK_FALSE(has(row_labels(), "Swap Alpha"));

    // Only the spans move, and the badge shows them.
    d.colspan = 4;
    REQUIRE(register_runtime_widget_def(d));
    deliver_defs_change();
    settle();
    CHECK(has(row_labels(), "2x1"));
    CHECK_FALSE(has(row_labels(), "1x1"));

    // A same-tick remove plus add nets out to the same count: the row set must
    // still swap over.
    unregister_runtime_widget_def("rt-swap-a");
    REQUIRE(register_runtime_widget_def(make_runtime_def("rt-swap-b", "Swap Beta")));
    deliver_defs_change();
    settle();

    CHECK(lv_obj_find_by_name(results, "rt-swap-a") == nullptr);
    lv_obj_t* beta = lv_obj_find_by_name(results, "rt-swap-b");
    REQUIRE(beta != nullptr);
    type_query("Swap Beta");
    CHECK(visible_rows(results) == 1);
    CHECK_FALSE(lv_obj_is_hidden(beta));

    unregister_runtime_widget_def("rt-swap-b");
    deliver_defs_change();
    settle();
}

TEST_CASE_METHOD(WidgetCatalogCategoryFixture,
                 "Widget catalog: a plugin name and description starting with '#' render verbatim",
                 "[widget_catalog][widget_registry][press_wash][1297]") {
    // A Lua plugin supplies both strings. Through an XML prop a leading '#'
    // resolves as a const reference and the label comes up blank.
    RuntimeWidgetDef d = make_runtime_def("rt-hash-tile", "#1 Hash Tile");
    d.description = "#tag description";
    helix::ScopeExit cleanup([] { unregister_runtime_widget_def("rt-hash-tile"); });
    REQUIRE(register_runtime_widget_def(d));
    open_catalog();
    build_search_rows();
    lv_obj_t* results = search_results();
    REQUIRE(results != nullptr);
    lv_obj_t* row = lv_obj_find_by_name(results, "rt-hash-tile");
    REQUIRE(row != nullptr);

    std::vector<std::string> labels;
    collect_labels(row, labels);
    CHECK(std::find(labels.begin(), labels.end(), "#1 Hash Tile") != labels.end());
    CHECK(std::find(labels.begin(), labels.end(), "#tag description") != labels.end());

    unregister_runtime_widget_def("rt-hash-tile");
    deliver_defs_change();
    settle();
}

TEST_CASE_METHOD(WidgetCatalogCategoryFixture,
                 "Widget catalog: a widget whose hidden_when_native object is native is left out",
                 "[widget_catalog][widget_registry][plugin]") {
    helix::ScopeExit cleanup([] {
        unregister_runtime_widget_def("rt-retired-tile");
        unregister_runtime_widget_def("rt-kept-tile");
    });
    auto retired = make_runtime_def("rt-retired-tile", "Qz Retired Tile");
    retired.hidden_when_native = "ff_vds"; // a native dryer provider
    auto kept = make_runtime_def("rt-kept-tile", "Qz Kept Tile");
    kept.hidden_when_native = "no_such_klipper_object";
    REQUIRE(register_runtime_widget_def(retired));
    REQUIRE(register_runtime_widget_def(kept));

    open_catalog();
    build_search_rows();

    std::vector<std::string> plugin_ids;
    for (const auto* def : WidgetCatalogOverlay::widgets_in_category(WidgetCategory::Plugins)) {
        plugin_ids.emplace_back(def->id);
    }
    CHECK(std::find(plugin_ids.begin(), plugin_ids.end(), "rt-retired-tile") == plugin_ids.end());
    CHECK(std::find(plugin_ids.begin(), plugin_ids.end(), "rt-kept-tile") != plugin_ids.end());

    type_query("Qz");
    CHECK(visible_rows(search_results()) == 1);
    CHECK_FALSE(lv_obj_is_hidden(lv_obj_find_by_name(search_results(), "rt-kept-tile")));

    // The browse page of the Plugins category lists only the kept one.
    type_query("");
    dive_category(*find_widget_category(WidgetCategory::Plugins));
    CHECK(visible_rows(category_scroll()) == 1);
}
