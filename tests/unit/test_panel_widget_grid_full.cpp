// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// Auto-placement against saved positions at 800x480: a widget with no room left, and a saved
// widget that grows to draw its content.
//
// A full grid never persists enabled=false. The layout is stored once per printer with no
// breakpoint key, so a disable forced by one screen's occupancy would take the widget away at
// every size. The entry stays enabled and only loses its position.

#include "ui_notification.h"

#include "../test_fixtures.h"
#include "../test_helpers/layout_manager_test_access.h"
#include "../test_helpers/scoped_xml_component_stub.h"
#include "../ui_test_utils.h"
#include "config.h"
#include "grid_layout.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "helix-xml/src/xml/lv_xml_component.h"
#include "layout_manager.h"
#include "panel_widget.h"
#include "panel_widget_config.h"
#include "panel_widget_manager.h"
#include "panel_widget_registry.h"
#include "theme_manager.h"

#include <algorithm>
#include <string>
#include <utility>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix;

namespace {

/// Stand-in for any registry widget, recording the ids built. A `min_width_px` above 0 makes
/// fits_at() refuse narrower boxes, the way TipsWidget refuses a width that breaks a title.
struct GridFullSpyWidget : helix::PanelWidget {
    static std::vector<std::string> s_attached;

    GridFullSpyWidget(std::string wid, int min_width_px) : PanelWidget(wid), min_w_(min_width_px) {}
    void attach(lv_obj_t*, lv_obj_t*) override {
        s_attached.push_back(id());
    }
    void detach() override {}
    bool fits_at(int width_px, int /*height_px*/) const override {
        return width_px >= min_w_;
    }
    std::string get_component_name() const override {
        return "test_grid_full_spy_widget";
    }

  private:
    int min_w_;
};

std::vector<std::string> GridFullSpyWidget::s_attached;

/// Point widget ids (each with its minimum width) at GridFullSpyWidget, restoring every
/// factory on destruction.
class ScopedSpyFactories {
  public:
    explicit ScopedSpyFactories(const std::vector<std::pair<std::string, int>>& ids) {
        for (const auto& spec : ids) {
            const std::string id = spec.first;
            const int min_w = spec.second;
            const auto* def = helix::find_widget_def(id);
            REQUIRE(def != nullptr);
            saved_.emplace_back(id, def->factory);
            helix::register_widget_factory(id, [id, min_w](const std::string&) {
                return std::unique_ptr<PanelWidget>(new GridFullSpyWidget(id, min_w));
            });
        }
    }
    ~ScopedSpyFactories() {
        for (auto& [id, factory] : saved_) {
            helix::register_widget_factory(id, factory);
        }
    }

  private:
    std::vector<std::pair<std::string, WidgetFactory>> saved_;
};

void register_spy_component() {
    lv_xml_register_component_from_data(
        "test_grid_full_spy_widget",
        "<component><view extends=\"lv_obj\" width=\"100%\" height=\"100%\"/></component>");
}

/// The panel geometry every test in this file lays out on, and the track counts
/// GridLayout quantises it to.
///
/// Derived, never pinned. get_cols()/get_rows() return TRACKS - a cell is
/// GridLayout::TRACKS_PER_CELL of them - and they quantise from the content
/// rectangle, so GRID_CELL or the quantiser moving changes these numbers. The
/// bundle's Pi happened to land on 6x4 cells; hard-coding that would make the
/// "the anchor fills the grid exactly" premise silently false the next time
/// either moves, and every GridFull assertion below would keep passing while
/// testing nothing.
constexpr int kPanelW = 800;
constexpr int kPanelH = 480;

int grid_cols() {
    return GridLayout::get_cols(UiBreakpoint::Medium, kPanelW, kPanelH);
}
int grid_rows() {
    return GridLayout::get_rows(UiBreakpoint::Medium, kPanelW, kPanelH);
}

/// The grid cell a widget landed in, read off its tile.
struct Cell {
    int col = -1, row = -1, colspan = -1, rowspan = -1;
    bool operator==(const Cell& o) const {
        return col == o.col && row == o.row && colspan == o.colspan && rowspan == o.rowspan;
    }
};

Cell placed_cell(lv_obj_t* container, const char* widget_id) {
    lv_obj_t* tile = lv_obj_find_by_name(container, widget_id);
    REQUIRE(tile != nullptr);
    return {static_cast<int>(lv_obj_get_style_grid_cell_column_pos(tile, LV_PART_MAIN)),
            static_cast<int>(lv_obj_get_style_grid_cell_row_pos(tile, LV_PART_MAIN)),
            static_cast<int>(lv_obj_get_style_grid_cell_column_span(tile, LV_PART_MAIN)),
            static_cast<int>(lv_obj_get_style_grid_cell_row_span(tile, LV_PART_MAIN))};
}

nlohmann::json entry(const char* id, int col, int row, int colspan, int rowspan) {
    return {{"id", id},   {"enabled", true},    {"col", col},
            {"row", row}, {"colspan", colspan}, {"rowspan", rowspan}};
}

/// Page 1 is a secondary page, so no registry defaults are appended to it.
nlohmann::json make_layout(nlohmann::json widgets) {
    return nlohmann::json{{"main_page_index", 0},
                          {"next_page_id", 2},
                          {"pages",
                           {{{"id", "main"}, {"widgets", nlohmann::json::array()}},
                            {{"id", "spy"}, {"widgets", std::move(widgets)}}}}};
}

/// A `printer_image` spanning the whole grid from the origin, plus a one-cell `shutdown` at
/// the supplied position. The anchored pass runs in entry order, so `shutdown` always falls
/// through to auto-place and finds no room.
nlohmann::json make_full_grid_layout(int shutdown_col, int shutdown_row) {
    nlohmann::json widgets = nlohmann::json::array();
    widgets.push_back(entry("printer_image", 0, 0, grid_cols(), grid_rows()));
    widgets.push_back(entry("shutdown", shutdown_col, shutdown_row, GridLayout::TRACKS_PER_CELL,
                            GridLayout::TRACKS_PER_CELL));
    return make_layout(std::move(widgets));
}

/// Find one widget entry inside a persisted page-1 layout.
const nlohmann::json& find_persisted(const nlohmann::json& layout, const char* id) {
    const auto& page_widgets = layout["pages"][1]["widgets"];
    for (const auto& w : page_widgets) {
        if (w["id"] == id)
            return w;
    }
    FAIL("widget '" << id << "' missing from persisted layout: " << layout.dump());
    return page_widgets[0]; // unreachable
}

const PanelWidgetEntry& find_entry(const std::vector<PanelWidgetEntry>& entries, const char* id) {
    auto it = std::find_if(entries.begin(), entries.end(),
                           [&](const PanelWidgetEntry& e) { return e.id == id; });
    REQUIRE(it != entries.end());
    return *it;
}

/// Records every user-visible warning toast raised while installed.
///
/// The warning hook sees every warning raised, before the toast threshold or
/// the pre-init startup queue decide how it is shown. The toast stack stays
/// empty until ToastManager::init(), so watching it instead would turn every
/// "…must be silent" assertion into a vacuous pass.
struct WarningSpy {
    WarningSpy() {
        helix::ui::set_test_notification_warning_hook(
            [this](const std::string& msg) { messages.push_back(msg); });
    }
    ~WarningSpy() {
        helix::ui::set_test_notification_warning_hook(nullptr);
    }

    std::vector<std::string> take() {
        std::vector<std::string> out;
        out.swap(messages);
        return out;
    }

    /// Prove the hook is actually wired before trusting an empty result. A
    /// silent-toast assertion is only meaningful if a real toast would be seen.
    void self_test() {
        messages.clear();
        ui_notification_warning("grid-full spy canary");
        REQUIRE(messages.size() == 1);
        messages.clear();
    }

    std::vector<std::string> messages;
};

bool mentions(const std::vector<std::string>& warnings, const char* needle) {
    return std::any_of(warnings.begin(), warnings.end(),
                       [&](const std::string& w) { return w.find(needle) != std::string::npos; });
}

} // namespace

/// Fixture: landscape 800x480 — the geometry from a field report.
class GridFullFixture : public XMLTestFixture {
  public:
    GridFullFixture() {
        helix::init_widget_registrations();
        register_spy_component();
        GridFullSpyWidget::s_attached.clear();
        LayoutManagerTestAccess::reset(helix::LayoutManager::instance());
        helix::LayoutManager::instance().init(800, 480);
        warnings.self_test();

        // The whole premise is a grid that a 6x4 anchor fills exactly, and
        // populate_widgets() reads the breakpoint from this subject — not from
        // LayoutManager. Pin it rather than read it: an earlier test in the same
        // binary may have left it elsewhere, and the bundle's Pi ran at Medium
        // ("6cols x 4rows (bp=3)" in its log).
        lv_subject_t* bp_subj = theme_manager_get_breakpoint_subject();
        REQUIRE(bp_subj != nullptr);
        REQUIRE(bp_subj->type == LV_SUBJECT_TYPE_INT);
        lv_subject_set_int(bp_subj, to_int(UiBreakpoint::Medium));
        // The premise is an anchor that fills the grid exactly, which
        // make_full_grid_layout() builds from these same two calls. Assert only
        // that the grid is big enough to hold a cell at all, so a quantiser
        // change surfaces here rather than as a mystery placement success.
        REQUIRE(grid_cols() >= GridLayout::TRACKS_PER_CELL);
        REQUIRE(grid_rows() >= GridLayout::TRACKS_PER_CELL);
    }
    ~GridFullFixture() override {
        LayoutManagerTestAccess::reset(helix::LayoutManager::instance());
    }

    // populate_widgets() injects the firmware_restart tile while Klipper is not
    // READY; a quiet stand-in keeps that build path free of its dependencies.
    helix::test::ScopedXmlComponentStub firmware_restart_stub_{"panel_widget_firmware_restart"};

    WarningSpy warnings;

    /// One "launch": drop every cache so the config is re-read from the JSON
    /// store, then lay the panel out on a fresh container.
    void relaunch(const std::string& panel_id) {
        auto& mgr = PanelWidgetManager::instance();
        mgr.get_widget_config(panel_id).mark_dirty();
        mgr.clear_panel_config(panel_id);
        GridFullSpyWidget::s_attached.clear();

        lv_obj_t* container = lv_obj_create(test_screen());
        // Zero the chrome so the CONTENT rect is exactly kPanelW x kPanelH: that
        // is the rectangle grid_cols()/grid_rows() quantise, and the manager
        // quantises the content rect. Left at the theme's default padding the
        // two disagree and the anchor no longer spans the grid it is placed on.
        lv_obj_set_style_pad_all(container, 0, 0);
        lv_obj_set_style_border_width(container, 0, 0);
        lv_obj_set_size(container, kPanelW, kPanelH);
        process_lvgl(10);
        auto widgets = mgr.populate_widgets(panel_id, container, /*page_index=*/1);
        (void)widgets;
        last_container = container; // for placed_cell() — see #1414
    }

    /// The container the most recent relaunch() laid out, so a test can read
    /// back where widgets actually landed rather than only whether they exist.
    lv_obj_t* last_container = nullptr;
};

// A widget squeezed off the screen is worth telling the user about once; one that never held a
// cell is not. Either way it stays configured and comes back when a cell frees.
TEST_CASE_METHOD(GridFullFixture, "A widget a full grid cannot seat is kept and announced once",
                 "[panel_widget][manager][regression][grid_full]") {
    ScopedSpyFactories factories({{"printer_image", 0}, {"shutdown", 0}});
    const std::string panel_id = "test_grid_full";
    auto* cfg = Config::get_instance();
    const std::string panel_path = cfg->df() + "panel_widgets/" + panel_id;
    auto stored = [&] { return cfg->get<nlohmann::json>(panel_path, nlohmann::json()); };
    auto entry_enabled = [&] {
        const auto& entries =
            PanelWidgetManager::instance().get_widget_config(panel_id).page_entries(1);
        return find_entry(entries, "shutdown").enabled;
    };
    const std::vector<std::string> anchor_only{"printer_image"};

    // Never placed: dropped from the screen without a word, on every launch.
    cfg->set<nlohmann::json>(panel_path, make_full_grid_layout(-1, -1));
    for (int launch = 1; launch <= 2; ++launch) {
        CAPTURE(launch);
        relaunch(panel_id);
        CHECK(GridFullSpyWidget::s_attached == anchor_only);
        CHECK(warnings.take().empty());
        CHECK(entry_enabled());
        CHECK(find_persisted(stored(), "shutdown")["enabled"] == true);
    }

    // Saved inside the anchor's footprint: one warning, and the lost position reaches disk.
    cfg->set<nlohmann::json>(panel_path, make_full_grid_layout(grid_cols() - 1, grid_rows() - 1));
    relaunch(panel_id);
    const auto first = warnings.take();
    CHECK(first.size() == 1);
    CHECK(mentions(first, "Shutdown"));
    nlohmann::json layout = stored();
    const auto persisted = find_persisted(layout, "shutdown");
    INFO("persisted shutdown: " << persisted.dump());
    CHECK(persisted["enabled"] == true);
    CHECK(persisted["col"] == -1);
    CHECK(persisted["row"] == -1);
    for (int launch = 2; launch <= 3; ++launch) {
        CAPTURE(launch);
        relaunch(panel_id);
        CHECK(warnings.take().empty());
        CHECK(entry_enabled());
    }

    // Shrink the anchor by one cell of rows in the stored layout.
    layout = stored();
    REQUIRE(layout["pages"][1]["widgets"][0]["id"] == "printer_image");
    layout["pages"][1]["widgets"][0]["rowspan"] = grid_rows() - GridLayout::TRACKS_PER_CELL;
    cfg->set<nlohmann::json>(panel_path, layout);
    relaunch(panel_id);
    CHECK(GridFullSpyWidget::s_attached == std::vector<std::string>{"printer_image", "shutdown"});
    const auto returned = find_persisted(stored(), "shutdown");
    CHECK(returned["col"].get<int>() >= 0);
    CHECK(returned["row"].get<int>() >= 0);

    PanelWidgetManager::instance().clear_panel_config(panel_id);
}

// The anchored pass grows a saved span until the widget's fits_at() accepts it. Growth goes
// into free tracks or not at all: a saved neighbour keeps its place and span, and a shifted
// seat is drawn but never written over the saved origin.
TEST_CASE_METHOD(GridFullFixture, "A saved widget grows only into free tracks",
                 "[panel_widget][manager][grow_neighbour]") {
    const int cols = grid_cols();
    const int rows = grid_rows();
    REQUIRE(cols >= 12); // three widgets side by side on one band
    REQUIRE(rows >= 4);
    const CellMetrics m = grid_cell_metrics(kPanelW, kPanelH, cols, rows, GridLayout::gutter_px());
    // Accepts five tracks and refuses four.
    const int five_tracks = static_cast<int>(grid_track_extent(m.cell_w, m.gutter, 5));
    REQUIRE(static_cast<int>(grid_track_extent(m.cell_w, m.gutter, 4)) < five_tracks);
    ScopedSpyFactories factories({{"lock", 0}, {"tips", five_tracks}, {"shutdown", 0}});
    auto* cfg = Config::get_instance();
    auto seed = [&](const std::string& panel_id, nlohmann::json widgets) {
        cfg->set<nlohmann::json>(cfg->df() + "panel_widgets/" + panel_id,
                                 make_layout(std::move(widgets)));
        relaunch(panel_id);
    };

    // Boxed in on both sides: tips stays as narrow as saved.
    seed("test_grow_boxed",
         {entry("lock", 2, 0, 2, 2), entry("tips", 4, 0, 4, 4), entry("shutdown", 8, 0, 2, 2)});
    CHECK(placed_cell(last_container, "lock") == Cell{2, 0, 2, 2});
    CHECK(placed_cell(last_container, "tips") == Cell{4, 0, 4, 4});
    CHECK(placed_cell(last_container, "shutdown") == Cell{8, 0, 2, 2});
    PanelWidgetManager::instance().clear_panel_config("test_grow_boxed");

    // Free on the left: tips grows into it. The unpositioned lock makes this populate save.
    const std::string panel_id = "test_grow_free_left";
    seed(panel_id,
         {entry("tips", 4, 0, 4, 4), entry("shutdown", 8, 0, 2, 2), entry("lock", -1, -1, 2, 2)});
    CHECK(placed_cell(last_container, "tips") == Cell{3, 0, 5, 4});
    CHECK(placed_cell(last_container, "shutdown") == Cell{8, 0, 2, 2});

    const auto after =
        cfg->get<nlohmann::json>(cfg->df() + "panel_widgets/" + panel_id, nlohmann::json());
    INFO("persisted layout: " << after.dump());
    REQUIRE(find_persisted(after, "lock")["col"].get<int>() >= 0); // the save happened
    const auto tips = find_persisted(after, "tips");
    CHECK(tips["col"] == 4);
    CHECK(tips["row"] == 0);
    CHECK(tips["colspan"] == 4);
    CHECK(tips["rowspan"] == 4);

    PanelWidgetManager::instance().clear_panel_config(panel_id);
}
