// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_widget_size_ams_mini_status.cpp
 * @brief ams_mini_status picks bar or spool view from its pixel width and lays
 *        spool cells out from its container's real laid-out size.
 */

#include "ui_ams_mini_status.h"

#include "../lvgl_ui_test_fixture.h"
#include "../ui_test_utils.h"
#include "ams_mini_test_helpers.h"
#include "core/update_queue.h"
#include "panel_widget_size.h"
#include "theme_manager.h"

#include <string>

#include "../catch_amalgamated.hpp"

namespace {

/// Fills `count` slots (1..8) with arbitrary-but-present data so bar/spool
/// rendering has something to draw.
void fill_slots(lv_obj_t* w, int count) {
    ui_ams_mini_status_set_slot_count(w, count);
    for (int i = 0; i < count; ++i) {
        ui_ams_mini_status_set_slot_label(w, i, "PLA", 50 + i);
    }
}

/// A borderless host of the given size with a mini status in it, filled with `lanes`
/// and told its width. `size` sizes the widget the way the case's host would.
struct HostRow {
    lv_obj_t* parent;
    lv_obj_t* w;
};
HostRow host_row(lv_obj_t* screen, int width, int height, int lanes,
                 void (*size)(lv_obj_t*) = nullptr) {
    lv_obj_t* parent = lv_obj_create(screen);
    lv_obj_set_scrollable(parent, false);
    lv_obj_set_style_pad_all(parent, 0, LV_PART_MAIN);
    lv_obj_set_style_border_width(parent, 0, LV_PART_MAIN);
    lv_obj_set_size(parent, width, height);

    lv_obj_t* w = ui_ams_mini_status_create(parent, height);
    if (size) {
        size(w);
    }
    helix::ui::UpdateQueue::instance().drain();
    lv_obj_update_layout(parent);
    fill_slots(w, lanes);
    ui_ams_mini_status_set_width(w, width);
    helix::ui::UpdateQueue::instance().drain();
    lv_obj_update_layout(parent);
    return {parent, w};
}

} // namespace

TEST_CASE_METHOD(LVGLUITestFixture, "ams_mini mode dispatch: width_px vs w_normal() boundary",
                 "[ui][ams_mini][widget_size]") {
    ui_ams_mini_status_init();
    lv_obj_t* w = ui_ams_mini_status_create(test_screen(), 100);
    helix::ui::UpdateQueue::instance().drain();
    fill_slots(w, 2);

    // Just below w_normal(): bar view.
    ui_ams_mini_status_set_width(w, helix::widget_size::w_normal() - 1);
    helix::ui::UpdateQueue::instance().drain();
    REQUIRE(UITest::find_by_name(w, "ams_spools_container") == nullptr);
    lv_obj_t* bars = UITest::find_by_name(w, "ams_bars_container");
    REQUIRE(bars != nullptr);
    REQUIRE_FALSE(lv_obj_is_hidden(bars));

    // At w_normal(): spool view.
    ui_ams_mini_status_set_width(w, helix::widget_size::w_normal());
    helix::ui::UpdateQueue::instance().drain();
    lv_obj_t* spools = UITest::find_by_name(w, "ams_spools_container");
    REQUIRE(spools != nullptr);
    REQUIRE_FALSE(lv_obj_is_hidden(spools));
    REQUIRE(lv_obj_is_hidden(bars));

    lv_obj_delete(w);
}

/**
 * The spool cell reserves a text column (`text_w`) for the material label and
 * shrinks the spool graphic to make room for it. "Enough room" is measured in
 * `font_small`, which runs 10-26px across the tiers, so a reservation that under-
 * reserves lets `LV_LABEL_LONG_MODE_WRAP` break the string at whatever fits and the
 * label comes out one glyph per line, spilling over its neighbour.
 *
 * Where the name goes depends on how hard the row had to squeeze to seat every
 * lane, so each outcome is pinned here: a column beside the spool holds its
 * label on one line, a cell too narrow for one stacks the name over the spool at
 * full cell width, and a row too short for even that drops the name rather than
 * hiding lanes behind a scrollbar.
 */
TEST_CASE_METHOD(LVGLUITestFixture, "ams_mini spool mode: material label fits its reserved column",
                 "[ui][ams_mini][widget_size]") {
    lv_display_t* disp = lv_display_get_default();
    REQUIRE(disp != nullptr);

    // Narrow axis 1080 -> XXLarge, where font_small is noto_sans_light_26. The
    // refresh moves the font tokens and the breakpoint subject to match; the
    // guard's destructor puts both back.
    ScopedResolution xxlarge(disp, 1080, 1920);
    theme_manager_refresh_layout_constants(disp);
    ui_ams_mini_status_init();

    // Build at the target height rather than resizing afterwards: a widget that
    // has already rendered keeps its cells when the resize collapses its
    // container, so a mutated parent measures the previous layout.
    auto row_of = [this](int h, int lanes) { return host_row(test_screen(), 480, h, lanes); };

    SECTION("a reserved column holds its label on one line") {
        // Few enough lanes that the row seats them all without squeezing, so
        // the column sits beside the spool, sized to the widest name.
        const HostRow r = row_of(120, 3);
        lv_obj_t* mat = UITest::find_by_name(r.w, "spool_material_0");
        REQUIRE(mat != nullptr);
        const lv_font_t* font = lv_obj_get_style_text_font(mat, LV_PART_MAIN);
        REQUIRE(font != nullptr);

        lv_point_t text_size;
        lv_text_get_size(&text_size, lv_label_get_text(mat), font,
                         lv_obj_get_style_text_letter_space(mat, LV_PART_MAIN),
                         lv_obj_get_style_text_line_space(mat, LV_PART_MAIN), LV_COORD_MAX,
                         LV_TEXT_FLAG_NONE);
        INFO("text column " << lv_obj_get_content_width(mat) << "px, '" << lv_label_get_text(mat)
                            << "' measures " << text_size.x << "px, line height "
                            << lv_font_get_line_height(font) << "px");

        // The reserved column holds the string the cell is about to draw...
        CHECK(text_size.x <= lv_obj_get_content_width(mat));
        // ...and the symptom that follows from it: one line, measured off the
        // laid-out object rather than by re-deriving the arithmetic under test.
        CHECK(lv_obj_get_height(mat) < 2 * lv_font_get_line_height(font));

        lv_obj_delete(r.w);
        lv_obj_delete(r.parent);
    }

    SECTION("a squeezed row stacks the name over the spool") {
        // Eight lanes in 480px at 26px type: no column fits BESIDE a spool, so
        // the cell turns vertical and the name takes the full cell width.
        const HostRow r = row_of(120, 8);
        lv_obj_t* sc = UITest::find_by_name(r.w, "ams_spools_container");
        REQUIRE(sc != nullptr);
        for (int i = 0; i < 8; ++i) {
            INFO("lane " << i);
            lv_obj_t* cell = UITest::find_by_name(r.w, ("spool_cell_" + std::to_string(i)).c_str());
            REQUIRE(cell != nullptr);
            lv_obj_t* mat =
                UITest::find_by_name(r.w, ("spool_material_" + std::to_string(i)).c_str());
            REQUIRE(mat != nullptr);
            // Over the spool, not beside it: as wide as the cell, which a
            // side-by-side column never is.
            CHECK(lv_obj_get_width(mat) == lv_obj_get_width(cell));
            // A column-flow cell spaces its children by pad_row, and the height
            // budget that decided to stack counts exactly one `gap` there. Any
            // other value and the text block runs past the bottom of the cell.
            CHECK(lv_obj_get_style_pad_row(cell, LV_PART_MAIN) ==
                  theme_manager_get_spacing("space_xxs"));
        }
        INFO("scroll_right " << lv_obj_get_scroll_right(sc));
        CHECK(lv_obj_get_scroll_right(sc) <= 0);

        lv_obj_delete(r.w);
        lv_obj_delete(r.parent);
    }
}

/**
 * The container's SIZE_CHANGED fires before its children are laid out, so the
 * spool row is still at its old width when the container announces the new
 * one. Cells sized there fit the old row: a row that narrowed scrolls by the
 * difference, and one that lost height to the widget label keeps a percent it
 * no longer has room for. The row's own size change is what resizes the cells.
 */
TEST_CASE_METHOD(LVGLUITestFixture, "ams_mini spool mode: cells follow a row that resizes",
                 "[ui][ams_mini][widget_size]") {
    lv_display_t* disp = lv_display_get_default();
    REQUIRE(disp != nullptr);
    ScopedResolution medium(disp, 800, 480);
    theme_manager_refresh_layout_constants(disp);
    ui_ams_mini_status_init();

    // Hosted the way the home tile hosts it, with the row's height given by the
    // tile rather than by its contents.
    const auto [parent, w] = host_row(test_screen(), 336, 113, 6,
                                      [](lv_obj_t* o) { lv_obj_set_height(o, lv_pct(100)); });

    lv_obj_t* sc = UITest::find_by_name(w, "ams_spools_container");
    REQUIRE(sc != nullptr);
    REQUIRE(lv_obj_get_scroll_right(sc) <= 0);

    lv_obj_set_width(parent, 328);
    lv_obj_update_layout(parent);
    INFO("row " << lv_obj_get_content_width(sc) << "px, cell "
                << lv_obj_get_width(UITest::find_by_name(w, "spool_cell_0")) << "px, scroll_right "
                << lv_obj_get_scroll_right(sc));
    CHECK(lv_obj_get_scroll_right(sc) <= 0);

    lv_obj_t* pct = UITest::find_by_name(w, "spool_pct_0");
    REQUIRE(pct != nullptr);
    REQUIRE_FALSE(lv_obj_is_hidden(pct));
    lv_obj_set_height(parent, 81);
    lv_obj_update_layout(parent);
    CHECK(lv_obj_is_hidden(pct));

    lv_obj_delete(w);
    lv_obj_delete(parent);
    theme_manager_refresh_layout_constants(disp);
}

namespace {

/// Lanes the strip draws in whichever view it is in: bars or spool cells.
int drawn_lanes(lv_obj_t* w, int slot_count) {
    int n = 0;
    for (int i = 0; i < slot_count; ++i) {
        if (lv_obj_t* bar = ams_mini_test::lane_bar_for_slot(w, i))
            n += ams_mini_test::shown_within(bar, w) ? 1 : 0;
        const std::string name = "spool_cell_" + std::to_string(i);
        if (lv_obj_t* cell = UITest::find_by_name(w, name.c_str()))
            n += ams_mini_test::shown_within(cell, w) ? 1 : 0;
    }
    return n;
}

} // namespace

/**
 * A home tile resized in Edit Mode announces its new width before the grid
 * lays the tile out at it, so the strip first rebuilds against its old box.
 * Laying out the new box then resizes the strip in the middle of that rebuild.
 * At 480x272 a 4x1 tile is wide enough for the spool view but too short for a
 * usable spool, and the strip has to land on the bars, not on neither view.
 */
TEST_CASE_METHOD(LVGLUITestFixture,
                 "ams_mini: a tile widened from 1x1 to 4x1 at 480x272 draws its lanes",
                 "[ui][ams_mini][widget_size]") {
    lv_display_t* disp = lv_display_get_default();
    REQUIRE(disp != nullptr);
    ScopedResolution micro(disp, 480, 272);
    theme_manager_refresh_layout_constants(disp);
    ui_ams_mini_status_init();

    const auto [parent, w] = host_row(test_screen(), 70, 57, 4, [](lv_obj_t* o) {
        lv_obj_set_size(o, lv_pct(100), lv_pct(100));
    });
    REQUIRE(drawn_lanes(w, 4) == 4);

    // The manager's order: the width first, then the grid's layout pass.
    lv_obj_set_width(parent, 284);
    ui_ams_mini_status_set_width(w, 286);
    lv_obj_update_layout(parent);
    helix::ui::UpdateQueue::instance().drain();
    lv_obj_update_layout(parent);
    CHECK(drawn_lanes(w, 4) == 4);

    lv_obj_delete(w);
    lv_obj_delete(parent);
    theme_manager_refresh_layout_constants(disp);
}
