// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_widget_size_temp_stack.cpp
 * @brief temp_stack picks its arrangement and fonts from the box, not the rowspan alone.
 */

#include "ui_carousel.h"
#include "ui_fonts.h"
#include "ui_temp_display.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/panel_widget_size_harness.h"
#include "../test_helpers/sample_checks.h"
#include "../test_helpers/scoped_animations_enabled.h"
#include "../test_helpers/scoped_breakpoint.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "lvgl/src/misc/lv_event_private.h"
#include "panel_widget_size.h"
#include "printer_state.h"
#include "src/ui/panel_widgets/temp_stack_widget.h"

#include <utility>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix;
using namespace helix::widget_size;

// The box, not the span, decides the arrangement. "Stacked" is asserted as geometry: a later
// alignment or size change could defeat the flex_flow style alone (#2198).
TEST_CASE_METHOD(LVGLUITestFixture, "temp_stack arranges its rows and captions for the box",
                 "[widget_size][temp_stack][panel_widget][wide]") {
    PanelWidgetHarness<TempStackWidget> h(test_screen(), "temp_stack", state(), nullptr);
    lv_obj_t* nozzle_row = h.child("temp_stack_nozzle_row");
    lv_obj_t* bed_row = h.child("temp_stack_bed_row");
    lv_obj_t* nozzle_label = h.child("temp_stack_nozzle_label");
    lv_obj_t* bed_label = h.child("temp_stack_bed_label");
    lv_obj_t* glyph = h.child("nozzle_icon_glyph");
    REQUIRE(nozzle_row != nullptr);
    REQUIRE(bed_row != nullptr);
    REQUIRE(nozzle_label != nullptr);
    REQUIRE(bed_label != nullptr);
    // Row layout is [icon component, temp_display].
    REQUIRE(ui_temp_display_is_valid(lv_obj_get_child(nozzle_row, 1)));
    REQUIRE(ui_temp_display_is_valid(lv_obj_get_child(bed_row, 1)));

    enum class Shape { Any, Beside, Stacked };
    enum class Kind { Cell, Tall, Columns, Narrowed, BigRows };
    struct Row {
        const char* name;
        int colspan, rowspan, width, height;
        Kind kind;
        Shape shape; // of each heater's glyph and value
    };
    const Row rows[] = {
        // One authored cell keeps the compact rows however tall its pixels are.
        {"one cell, very tall", 2, 2, 150, 400, Kind::Cell, Shape::Beside},
        {"two cells tall", 2, 4, 150, 400, Kind::Tall, Shape::Stacked},
        {"three tracks tall", 2, 3, 150, 400, Kind::Tall, Shape::Stacked},
        {"tall span, short box", 2, 4, 150, 40, Kind::Cell, Shape::Beside},
        {"2x1", 4, 2, 2 * w_normal(), 4 * h_tall() / 3, Kind::Columns, Shape::Any},
        {"back to one cell", 2, 2, w_normal() - 1, h_tall() - 1, Kind::Narrowed, Shape::Any},
        {"2x2", 4, 4, 2 * w_normal(), 2 * h_tall(), Kind::BigRows, Shape::Beside},
        {"one wide, tall", 2, 4, w_normal() - 1, 2 * h_tall(), Kind::Tall, Shape::Stacked},
        {"1x1", 2, 2, 114, 113, Kind::Cell, Shape::Beside},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        h.resize(row.colspan, row.rowspan, row.width, row.height);
        process_lvgl(30);
        lv_obj_update_layout(h.root());

        const bool columns = row.kind == Kind::Columns;
        if (columns || row.kind == Kind::Narrowed || row.kind == Kind::BigRows) {
            CHECK(lv_obj_get_style_flex_flow(h.root(), LV_PART_MAIN) ==
                  (columns ? LV_FLEX_FLOW_ROW : LV_FLEX_FLOW_COLUMN));
        }
        if (columns || row.kind == Kind::Narrowed) {
            // Captions come with the columns.
            CHECK(lv_obj_is_hidden(nozzle_label) != columns);
            CHECK(lv_obj_is_hidden(bed_label) != columns);
        }
        if (row.kind == Kind::Narrowed) {
            CHECK(lv_obj_get_y(nozzle_row) < lv_obj_get_y(bed_row));
        }

        for (lv_obj_t* heater : {nozzle_row, bed_row}) {
            if (row.shape == Shape::Any) {
                break;
            }
            lv_obj_t* icon = lv_obj_get_child(heater, 0);
            lv_obj_t* temp = lv_obj_get_child(heater, 1);
            const bool beside = row.shape == Shape::Beside;
            CHECK(lv_obj_get_style_flex_flow(heater, LV_PART_MAIN) ==
                  (beside ? LV_FLEX_FLOW_ROW : LV_FLEX_FLOW_COLUMN));
            if (beside) {
                CHECK(lv_obj_get_x(icon) + lv_obj_get_width(icon) <= lv_obj_get_x(temp));
                CHECK(lv_obj_get_y(icon) < lv_obj_get_y(temp) + lv_obj_get_height(temp));
                CHECK(lv_obj_get_y(temp) < lv_obj_get_y(icon) + lv_obj_get_height(icon));
            } else {
                CHECK(lv_obj_get_y(icon) + lv_obj_get_height(icon) <= lv_obj_get_y(temp));
                CHECK(lv_obj_get_x(icon) < lv_obj_get_x(temp) + lv_obj_get_width(temp));
                CHECK(lv_obj_get_x(temp) < lv_obj_get_x(icon) + lv_obj_get_width(icon));
            }
        }

        if (std::string(row.name) == "two cells tall") {
            lv_obj_t* reading = lv_obj_get_child(lv_obj_get_child(nozzle_row, 1), 0);
            CHECK(lv_obj_get_style_text_font(reading, LV_PART_MAIN) ==
                  theme_manager_get_font("font_body"));
        }
        if (std::string(row.name) == "1x1") {
            // The glyph sits a space_xs gap from its reading.
            for (lv_obj_t* heater : {nozzle_row, bed_row}) {
                lv_area_t icon, reading;
                lv_obj_get_coords(lv_obj_get_child(heater, 0), &icon);
                lv_obj_get_coords(lv_obj_get_child(heater, 1), &reading);
                CHECK(reading.x1 - icon.x2 - 1 == theme_manager_get_spacing("space_xs"));
            }
        }
        if (columns) {
            // One row of columns, left to right, each value whole inside its column.
            CHECK(lv_obj_get_x(nozzle_row) + lv_obj_get_width(nozzle_row) <= lv_obj_get_x(bed_row));
            CHECK(lv_obj_get_y(nozzle_row) == lv_obj_get_y(bed_row));
            CHECK(lv_obj_get_x(bed_row) + lv_obj_get_width(bed_row) <= lv_obj_get_width(h.root()));
            for (lv_obj_t* heater : {nozzle_row, bed_row}) {
                lv_obj_t* temp = lv_obj_get_child(heater, 1);
                lv_obj_t* col = lv_obj_get_parent(temp);
                CHECK_FALSE(lv_obj_is_hidden(temp));
                CHECK(lv_obj_get_x(temp) >= 0);
                CHECK(lv_obj_get_x(temp) + lv_obj_get_width(temp) <= lv_obj_get_width(col));
                CHECK(lv_obj_get_y(col) + lv_obj_get_height(col) <= lv_obj_get_height(h.root()));
            }
            lv_obj_t* temp = lv_obj_get_child(nozzle_row, 1);
            CHECK(lv_obj_get_y(nozzle_label) >= lv_obj_get_y(temp) + lv_obj_get_height(temp));
        }
        if (row.kind == Kind::BigRows) {
            // One row per heater, glyphs larger than a one-cell box's 24px, in one column.
            CHECK(lv_obj_get_y(nozzle_row) + lv_obj_get_height(nozzle_row) <=
                  lv_obj_get_y(bed_row));
            CHECK(lv_obj_get_style_text_font(glyph, LV_PART_MAIN)->line_height >
                  mdi_icons_24.line_height);
            CHECK(lv_obj_get_x(lv_obj_get_child(nozzle_row, 0)) ==
                  lv_obj_get_x(lv_obj_get_child(bed_row, 0)));
            CHECK(lv_obj_get_style_flex_main_place(nozzle_row, LV_PART_MAIN) ==
                  LV_FLEX_ALIGN_START);
            CHECK(lv_obj_get_y(bed_row) + lv_obj_get_height(bed_row) <=
                  lv_obj_get_height(h.root()));
        }
    }
}

TEST_CASE_METHOD(LVGLUITestFixture, "TempStackWidget: a row belongs to the tile that holds it",
                 "[temp_stack][panel_widget][from_event]") {
    PanelWidgetHarness<TempStackWidget> a(test_screen(), "temp_stack_a", state(), nullptr);
    PanelWidgetHarness<TempStackWidget> b(test_screen(), "temp_stack_b", state(), nullptr);
    auto owner_of = [](lv_obj_t* row) {
        lv_event_t e{};
        e.current_target = row;
        return panel_widget_from_event<TempStackWidget>(&e);
    };

    CHECK(owner_of(a.child("temp_stack_nozzle_row")) == &a.widget());
    CHECK(owner_of(b.child("temp_stack_bed_row")) == &b.widget());

    a.widget().detach_tile();
    CHECK(owner_of(a.child("temp_stack_nozzle_row")) == nullptr);
}

// Carousel mode builds one clickable page per heater, holding that heater's icon and a
// temp_display that passes taps through. The chamber page joins only with a chamber.
TEST_CASE_METHOD(LVGLUITestFixture, "temp_stack carousel pages open their own heater",
                 "[temp_stack][panel_widget][carousel]") {
    lv_subject_t* has_chamber = lv_xml_get_subject(nullptr, "printer_has_chamber");
    REQUIRE(has_chamber != nullptr);
    for (const bool chamber : {false, true}) {
        CAPTURE(chamber);
        lv_subject_set_int(has_chamber, chamber ? 1 : 0);
        PanelWidgetHarness<TempStackWidget> h(test_screen(),
                                              HarnessConfig{{{"display_mode", "carousel"}}},
                                              "temp_stack", state(), nullptr);

        lv_obj_t* nozzle = h.child("nozzle");
        lv_obj_t* bed = h.child("bed");
        REQUIRE(nozzle != nullptr);
        REQUIRE(bed != nullptr);
        for (lv_obj_t* page : {nozzle, bed}) {
            CHECK(lv_obj_is_clickable(page));
            REQUIRE(lv_obj_get_child_count(page) == 2);
            lv_obj_t* display = lv_obj_get_child(page, 1);
            CHECK(lv_obj_check_type(display, &lv_obj_class));
            CHECK_FALSE(lv_obj_is_clickable(display));
            CHECK(lv_obj_is_event_bubble(display));
        }
        CHECK(lv_obj_find_by_name(nozzle, "carousel_nozzle_icon") != nullptr);
        CHECK(lv_obj_find_by_name(bed, "bed_icon_glyph") != nullptr);
        // A page's temp_display shows the heater's target beside its reading.
        CHECK(lv_obj_get_child_count(lv_obj_get_child(bed, 1)) > 2);

        CarouselState* cs = ui_carousel_get_state(h.child("temp_carousel"));
        REQUIRE(cs != nullptr);
        int reachable = 0;
        for (lv_obj_t* tile : cs->real_tiles) {
            reachable += lv_obj_is_hidden(tile) ? 0 : 1;
        }
        CHECK(reachable == (chamber ? 3 : 2));
        lv_obj_t* page = h.child("chamber");
        CHECK((page && !lv_obj_is_hidden(lv_obj_get_parent(page))) == chamber);
        if (chamber) {
            CHECK(lv_obj_find_by_name(page, "chamber_icon_glyph") != nullptr);
        }
    }
    lv_subject_set_int(has_chamber, 0);
}

// Home recycles widget instances: the tile is rebuilt and the same instance
// attached again, so the arrangement must follow the size it is granted next,
// not the one the previous tile ended on (prestonbrown/helixscreen#2198).
TEST_CASE_METHOD(LVGLUITestFixture, "temp_stack re-attached at another size gets that size's shape",
                 "[widget_size][temp_stack][panel_widget][wide]") {
    PanelWidgetHarness<TempStackWidget> h(test_screen(), "temp_stack", state(), nullptr);

    h.resize(4, 2, 2 * w_normal(), 4 * h_tall() / 3);
    REQUIRE(lv_obj_get_style_flex_flow(h.root(), LV_PART_MAIN) == LV_FLEX_FLOW_ROW);

    // Rebuild the tile and attach the same instance, then grant a one-cell box.
    lv_obj_t* old_tile = h.root();
    h.widget().detach_tile();
    lv_obj_delete(old_tile);
    h.create_tile(test_screen());
    h.resize(2, 2, w_normal() - 1, h_tall() - 1);
    lv_obj_update_layout(h.root());

    CHECK(lv_obj_get_style_flex_flow(h.root(), LV_PART_MAIN) == LV_FLEX_FLOW_COLUMN);
    CHECK(lv_obj_is_hidden(h.child("temp_stack_nozzle_label")));
    CHECK(lv_obj_get_y(h.child("temp_stack_nozzle_row")) <
          lv_obj_get_y(h.child("temp_stack_bed_row")));

    // And the other way: a stacked tile re-attached, then widened.
    old_tile = h.root();
    h.widget().detach_tile();
    lv_obj_delete(old_tile);
    h.create_tile(test_screen());
    h.resize(4, 2, 2 * w_normal(), 4 * h_tall() / 3);
    lv_obj_update_layout(h.root());
    CHECK(lv_obj_get_style_flex_flow(h.root(), LV_PART_MAIN) == LV_FLEX_FLOW_ROW);
    CHECK_FALSE(lv_obj_is_hidden(h.child("temp_stack_nozzle_label")));
}

TEST_CASE_METHOD(LVGLUITestFixture, "temp_stack: two tiles keep their own shape",
                 "[widget_size][temp_stack][panel_widget][wide]") {
    // Both instances exist before either tile is parsed, the order
    // PanelWidgetManager builds a page in, so a shared subject name would bind
    // both tiles to whichever was published last.
    const HarnessConfig deferred{nlohmann::json::object(), true};
    PanelWidgetHarness<TempStackWidget> wide(test_screen(), deferred, "temp_stack_wide", state(),
                                             nullptr);
    PanelWidgetHarness<TempStackWidget> narrow(test_screen(), deferred, "temp_stack_narrow",
                                               state(), nullptr);
    wide.create_tile(test_screen());
    narrow.create_tile(test_screen());

    wide.resize(4, 2, 2 * w_normal(), 4 * h_tall() / 3);
    narrow.resize(2, 2, w_normal() - 1, h_tall() - 1);
    // Sizing the second must not have re-shaped the first.
    lv_obj_update_layout(wide.root());
    lv_obj_update_layout(narrow.root());

    CHECK(lv_obj_get_style_flex_flow(wide.root(), LV_PART_MAIN) == LV_FLEX_FLOW_ROW);
    CHECK_FALSE(lv_obj_is_hidden(wide.child("temp_stack_nozzle_label")));
    CHECK(lv_obj_get_style_flex_flow(narrow.root(), LV_PART_MAIN) == LV_FLEX_FLOW_COLUMN);
    CHECK(lv_obj_is_hidden(narrow.child("temp_stack_nozzle_label")));
}

// A heater icon pulsing under an overlay, or on a page that is not showing,
// repaints every frame for nothing (prestonbrown/helixscreen#2374).
TEST_CASE_METHOD(LVGLUITestFixture, "TempStackWidget: the heating pulse runs only while on screen",
                 "[temp_stack][covered]") {
    helix::ui::ScopedAnimationsEnabled animations;
    REQUIRE(animations.available());
    animations.set(true);

    auto& temps = state().temperature_state();
    lv_subject_set_int(temps.get_active_extruder_temp_subject(), 250);
    lv_subject_set_int(temps.get_active_extruder_target_subject(), 2000);

    PanelWidgetHarness<TempStackWidget> h(test_screen(), "temp_stack", state(), nullptr);
    helix::ui::UpdateQueue::instance().drain();

    const uint32_t not_shown = lv_anim_count_running();
    h.widget().on_activate();
    const uint32_t shown = lv_anim_count_running();
    CHECK(shown > not_shown);

    h.widget().on_deactivate();
    CHECK(lv_anim_count_running() == not_shown);

    h.widget().on_activate();
    CHECK(lv_anim_count_running() == shown);

    lv_subject_set_int(temps.get_active_extruder_target_subject(), 0);
    helix::ui::UpdateQueue::instance().drain();
}
