// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// TEST_MIRROR_OK: exercises LVGL's grid layout and patches/lvgl_grid_update_guard.patch — no

#include "ui_breakpoint.h"

#include "../lvgl_test_fixture.h"
#include "../test_fixtures.h"
#include "../test_helpers/config_dir_guard.h"
#include "../test_helpers/measured_grids.h"
#include "../test_helpers/scoped_widget_factory.h"
#include "../ui_test_utils.h"
#include "config.h"
#include "grid_layout.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "helix-xml/src/xml/lv_xml_component.h"
#include "lvgl/lvgl.h"
#include "lvgl_log_handler.h"
#include "panel_widget.h"
#include "panel_widget_config.h"
#include "panel_widget_manager.h"
#include "panel_widget_registry.h"
#include "theme_manager.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix;

// Widgets here are single-track, so searches and growth step by 1 (kStep), as for a widget that
// declares half-cell support. The whole-cell step is covered in test_grid_layout.cpp.
constexpr int kStep = 1;
constexpr GridDimensions kGrid6x4{6, 4};

TEST_CASE("GridLayout remove and clear free cells", "[grid_layout][remove][clear]") {
    GridLayout grid(UiBreakpoint::Micro, kGrid6x4);
    grid.place({"w1", 0, 0, 2, 2});
    grid.place({"w2", 2, 0, 2, 2});

    CHECK_FALSE(grid.remove("nonexistent"));
    REQUIRE(grid.remove("w1"));
    REQUIRE(grid.placements().size() == 1);
    CHECK(grid.placements()[0].widget_id == "w2");
    CHECK(grid.can_place(0, 0, 2, 2));

    grid.clear();
    CHECK(grid.placements().empty());
    CHECK(grid.can_place(0, 0, 6, 4));
}

// Auto-placement gives every widget its declared minimum first, so widget count is maximized, and
// only then grows anything back toward its authored default (#1216).

TEST_CASE("GridLayout grow_once grows right, then left, then up, within free space and target",
          "[grid_layout][grow][1216]") {
    const struct {
        const char* name;
        std::vector<GridPlacement> placed; // the first one grows
        int target;
        std::vector<GridPlacement> after; // its shape after each successful step
    } rows[] = {
        {"right first", {{"w", 2, 1, 1, 1}}, 2, {{"w", 2, 1, 2, 1}}},
        // Bottom-right is where bottom-packing puts the first auto-placed widget.
        {"left then up at the edge",
         {{"w", 5, 3, 1, 1}},
         2,
         {{"w", 4, 3, 2, 1}, {"w", 4, 2, 2, 2}}},
        {"occupied neighbors",
         {{"w", 0, 0, 1, 1}, {"right", 1, 0, 1, 1}, {"below", 0, 1, 1, 1}},
         4,
         {}},
        {"already at the target", {{"w", 0, 0, 2, 2}}, 2, {}},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        GridLayout grid(UiBreakpoint::Micro, kGrid6x4);
        for (const auto& p : row.placed) {
            REQUIRE(grid.place(p));
        }
        for (const auto& want : row.after) {
            REQUIRE(grid.grow_once("w", row.target, row.target, kStep, kStep));
            const auto* p = grid.find_placement("w");
            REQUIRE(p);
            CHECK(p->col == want.col);
            CHECK(p->row == want.row);
            CHECK(p->colspan == want.colspan);
            CHECK(p->rowspan == want.rowspan);
        }
        if (row.after.empty()) {
            const GridPlacement before = row.placed[0];
            CHECK_FALSE(grid.grow_once("w", row.target, row.target, kStep, kStep));
            CHECK(grid.find_placement("w")->colspan == before.colspan);
            CHECK(grid.find_placement("w")->rowspan == before.rowspan);
        }
    }
    CHECK_FALSE(GridLayout(UiBreakpoint::Micro, kGrid6x4).grow_once("nobody", 4, 4, kStep, kStep));
}

TEST_CASE("GridLayout grow_to_targets: round-robin, not first-come", "[grid_layout][grow][1216]") {
    // One row of slack shared by two widgets that both want it: each gets a step in turn.
    GridLayout grid(UiBreakpoint::Micro, kGrid6x4);
    REQUIRE(grid.place({"pad0", 0, 0, 6, 1}));
    REQUIRE(grid.place({"pad1", 0, 1, 6, 1}));
    REQUIRE(grid.place({"a", 0, 3, 1, 1}));
    REQUIRE(grid.place({"b", 1, 3, 1, 1}));

    CHECK(grid.grow_to_targets({{"a", 1, 2, kStep, kStep}, {"b", 1, 2, kStep, kStep}}) > 0);

    CHECK(grid.find_placement("a")->rowspan == 2);
    CHECK(grid.find_placement("b")->rowspan == 2);
}

// Track counts from MEASURED content boxes, which are what get_dimensions() divides.
namespace {

using Geometry = helix::test::MeasuredGrid;
const std::vector<Geometry>& kMeasured = helix::test::kMeasuredGrids;

UiBreakpoint bp_of(const Geometry& g) {
    return breakpoint_for(std::min(g.panel_w, g.panel_h));
}

GridDimensions dims_of(const Geometry& g) {
    return GridLayout::get_dimensions(bp_of(g), g.content_w, g.content_h);
}

} // namespace

TEST_CASE("square cells: the shipped grids match the design table", "[grid_layout][square]") {
    for (const auto& g : kMeasured) {
        auto d = dims_of(g);
        INFO(g.name << " content " << g.content_w << "x" << g.content_h);
        CHECK(d.cols == g.cols);
        CHECK(d.rows == g.rows);
    }
}

// LVGL grid: out-of-range cells clamp to the grid, zero-track templates do not crash.
//
// item_repos() reads c->x[col_pos + col_span - 1] / c->y[row_pos + row_span - 1]
// to position each grid child, and calc() sizes those arrays to col_num/row_num
// only. LVGL clamps an out-of-range cell into the grid before reading them, so
// the child lands exactly where the nearest in-range cell would put it.
// helix_lvgl_anomaly() still reports the clamp through the log handler's
// grid_update_cell_oob code: a bad cell means a bug in whatever produced it.
//
// patches/lvgl_grid_update_guard.patch makes calc_cols()/calc_rows() return LV_RESULT_INVALID on a
// zero-track template ({LV_GRID_TEMPLATE_LAST} alone). Without it count_tracks()
// returns 0, grid_align() evaluates `track_num - 1` as a uint32_t, and its
// position loop walks ~4 billion entries off the heap (seen on a BIQU CB1 /
// Voron 0.2 after a deferred thumbnail swap relaid a degenerate grid). Those
// cases pass by surviving the forced layout: a regression SIGSEGVs the process.

// Grid templates are stored by pointer (not copied) by LVGL, so they must
// outlive the container — keep them at static storage duration.
static const int32_t kEmptyDsc[] = {LV_GRID_TEMPLATE_LAST};
static const int32_t kTwoFrDsc[] = {LV_GRID_FR(1), LV_GRID_FR(1), LV_GRID_TEMPLATE_LAST};
static const int32_t kOneFrDsc[] = {LV_GRID_FR(1), LV_GRID_TEMPLATE_LAST};

class GridCellOutOfRangeFixture : public LVGLTestFixture {
  public:
    // An odd size, so only a track stretching the child can produce the expected size.
    static constexpr int32_t kChildW = 37;
    static constexpr int32_t kChildH = 23;

    lv_obj_t* screen = nullptr;

    GridCellOutOfRangeFixture() {
        screen = lv_screen_active();
        lv_obj_clean(screen);
    }

    ~GridCellOutOfRangeFixture() {
        if (screen) {
            lv_obj_clean(screen);
        }
    }

    // Build a 2x1 grid holding one kChildW x kChildH child at the given cell;
    // lv_obj_update_layout() then runs item_repos() over it.
    lv_obj_t* make_grid_with_cell(int32_t col, int32_t col_span, int32_t row, int32_t row_span) {
        lv_obj_t* grid = lv_obj_create(screen);
        lv_obj_set_size(grid, 400, 300);
        lv_obj_set_grid_dsc_array(grid, kTwoFrDsc, kOneFrDsc); // 2 columns, 1 row
        lv_obj_set_layout(grid, LV_LAYOUT_GRID);

        lv_obj_t* child = lv_obj_create(grid);
        lv_obj_set_size(child, kChildW, kChildH);
        lv_obj_set_grid_cell(child, LV_GRID_ALIGN_STRETCH, col, col_span, LV_GRID_ALIGN_STRETCH,
                             row, row_span);
        return grid;
    }

    // Build a grid with the given templates and one child cell. calc() bails
    // before count_tracks() unless the grid has a child, so the child is what
    // reaches the zero-track path.
    lv_obj_t* make_grid_with_templates(const int32_t* col_dsc, const int32_t* row_dsc) {
        lv_obj_t* grid = lv_obj_create(screen);
        lv_obj_set_size(grid, 400, 300);
        lv_obj_set_grid_dsc_array(grid, col_dsc, row_dsc);
        lv_obj_set_layout(grid, LV_LAYOUT_GRID);
        lv_obj_t* child = lv_obj_create(grid);
        lv_obj_set_grid_cell(child, LV_GRID_ALIGN_STRETCH, 0, 1, LV_GRID_ALIGN_STRETCH, 0, 1);
        return grid;
    }

    // The grid's child sits and sizes exactly as one placed at the given in-range cell.
    void expect_clamped_to(lv_obj_t* grid, int32_t col, int32_t row) {
        lv_obj_t* reference = make_grid_with_cell(col, 1, row, 1);
        lv_obj_update_layout(screen);
        lv_obj_t* child = lv_obj_get_child(grid, 0);
        lv_obj_t* expected = lv_obj_get_child(reference, 0);
        REQUIRE(lv_obj_get_width(expected) != kChildW);
        CHECK(lv_obj_get_width(child) == lv_obj_get_width(expected));
        CHECK(lv_obj_get_height(child) == lv_obj_get_height(expected));
        CHECK(lv_obj_get_x(child) == lv_obj_get_x(expected));
        CHECK(lv_obj_get_y(child) == lv_obj_get_y(expected));
    }
};

TEST_CASE_METHOD(GridCellOutOfRangeFixture, "Grid child in a cell off the grid is held to its edge",
                 "[grid][regression][cell_oob]") {
    // A 2 column, 1 row grid.
    const struct {
        const char* name;
        int32_t col, col_span, row;
        int32_t held_col, held_row;
    } rows[] = {
        {"column past the end", 5, 1, 0, 1, 0},
        {"span running off the end", 1, 4, 0, 1, 0},
        {"row past the end", 0, 1, 9, 0, 0},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        lv_obj_clean(screen);
        lv_obj_t* grid = make_grid_with_cell(row.col, row.col_span, row.row, 1);
        lv_obj_update_layout(screen);
        expect_clamped_to(grid, row.held_col, row.held_row);
    }
}

TEST_CASE("LVGL's cell clamp warnings report grid_update_cell_oob",
          "[grid][regression][cell_oob]") {
    for (const char* msg : {"item_repos: Column position was 5, setting to 1",
                            "item_repos: Row position was 9, setting to 0",
                            "item_repos: Column span is too large, limiting it to 1",
                            "item_repos: Row span is too large, limiting it to 1"}) {
        INFO(msg);
        const char* code = helix::logging::anomaly_code_for_warning(msg);
        REQUIRE(code != nullptr);
        CHECK(std::string(code) == "grid_update_cell_oob");
    }
}

TEST_CASE_METHOD(GridCellOutOfRangeFixture, "Grid with an empty template does not crash",
                 "[grid][regression][zero_track]") {
    const std::pair<const int32_t*, const int32_t*> templates[] = {
        {kEmptyDsc, kOneFrDsc}, {kOneFrDsc, kEmptyDsc}, {kEmptyDsc, kEmptyDsc}};
    for (const auto& dsc : templates) {
        lv_obj_clean(screen);
        lv_obj_t* grid = make_grid_with_templates(dsc.first, dsc.second);
        lv_obj_update_layout(screen);
        CHECK(lv_obj_get_width(grid) == 400);
    }
}

// Auto-placement honors the half-cell rule edit mode enforces (prestonbrown/helixscreen#1126): a
// widget may only start on, and span, a multiple of its own per-axis step. Resizing a half-cell
// widget to an odd span leaves an odd-aligned free run, which must not seat a whole-cell one.

using helix_test::ScopedWidgetFactory;

namespace {

constexpr int kCell = GridLayout::TRACKS_PER_CELL;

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

// A saved home layout is a set of coordinates in TRACKS, and a track only means
// something against a particular grid. The grid is not fixed per device any
// more: the high-DPI UI scale multiplies the cell edge, so one panel produces a
// different track count per scale (1080x2400 is 12x24 unscaled, 8x18 at 125%,
// 6x14 at 158%). Restoring a config onto other hardware moves it too.
//
// The layout is keyed by grid signature. The active grid's arrangement sits
// where readers expect it, so every existing reader is unchanged; the others are
// parked alongside it. An arrangement survives a round trip through
// another grid untouched.

using json = nlohmann::json;

namespace {

class PerGridFixture {
  public:
    PerGridFixture() {
        config_path = (config_dir_.dir / "settings.json").string();
    }

    ~PerGridFixture() {
        config.clear_path();
    }

  protected:
    Config config;
    std::string config_path;

  private:
    // Concurrent Catch2 shards run this file's cases in separate processes, so
    // each needs its own config dir — ConfigDirGuard's pid suffix provides it.
    ConfigDirGuard config_dir_{"per_grid"};

  public:
    /// Seed settings.json with one home page and init Config from it.
    void write_and_init(std::initializer_list<json> widgets, const json& extra = json::object()) {
        json home{{"main_page_index", 0},
                  {"next_page_id", 1},
                  {"pages", json::array({json{{"id", "main"}, {"widgets", json(widgets)}}})}};
        for (auto it = extra.begin(); it != extra.end(); ++it) {
            home[it.key()] = it.value();
        }
        json root{{"config_version", 22},
                  {"active_printer_id", "default"},
                  {"printers", {{"default", {{"panel_widgets", {{"home", home}}}}}}}};
        std::ofstream f(config_path);
        f << root.dump(2);
        f.close();
        config.init(config_path);
    }

    static json widget(const char* id, int col, int row, int colspan, int rowspan) {
        return json{{"id", id},   {"enabled", true},    {"col", col},
                    {"row", row}, {"colspan", colspan}, {"rowspan", rowspan}};
    }

    /// Position of one widget in a loaded config, or {-1,-1} when absent.
    static std::pair<int, int> pos_of(const PanelWidgetConfig& cfg, const std::string& id) {
        for (const auto& e : cfg.entries()) {
            if (e.id == id) {
                return {e.col, e.row};
            }
        }
        return {-1, -1};
    }
};

} // namespace

TEST_CASE_METHOD(PerGridFixture,
                 "per-grid layout: an arrangement survives a trip through "
                 "another grid",
                 "[layout][per_grid]") {
    // The property the whole design exists for. Arrange on one grid, visit
    // another, come back: the arrangement is exactly as it was left, not a
    // remap of a remap. A single stored layout cannot do this - the return trip
    // has only the degraded copy to work from.
    write_and_init({widget("printer_image", 0, 0, 4, 4), widget("print_status", 0, 6, 6, 4)},
                   json{{"grid", "6x14"}});

    PanelWidgetConfig cfg("home", config);
    cfg.load();
    // A rebuild on the grid already active changes nothing.
    cfg.switch_to_grid(6, 14);
    REQUIRE(cfg.grid_signature() == "6x14");
    REQUIRE(pos_of(cfg, "printer_image") == std::pair<int, int>{0, 0});
    REQUIRE(pos_of(cfg, "print_status") == std::pair<int, int>{0, 6});

    // Away to a wider grid, where the arrangement is reseated to fit...
    cfg.switch_to_grid(12, 24);
    CHECK(cfg.grid_signature() == "12x24");

    // ...and something happens there, as it would on a real populate.
    for (auto& e : cfg.mutable_entries()) {
        if (e.id == "printer_image") {
            e.col = 8;
            e.row = 20;
        }
    }
    cfg.save();

    // Back again. The 6x14 arrangement is the one that was left, untouched by
    // anything that happened on 12x24.
    cfg.switch_to_grid(6, 14);
    CHECK(cfg.grid_signature() == "6x14");
    CHECK(pos_of(cfg, "printer_image") == std::pair<int, int>{0, 0});
    CHECK(pos_of(cfg, "print_status") == std::pair<int, int>{0, 6});

    // And the 12x24 edit is still there on its own grid.
    cfg.switch_to_grid(12, 24);
    CHECK(pos_of(cfg, "printer_image") == std::pair<int, int>{8, 20});

    // The parked grids outlive the process.
    PanelWidgetConfig reloaded("home", config);
    reloaded.load();
    CHECK(reloaded.grid_signature() == "12x24");
    CHECK(pos_of(reloaded, "printer_image") == std::pair<int, int>{8, 20});
    reloaded.switch_to_grid(6, 14);
    CHECK(pos_of(reloaded, "printer_image") == std::pair<int, int>{0, 0});
}

TEST_CASE_METHOD(PerGridFixture,
                 "per-grid layout: a layout with no recorded grid is stamped, "
                 "not moved",
                 "[layout][per_grid]") {
    // Every layout saved before this existed. There is no way to recover which
    // grid it was arranged on, so the first measured populate stamps the grid it
    // is on now and changes nothing else. Moving or reseating it would discard
    // an arrangement on a guess.
    write_and_init({widget("printer_image", 2, 4, 4, 4)});

    PanelWidgetConfig cfg("home", config);
    cfg.load();
    CHECK(cfg.grid_signature().empty());

    cfg.switch_to_grid(12, 24);
    CHECK(cfg.grid_signature() == "12x24");
    CHECK(pos_of(cfg, "printer_image") == std::pair<int, int>{2, 4});
}
