// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_button.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/panel_widget_size_harness.h"
#include "core/update_queue.h"
#include "helix/ui/text_metrics.h"
#include "lvgl.h"
#include "print_control_view.h"
#include "src/ui/panel_widgets/control_buttons_widget.h"
#include "system_settings_manager.h"

#include "../catch_amalgamated.hpp"

using namespace helix;

namespace {

// Roughly one cell at 800x480: 112px track pairs, 8px padding and gap.
constexpr int kPad = 8;
constexpr int kGap = 8;
constexpr int kCellPx = 112;
constexpr int kTwoCellsPx = 233;
constexpr int kEnglishNeed = 90;

/// A ui_button's text label: its label child that is not the icon glyph.
lv_obj_t* text_label(lv_obj_t* btn) {
    for (uint32_t i = 0; i < lv_obj_get_child_count(btn); ++i) {
        lv_obj_t* child = lv_obj_get_child(btn, static_cast<int32_t>(i));
        if (lv_obj_check_type(child, &lv_label_class) && child != ui_button_get_icon(btn)) {
            return child;
        }
    }
    return nullptr;
}

/// Tracks tall for a pixel height in these cases: one cell or two.
int rows_for(int h) {
    return h > kCellPx ? 4 : 2;
}

ControlButtonsLayout layout_for(int colspan, int w, int h, int need = kEnglishNeed,
                                bool tiny = false) {
    return decide_control_buttons_layout(colspan, rows_for(h), w, h, kPad, kGap, need, tiny);
}

} // namespace

TEST_CASE("control buttons: labels and stacking follow the tile and label widths",
          "[control_buttons][layout]") {
    // Each side-by-side button at two cells is (233 - 16 - 8) / 2 = 104px.
    struct Row {
        const char* name;
        int colspan, w, h, need;
        bool tiny, column, labels;
    };
    const Row rows[] = {
        {"label just fits", 4, kTwoCellsPx, kCellPx, 104, false, false, true},
        {"one pixel too wide", 4, kTwoCellsPx, kCellPx, 105, false, false, false},
        {"tiny screen", 4, kTwoCellsPx, kCellPx, kEnglishNeed, true, false, false},
        {"tiny screen, wide tile", 8, 470, kCellPx, kEnglishNeed, true, false, false},
        {"tall two-cell tile stacks", 4, kTwoCellsPx, 470, kEnglishNeed, false, true, true},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        const auto l = layout_for(row.colspan, row.w, row.h, row.need, row.tiny);
        CHECK(l.column == row.column);
        CHECK(l.labels == row.labels);
    }
}

TEST_CASE_METHOD(LVGLUITestFixture, "control buttons tile lays its buttons out for its size",
                 "[control_buttons][panel_widget]") {
    PanelWidgetHarness<ControlButtonsWidget> h(test_screen(), "control_buttons");
    lv_obj_t* primary = h.child("btn_primary");
    lv_obj_t* stop = h.child("btn_stop");
    REQUIRE(primary != nullptr);
    REQUIRE(stop != nullptr);
    lv_obj_t* stop_label = text_label(stop);
    REQUIRE(stop_label != nullptr);

    auto inside_root = [&](lv_obj_t* btn) {
        lv_area_t r, b;
        lv_obj_get_coords(h.root(), &r);
        lv_obj_get_coords(btn, &b);
        return b.x1 >= r.x1 && b.y1 >= r.y1 && b.x2 <= r.x2 && b.y2 <= r.y2;
    };

    struct Row {
        const char* name;
        int colspan, rowspan, w, h;
        bool stacked, labels;
        int fills_height; // -1: not pinned at this size
    };
    const Row row = GENERATE(Row{"one cell wide, two tall", 2, 4, 120, 250, true, false, -1},
                             Row{"two cells wide", 4, 2, 300, 120, false, true, -1},
                             Row{"two by two cells", 4, 4, 300, 300, false, true, 1},
                             Row{"one cell tall stays capped", 4, 2, 300, 300, false, true, 0},
                             Row{"one cell", 2, 2, 120, 120, false, false, -1});
    INFO(row.name);
    h.resize(row.colspan, row.rowspan, row.w, row.h);
    if (row.stacked) {
        CHECK(lv_obj_get_y(stop) > lv_obj_get_y(primary));
        CHECK(lv_obj_get_x(stop) == lv_obj_get_x(primary));
    } else {
        CHECK(lv_obj_get_x(stop) > lv_obj_get_x(primary));
        CHECK(lv_obj_get_y(stop) == lv_obj_get_y(primary));
        if (row.fills_height >= 0) {
            const int32_t inner_h = lv_obj_get_content_height(h.root());
            CHECK((lv_obj_get_height(primary) == inner_h) == (row.fills_height == 1));
            CHECK((lv_obj_get_height(stop) == inner_h) == (row.fills_height == 1));
        }
    }
    CHECK(lv_obj_is_hidden(stop_label) != row.labels);
    CHECK(inside_root(primary));
    CHECK(inside_root(stop));
}

TEST_CASE_METHOD(LVGLUITestFixture, "control buttons size labels for the transient labels too",
                 "[control_buttons][panel_widget]") {
    PanelWidgetHarness<ControlButtonsWidget> h(test_screen(), "control_buttons");
    lv_obj_t* primary = h.child("btn_primary");
    REQUIRE(primary != nullptr);
    lv_obj_t* label = text_label(primary);
    REQUIRE(label != nullptr);
    const lv_font_t* font = lv_obj_get_style_text_font(label, LV_PART_MAIN);

    // "Resuming..." is wider than the steady labels; a button sized only for
    // Pause/Resume overflows the moment a resume is in flight.
    const int resuming =
        static_cast<int>(helix::ui::text_width(lv_tr(helix::ui::kControlLabelResuming), font));
    const int resume =
        static_cast<int>(helix::ui::text_width(lv_tr(helix::ui::kControlLabelResume), font));
    REQUIRE(resuming > resume);
    CHECK(h.widget().button_need_px() > resuming);
}
