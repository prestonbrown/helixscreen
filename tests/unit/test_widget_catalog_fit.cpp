// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_widget_catalog_fit.cpp
 * @brief The catalog says why a widget does not fit. Row state and placement share
 *        find_catalog_placement(), so a row never claims room placement would refuse.
 */

#include "ui_breakpoint.h"
#include "ui_nav_manager.h"
#include "ui_widget_catalog_overlay.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_fixtures.h"
#include "../test_helpers/grid_edit_mode_test_access.h"
#include "config.h"
#include "grid_edit_mode.h"
#include "grid_layout.h"
#include "panel_widget_config.h"
#include "panel_widget_registry.h"
#include "scope_exit.h"
#include "theme_manager.h"

#include <optional>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix;

namespace {

/// A def sized only by the fields the placement search reads. The registry's
/// own defs are pinned by other suites; what varies here is the span pair.
PanelWidgetDef def_with_spans(int colspan, int rowspan, int min_colspan, int min_rowspan) {
    PanelWidgetDef def{};
    def.id = "fit_test_widget";
    def.display_name = "Fit Test";
    def.colspan = colspan;
    def.rowspan = rowspan;
    def.min_colspan = min_colspan;
    def.min_rowspan = min_rowspan;
    return def;
}

/// Whole-cell widget on a whole-cell step, the common case.
constexpr int CELL = GridLayout::TRACKS_PER_CELL;

// Row-test IDs: no hardware gate, not multi-instance, default_enabled=false
// (so a seeded empty layout leaves them unplaced and offerable). "preheat"'s
// minimum is 2 cells by 1, the brief's own example string.
constexpr const char* kRefusedId = "preheat";
constexpr const char* kOfferedId = "macros";
// Multi-instance base: 24 instances of it tile the full-page test below, where
// 24 copies of a single-instance def would be dropped at parse as unknown ids.
constexpr const char* kTileId = "favorite_macro";

/// An empty one-page layout: nothing placed, so no row is dimmed as Placed.
void seed_empty_layout(const std::string& panel_id) {
    auto* cfg = Config::get_instance();
    cfg->set<nlohmann::json>(
        cfg->df() + "panel_widgets/" + panel_id,
        nlohmann::json{{"main_page_index", 0},
                       {"next_page_id", 2},
                       {"pages", {{{"id", "main"}, {"widgets", nlohmann::json::array()}}}}});
}

void collect_label_texts(lv_obj_t* obj, std::vector<std::string>& out) {
    if (!obj) {
        return;
    }
    if (lv_obj_check_type(obj, &lv_label_class)) {
        const char* txt = lv_label_get_text(obj);
        if (txt) {
            out.emplace_back(txt);
        }
    }
    uint32_t n = lv_obj_get_child_count(obj);
    for (uint32_t i = 0; i < n; ++i) {
        collect_label_texts(lv_obj_get_child(obj, static_cast<int32_t>(i)), out);
    }
}

/// Whether any label under @p row contains @p needle. The row's children are
/// icon / text column / badge group, so the name label is found by content,
/// not by position.
bool label_contains(lv_obj_t* row, const std::string& needle) {
    std::vector<std::string> texts;
    collect_label_texts(row, texts);
    for (const auto& t : texts) {
        if (t.find(needle) != std::string::npos) {
            return true;
        }
    }
    return false;
}

/// The search-result rows cover every def, named by def id, so a fit test can
/// address its row without drilling into a category. The catalog builds them on
/// the first query, which this types and clears.
lv_obj_t* result_row(const char* widget_id) {
    lv_obj_t* root = WidgetCatalogOverlay::active_root();
    REQUIRE(root != nullptr);
    lv_obj_t* results = lv_obj_find_by_name(root, "search_results");
    REQUIRE(results != nullptr);
    if (lv_obj_get_child_count(results) == 0) {
        lv_obj_t* input = lv_obj_find_by_name(root, "catalog_search_input");
        REQUIRE(input != nullptr);
        lv_textarea_set_text(input, "zzqq no such widget");
        lv_textarea_set_text(input, "");
    }
    lv_obj_t* row = lv_obj_find_by_name(results, widget_id);
    INFO("no search-result row for '" << widget_id << "'");
    REQUIRE(row != nullptr);
    return row;
}

/// The reason string the catalog renders for @p def, with the minimum spans
/// in the cell unit the size badge uses. Even minimums only: this mirrors
/// with_fit_hint()'s whole-cell rendering without forking its half-cell arm.
std::string expected_fit_reason(const PanelWidgetDef& def) {
    REQUIRE(def.effective_min_colspan() % GridLayout::TRACKS_PER_CELL == 0);
    REQUIRE(def.effective_min_rowspan() % GridLayout::TRACKS_PER_CELL == 0);
    return "Needs " + std::to_string(def.effective_min_colspan() / GridLayout::TRACKS_PER_CELL) +
           "x" + std::to_string(def.effective_min_rowspan() / GridLayout::TRACKS_PER_CELL) +
           " free: remove or shrink a widget first";
}

} // namespace

// The placement search, driven directly

TEST_CASE("find_catalog_placement: origin first, then a free spot, shrinking to fit",
          "[widget_catalog][fit]") {
    struct Spot {
        int col, row, colspan, rowspan;
    };
    struct Row {
        const char* name;
        int blocked_cols; // columns 0..n-1 are taken over all eight rows
        int def_span, min_span;
        int origin_col, origin_row;
        std::optional<Spot> want;
    };
    const Row rows[] = {
        {"free origin", 0, 4, 4, 2, 2, Spot{2, 2, 4, 4}},
        {"taken origin", 4, 4, 4, 2, 2, Spot{4, 0, 4, 4}},
        // (1,1) is not a whole-cell boundary; the search must not place there.
        {"origin off the snap step", 0, 2, 2, 1, 1, Spot{0, 0, 2, 2}},
        {"shrinks into a two-track strip", 6, 4, 2, 2, 2, Spot{6, 0, 2, 4}},
        {"full grid", 8, 2, 2, 2, 2, std::nullopt},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        GridLayout grid(UiBreakpoint::Medium, {8, 8});
        if (row.blocked_cols > 0) {
            REQUIRE(grid.place({"blocker", 0, 0, row.blocked_cols, 8}));
        }
        const auto def = def_with_spans(row.def_span, row.def_span, row.min_span, row.min_span);

        const auto p =
            find_catalog_placement(grid, def, row.origin_col, row.origin_row, CELL, CELL);

        REQUIRE(p.has_value() == row.want.has_value());
        if (row.want) {
            CHECK(p->col == row.want->col);
            CHECK(p->row == row.want->row);
            CHECK(p->colspan == row.want->colspan);
            CHECK(p->rowspan == row.want->rowspan);
        }
    }
}

// The catalog's rows, under a fit predicate

TEST_CASE_METHOD(LVGLUITestFixture,
                 "Catalog: a widget the fit predicate refuses is dimmed, unclickable and says why",
                 "[widget_catalog][fit]") {
    const std::string panel_id = "test_catalog_fit_refused";
    seed_empty_layout(panel_id);
    PanelWidgetConfig config(panel_id, *Config::get_instance());
    config.load();

    WidgetCatalogOverlay::show(
        test_screen(), config, nullptr, nullptr,
        [](const PanelWidgetDef& def) { return std::string(def.id) != kRefusedId; });
    process_lvgl(10);

    lv_obj_t* refused = result_row(kRefusedId);
    CHECK_FALSE(lv_obj_is_clickable(refused));
    const auto* def = find_widget_def(kRefusedId);
    REQUIRE(def != nullptr);
    CHECK(label_contains(refused, expected_fit_reason(*def)));

    lv_obj_t* offered = result_row(kOfferedId);
    CHECK(lv_obj_is_clickable(offered));
    CHECK_FALSE(label_contains(offered, "Needs"));

    NavigationManager::instance().go_back();
    process_lvgl(10);
}

TEST_CASE_METHOD(LVGLUITestFixture,
                 "Catalog: a fit predicate from a closed catalog does not mark the next open",
                 "[widget_catalog][fit]") {
    const std::string panel_id = "test_catalog_fit_reopen_clean";
    seed_empty_layout(panel_id);
    PanelWidgetConfig config(panel_id, *Config::get_instance());
    config.load();

    WidgetCatalogOverlay::show(
        test_screen(), config, nullptr, nullptr,
        [](const PanelWidgetDef& def) { return std::string(def.id) != kRefusedId; });
    process_lvgl(10);
    NavigationManager::instance().go_back();
    process_lvgl(10);

    // Closing drops every piece of catalog state, so an open with no predicate
    // starts from a clean slate rather than the previous catalog's verdicts.
    WidgetCatalogOverlay::show(test_screen(), config, nullptr);
    process_lvgl(10);

    lv_obj_t* row = result_row(kRefusedId);
    CHECK(lv_obj_is_clickable(row));
    CHECK_FALSE(label_contains(row, "Needs"));

    NavigationManager::instance().go_back();
    process_lvgl(10);
}

// The row tests above pass their own predicate; this one drives the production
// wiring, so a refactor that drops the fits argument from open_widget_catalog's
// show() call reverts to offering every row and goes red here.
TEST_CASE_METHOD(LVGLUITestFixture,
                 "GridEditMode: the catalog it opens on a full page refuses rows",
                 "[widget_catalog][fit][grid_edit]") {
    lv_subject_t* bp_subj = theme_manager_get_breakpoint_subject();
    REQUIRE(bp_subj != nullptr);
    lv_subject_set_int(bp_subj, to_int(UiBreakpoint::Medium));

    const std::string panel_id = "test_catalog_open_fit_refused";
    auto* cfg = Config::get_instance();
    // Twenty-four macro instances at 2x2 tracks tile the whole 12x8 Medium
    // page, leaving no spot even a 1x1-cell minimum fits in.
    nlohmann::json widgets = nlohmann::json::array();
    for (int r = 0; r < 4; ++r) {
        for (int c = 0; c < 6; ++c) {
            widgets.push_back({{"id", std::string(kTileId) + ":" + std::to_string(r * 6 + c + 1)},
                               {"enabled", true},
                               {"col", c * 2},
                               {"row", r * 2},
                               {"colspan", 2},
                               {"rowspan", 2}});
        }
    }
    cfg->set<nlohmann::json>(
        cfg->df() + "panel_widgets/" + panel_id,
        nlohmann::json{{"main_page_index", 0},
                       {"next_page_id", 2},
                       {"pages", {{{"id", "main"}, {"widgets", std::move(widgets)}}}}});

    PanelWidgetConfig config(panel_id, *cfg);
    config.load();

    // The container mirrors what PanelWidgetManager builds: a Medium 12x8
    // track grid with one named tile per entry, laid out at the entry's cell.
    // page_occupancy() only counts entries whose tile is on screen, so a bare
    // container would read as an empty page and nothing would be refused.
    // 715x475 is the geometry test_grid_edit_snap_anim_lifetime.cpp uses: a
    // 12x8 Medium grid of exact 55px tracks.
    const int gutter = helix::GridLayout::gutter_px();
    REQUIRE(gutter > 0);
    const auto dims = GridLayout::get_dimensions(UiBreakpoint::Medium, 715, 475);
    REQUIRE(dims.cols == 12);
    REQUIRE(dims.rows == 8);
    std::vector<int32_t> col_dsc = GridLayout::make_col_dsc(dims.cols);
    std::vector<int32_t> row_dsc = GridLayout::make_row_dsc(dims.rows);

    lv_obj_t* container = lv_obj_create(test_screen());
    lv_obj_set_scrollable(container, false);
    lv_obj_set_style_pad_all(container, 0, 0);
    lv_obj_set_style_border_width(container, 0, 0);
    lv_obj_set_size(container, 715, 475);
    lv_obj_set_grid_dsc_array(container, col_dsc.data(), row_dsc.data());
    lv_obj_set_style_pad_column(container, gutter, 0);
    lv_obj_set_style_pad_row(container, gutter, 0);

    for (int r = 0; r < 4; ++r) {
        for (int c = 0; c < 6; ++c) {
            lv_obj_t* tile = lv_obj_create(container);
            lv_obj_set_name(tile,
                            (std::string(kTileId) + ":" + std::to_string(r * 6 + c + 1)).c_str());
            lv_obj_set_scrollable(tile, false);
            lv_obj_set_grid_cell(tile, LV_GRID_ALIGN_STRETCH, c * 2, 2, LV_GRID_ALIGN_STRETCH,
                                 r * 2, 2);
        }
    }
    lv_obj_update_layout(container);

    // Premise checks: every entry still holds its cell after enter()'s sync,
    // and every tile is reachable by name the way page_occupancy reads them.
    int placed_entries = 0;
    for (const auto& e : config.page_entries(0)) {
        if (e.is_placed()) {
            ++placed_entries;
        }
    }
    CHECK(placed_entries == 24);

    GridEditMode em;
    em.enter(container, &config, /*page_index=*/0);
    em.open_widget_catalog(test_screen());
    process_lvgl(10);

    lv_obj_t* refused = result_row(kRefusedId);
    CHECK_FALSE(lv_obj_is_clickable(refused));
    const auto* def = find_widget_def(kRefusedId);
    REQUIRE(def != nullptr);
    CHECK(label_contains(refused, expected_fit_reason(*def)));

    NavigationManager::instance().go_back();
    process_lvgl(10);
    em.exit();
    process_lvgl(10);
}

TEST_CASE_METHOD(LVGLUITestFixture,
                 "GridEditMode: a placed widget retired by native support holds no cells",
                 "[grid_edit][plugin]") {
    lv_subject_t* bp_subj = theme_manager_get_breakpoint_subject();
    REQUIRE(bp_subj != nullptr);
    lv_subject_set_int(bp_subj, to_int(UiBreakpoint::Medium));

    RuntimeWidgetDef def;
    def.id = "retire-plug__edit";
    def.display_name = "Retire";
    def.icon = "puzzle_outline";
    def.hidden_when_native = "ff_vds"; // a native dryer provider
    helix::ScopeExit cleanup([] { unregister_runtime_widget_def("retire-plug__edit"); });
    REQUIRE(register_runtime_widget_def(def));

    const std::string panel_id = "test_edit_retired_cells";
    auto* cfg = Config::get_instance();
    cfg->set<nlohmann::json>(cfg->df() + "panel_widgets/" + panel_id,
                             nlohmann::json{{"main_page_index", 0},
                                            {"next_page_id", 2},
                                            {"pages",
                                             {{{"id", "main"},
                                               {"widgets",
                                                {{{"id", "retire-plug__edit"},
                                                  {"enabled", true},
                                                  {"col", 2},
                                                  {"row", 0},
                                                  {"colspan", 2},
                                                  {"rowspan", 2}}}}}}}});
    PanelWidgetConfig config(panel_id, *cfg);
    config.load();

    lv_obj_t* container = lv_obj_create(test_screen());
    lv_obj_set_size(container, 715, 475);
    process_lvgl(10);

    GridEditMode em;
    em.enter(container, &config, /*page_index=*/0);
    CHECK(GridEditModeTestAccess::cell_free_of_placed(em, 2, 0, 2, 2));

    // Once the object is not native the widget is drawn again and holds them.
    def.hidden_when_native = "no_such_klipper_object";
    REQUIRE(register_runtime_widget_def(def));
    CHECK_FALSE(GridEditModeTestAccess::cell_free_of_placed(em, 2, 0, 2, 2));
    em.exit();
    process_lvgl(10);
}
