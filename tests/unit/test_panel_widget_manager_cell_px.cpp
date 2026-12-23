// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// The pixel size a widget is told must match the size it is given. populate_widgets() computes
// the promise from the grid's metrics and LVGL lays the widget out from the grid descriptor, so
// LVGL's geometry is the oracle.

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

#include <cstdlib>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix;
using helix_test::ScopedWidgetFactory;

namespace {

/// Records the object and the pixel width populate_widgets() promised for it.
struct SizeOracleWidget : helix::PanelWidget {
    struct Seen {
        lv_obj_t* obj = nullptr;
        int width_px = -1;
    };
    SizeOracleWidget(const std::string& id, Seen& seen) : PanelWidget(id), seen_(seen) {}
    void attach(lv_obj_t* widget_obj, lv_obj_t*) override {
        seen_.obj = widget_obj;
    }
    void detach() override {}
    void on_size_changed(int, int, int width_px, int) override {
        seen_.width_px = width_px;
    }
    std::string get_component_name() const override {
        return "test_size_oracle_widget";
    }
    Seen& seen_;
};

} // namespace

// A span multiplies the manager's one uniform cell width, while LVGL hands remainder pixels to
// individual tracks, so both a single cell and a span are asked. The row count comes from the
// container's content box: sizing rows to the widgets' footprint or to the panel resolution
// gives cells that are not square.
TEST_CASE_METHOD(XMLTestFixture, "A widget is told the width and rows the grid actually gives",
                 "[manager][grid_metrics]") {
    helix::init_widget_registrations();
    lv_xml_register_component_from_data(
        "test_size_oracle_widget",
        "<component><view extends=\"lv_obj\" width=\"100%\" height=\"100%\"/></component>");
    // Run from anywhere but the repo root, the spacing tokens resolve to 0 and the gutters
    // this compares against vanish.
    const int gutter = helix::GridLayout::gutter_px();
    REQUIRE(gutter > 0);
    // The expected rows below are Medium's.
    REQUIRE(lv_subject_get_int(theme_manager_get_breakpoint_subject()) ==
            static_cast<int>(UiBreakpoint::Medium));

    struct Row {
        const char* id;
        int colspan;
    };
    for (const Row row : {Row{"shutdown", 1}, Row{"tips", 2}}) {
        CAPTURE(row.id, row.colspan);
        SizeOracleWidget::Seen seen;
        ScopedWidgetFactory oracle(row.id, [&seen](const std::string& id) {
            return std::unique_ptr<PanelWidget>(new SizeOracleWidget(id, seen));
        });

        const std::string panel_id = std::string("test_cell_px_") + row.id;
        auto* cfg = Config::get_instance();
        cfg->set<nlohmann::json>(
            cfg->df() + "panel_widgets/" + panel_id,
            nlohmann::json{{"main_page_index", 0},
                           {"next_page_id", 2},
                           {"pages",
                            {{{"id", "main"}, {"widgets", nlohmann::json::array()}},
                             {{"id", "spy"},
                              {"widgets",
                               {{{"id", row.id},
                                 {"enabled", true},
                                 {"col", 0},
                                 {"row", 0},
                                 {"colspan", row.colspan},
                                 {"rowspan", 1}}}}}}}});
        auto& mgr = PanelWidgetManager::instance();
        mgr.get_widget_config(panel_id).mark_dirty();
        mgr.clear_panel_config(panel_id);

        // 809 wide leaves a remainder once the gutters are taken, so LVGL's tracks differ.
        lv_obj_t* container = lv_obj_create(test_screen());
        lv_obj_set_size(container, 809, 466);
        lv_obj_update_layout(container);
        const int content_w = lv_obj_get_content_width(container);
        const int content_h = lv_obj_get_content_height(container);
        const int cols = GridLayout::get_cols(UiBreakpoint::Medium, content_w, content_h);
        REQUIRE((content_w - (cols - 1) * gutter) % cols != 0);

        auto widgets = mgr.populate_widgets(panel_id, container, /*page_index=*/1);
        REQUIRE(seen.obj != nullptr);
        REQUIRE(seen.width_px > 0);
        lv_obj_update_layout(container);
        // 2px covers the per-track remainder and integer truncation; a promise blind to the
        // gutters is off by about a whole gutter.
        INFO("promised=" << seen.width_px << " rendered=" << lv_obj_get_width(seen.obj));
        CHECK(std::abs(seen.width_px - lv_obj_get_width(seen.obj)) <= 2);

        const int expected_rows =
            helix::GridLayout::get_rows(UiBreakpoint::Medium, content_w, content_h);
        REQUIRE(expected_rows > GridLayout::TRACKS_PER_CELL); // more than the one widget's rows
        CHECK(helix::grid_count_tracks(
                  lv_obj_get_style_grid_row_dsc_array(container, LV_PART_MAIN)) == expected_rows);

        mgr.clear_panel_config(panel_id);
        widgets.clear();
        lv_obj_delete(container);
    }
}
