// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// Auto-placement honors the half-cell rule edit mode enforces (prestonbrown/helixscreen#1126): a
// widget may only start on, and span, a multiple of its own per-axis step. Resizing a half-cell
// widget to an odd span leaves an odd-aligned free run, which must not seat a whole-cell one.

#include "../test_fixtures.h"
#include "../test_helpers/scoped_widget_factory.h"
#include "config.h"
#include "grid_layout.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "helix-xml/src/xml/lv_xml_component.h"
#include "panel_widget.h"
#include "panel_widget_config.h"
#include "panel_widget_manager.h"
#include "panel_widget_registry.h"
#include "theme_manager.h"

#include <algorithm>
#include <memory>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix;
using helix_test::ScopedWidgetFactory;

namespace {

constexpr int kCell = GridLayout::TRACKS_PER_CELL;

// GridLayout: the search itself

/// A grid whose only free run is odd-aligned: tracks 7 and 8 of a 12-track row,
/// with everything else taken. `whole` is what a whole-cell-only widget asks
/// for; the run is wide enough for it, but starts on the wrong boundary.
GridLayout odd_hole_grid() {
    GridLayout grid(UiBreakpoint::Medium, GridDimensions{12, 2});
    grid.place({"left", 0, 0, 7, 2});  // tracks 0-6
    grid.place({"right", 9, 0, 3, 2}); // tracks 9-11
    return grid;                       // free: tracks 7-8
}

} // namespace

TEST_CASE("GridLayout search: a whole-cell step never starts on an odd track",
          "[grid_layout][find][half_cell][1126]") {
    auto grid = odd_hole_grid();
    // The run is wide enough: a step-agnostic search takes it, which is the straddle.
    auto unstepped = grid.find_available_bottom(kCell, kCell, /*col_step=*/1, /*row_step=*/1);
    REQUIRE(unstepped.has_value());
    CHECK(unstepped->first == 7);
    // A half-cell widget steps by one track on that axis and may still take it.
    auto half = grid.find_available_bottom(kCell, kCell, /*col_step=*/1, /*row_step=*/kCell);
    REQUIRE(half.has_value());
    CHECK(half->first == 7);
    // A whole-cell widget has nowhere to go, and the step defaults to a whole cell.
    CHECK_FALSE(grid.find_available_bottom(kCell, kCell, kCell, kCell).has_value());
    CHECK_FALSE(grid.find_available(kCell, kCell).has_value());
    CHECK_FALSE(grid.find_available_bottom(kCell, kCell).has_value());
    const auto fit = grid.find_available_bottom_min(kCell, kCell, kCell, kCell);
    CHECK_FALSE(fit.placed());
    CHECK(fit.failure == GridLayout::PlacementFailure::GridFull);

    // With a legal run further along, the odd 7-8 run is passed over.
    GridLayout wider(UiBreakpoint::Medium, GridDimensions{16, 2});
    wider.place({"left", 0, 0, 7, 2}); // tracks 0-6
    wider.place({"mid", 9, 0, 3, 2});  // tracks 9-11; 7-8 and 12-15 free
    const auto pos = wider.find_available(kCell, kCell, kCell, kCell);
    REQUIRE(pos.has_value());
    CHECK(pos->first == 12);
}

namespace {

/// Stand-in for any registry widget, so these tests exercise placement without
/// dragging real widgets' subjects and hardware gates in behind them.
struct StubWidget : PanelWidget {
    explicit StubWidget(std::string widget_id) : PanelWidget(widget_id) {}
    void attach(lv_obj_t*, lv_obj_t*) override {}
    void detach() override {}
    std::string get_component_name() const override {
        return "test_half_cell_stub";
    }

  private:
};

/// A registry factory building a StubWidget for the id it is asked for.
WidgetFactory stub_factory() {
    return [](const std::string& id) -> std::unique_ptr<PanelWidget> {
        return std::make_unique<StubWidget>(id);
    };
}

nlohmann::json entry(const char* id, int col, int row, int colspan, int rowspan) {
    return {{"id", id},   {"enabled", true},    {"col", col},
            {"row", row}, {"colspan", colspan}, {"rowspan", rowspan}};
}

} // namespace

/// Fixture: a landscape panel big enough for the 12-track row the scenario needs.
class HalfCellPlacementFixture : public XMLTestFixture {
  public:
    HalfCellPlacementFixture() {
        PanelWidgetManager::instance().init_widget_subjects();
        lv_xml_register_component_from_data(
            "test_half_cell_stub",
            "<component><view extends=\"lv_obj\" width=\"100%\" height=\"100%\"/></component>");
        container = lv_obj_create(test_screen());
        lv_obj_set_size(container, 800, 480);
        lv_obj_update_layout(container);
        grid = GridLayout::get_dimensions(
            as_breakpoint(lv_subject_get_int(theme_manager_get_breakpoint_subject())),
            lv_obj_get_content_width(container), lv_obj_get_content_height(container));
    }

    lv_obj_t* container = nullptr;
    GridDimensions grid{};

    /// Save @p widgets as the panel's one page, populate it, and return the saved entries.
    std::vector<PanelWidgetEntry> populate(const std::string& panel_id, nlohmann::json widgets) {
        auto* cfg = Config::get_instance();
        cfg->set<nlohmann::json>(
            cfg->df() + "panel_widgets/" + panel_id,
            nlohmann::json{{"main_page_index", 0},
                           {"next_page_id", 1},
                           {"pages", {{{"id", "main"}, {"widgets", std::move(widgets)}}}}});
        auto& mgr = PanelWidgetManager::instance();
        mgr.get_widget_config(panel_id).mark_dirty();
        mgr.clear_panel_config(panel_id);
        process_lvgl(10);
        auto built = mgr.populate_widgets(panel_id, container, /*page_index=*/0);
        std::vector<PanelWidgetEntry> entries = mgr.get_widget_config(panel_id).page_entries(0);
        mgr.clear_panel_config(panel_id);
        return entries;
    }
};

namespace {

const PanelWidgetEntry& find_entry(const std::vector<PanelWidgetEntry>& entries,
                                   const std::string& id) {
    auto it = std::find_if(entries.begin(), entries.end(),
                           [&](const PanelWidgetEntry& e) { return e.id == id; });
    REQUIRE(it != entries.end());
    return *it;
}

} // namespace

TEST_CASE_METHOD(HalfCellPlacementFixture,
                 "Auto-place never straddles a cell after a half-cell resize",
                 "[panel_widget][manager][half_cell][regression][1126]") {
    ScopedWidgetFactory tips("tips", stub_factory());                // filler, anchored
    ScopedWidgetFactory clock("clock", stub_factory());              // declares half-cell support
    ScopedWidgetFactory controls("control_buttons", stub_factory()); // none: the widget at risk

    const auto* cb = find_widget_def("control_buttons");
    REQUIRE(cb != nullptr);
    REQUIRE_FALSE(cb->supports_half_col);
    REQUIRE_FALSE(cb->supports_half_row);

    // The scenario needs a row wide enough to hold filler + an odd-span widget
    // + a two-track hole between them, and at least one spare row band.
    REQUIRE(grid.cols >= 12);
    REQUIRE(grid.rows >= 4);
    REQUIRE(grid.cols % kCell == 0);

    const int hole = grid.cols - 7; // odd, since cols is even
    const int clock_col = grid.cols - 3;
    const int run_width = clock_col - hole;
    REQUIRE(hole % kCell != 0);
    // The run between the filler and `clock` is the only seat left, and it must
    // be wide enough for the def this case auto-places: a narrower run is
    // honestly skipped by the placement search, col comes back -1, and every
    // assertion below stops proving anything.
    REQUIRE(run_width >= cb->colspan);

    // Rows 0-1: filler on the left, a legitimately half-cell-resized `clock` on
    // the right (span 3 = 1.5 cells, which edit mode allows it), leaving an
    // odd-aligned four-track run between them. Rows 2+ are filled so the run is
    // the only one left.
    nlohmann::json widgets = nlohmann::json::array();
    widgets.push_back(entry("tips", 0, 0, hole, kCell));
    widgets.push_back(entry("clock", clock_col, 0, 3, kCell));
    widgets.push_back(entry("print_status", 0, kCell, grid.cols, grid.rows - kCell));
    widgets.push_back(entry("control_buttons", -1, -1, cb->colspan, cb->rowspan)); // auto-placed

    const auto entries = populate("test_half_cell_autoplace", std::move(widgets));
    const PanelWidgetEntry& placed = find_entry(entries, "control_buttons");

    INFO("control_buttons placed at col " << placed.col << " row " << placed.row << " (hole at "
                                          << hole << ", grid " << grid.cols << "x" << grid.rows
                                          << ")");
    // Either it was seated on a cell boundary, or it was honestly refused. What
    // it must never be is seated at `hole`.
    if (placed.enabled && placed.col >= 0) {
        CHECK(placed.col % kCell == 0);
        CHECK(placed.row % kCell == 0);
    }

    // The half-cell widget that created the situation keeps its odd span.
    CHECK(find_entry(entries, "clock").colspan == 3);
}

TEST_CASE_METHOD(HalfCellPlacementFixture,
                 "A saved odd origin is corrected for a whole-cell widget",
                 "[panel_widget][manager][half_cell][regression][1126]") {
    // The other way in: a layout that already holds an odd origin — written by
    // a build where the widget declared half-cell support, or by hand. The load
    // path honoured it verbatim, so the straddle survived every restart.
    ScopedWidgetFactory controls("control_buttons", stub_factory());
    const auto* cb = find_widget_def("control_buttons");
    REQUIRE(cb != nullptr);

    REQUIRE(grid.cols % kCell == 0);

    // An odd origin whose extent still fits the def: the saved layout is
    // in-bounds, so the only thing wrong with it is the straddle.
    const int odd_origin = grid.cols - 5;
    REQUIRE(odd_origin % kCell != 0);
    REQUIRE(odd_origin + cb->colspan <= grid.cols);

    nlohmann::json widgets = nlohmann::json::array();
    widgets.push_back(entry("control_buttons", odd_origin, 0, cb->colspan, cb->rowspan));

    const auto entries = populate("test_half_cell_saved_origin", std::move(widgets));
    const PanelWidgetEntry& loaded = find_entry(entries, "control_buttons");
    INFO("control_buttons loaded at col " << loaded.col);
    CHECK(loaded.enabled);
    CHECK(loaded.col % kCell == 0);
}

TEST_CASE_METHOD(HalfCellPlacementFixture,
                 "Auto-place leaves no half-cell strip beside a half-cell widget",
                 "[panel_widget][manager][half_cell][regression]") {
    // A printer picture three tracks wide (a span its half-cell support allows)
    // and a graph from track 6 leave a three-track run between them. A two-track
    // fan_stack seated in that run, flush right as the search scans, leaves one
    // track empty beside the picture: a hole no widget can fill.
    ScopedWidgetFactory picture("printer_image", stub_factory());
    ScopedWidgetFactory graph("temp_graph", stub_factory());
    ScopedWidgetFactory status("print_status", stub_factory());
    ScopedWidgetFactory fans("fan_stack", stub_factory());

    const auto* fan = find_widget_def("fan_stack");
    REQUIRE(fan != nullptr);
    REQUIRE(fan->supports_half_col);
    REQUIRE(fan->colspan == kCell);
    REQUIRE(fan->effective_max_colspan() >= 3);

    REQUIRE(grid.cols >= 10);
    REQUIRE(grid.rows >= 6);

    nlohmann::json widgets = nlohmann::json::array();
    widgets.push_back(entry("printer_image", 0, 0, 3, 4));
    widgets.push_back(entry("temp_graph", 6, 0, grid.cols - 6, 4));
    widgets.push_back(entry("print_status", 0, 4, grid.cols, grid.rows - 4));
    widgets.push_back(entry("fan_stack", -1, -1, fan->colspan, fan->rowspan)); // auto-placed
    // Every other widget off, so fan_stack is the only one auto-placed.
    for (const auto& def : get_all_widget_defs()) {
        const std::string id = def.id;
        if (id != "printer_image" && id != "temp_graph" && id != "print_status" &&
            id != "fan_stack") {
            widgets.push_back({{"id", id}, {"enabled", false}});
        }
    }

    const auto entries = populate("test_half_cell_strip", std::move(widgets));
    const PanelWidgetEntry& seated = find_entry(entries, "fan_stack");
    REQUIRE(seated.col >= 0);
    INFO("fan_stack at col " << seated.col << " span " << seated.colspan);
    // Seated in the run, it fills it: flush with the picture and with the graph.
    CHECK(seated.col == 3);
    CHECK(seated.col + seated.colspan == 6);
}
