// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * The top layer carries the theme's body font.
 *
 * LVGL strips every style off lv_layer_top() when it creates the display, so
 * text there that sets no font of its own falls back to LV_FONT_DEFAULT
 * instead of the breakpoint's body font the screens inherit. A dialog shown
 * on the top layer then renders its button captions in a different size from
 * every other dialog, and one moved there after layout (the crash report
 * dialog) keeps the label size it measured on the screen while drawing the
 * larger font, which clips the caption at 480x272.
 */

#include "../lvgl_ui_test_fixture.h"
#include "core/update_queue.h"
#include "theme_manager.h"

#include "../catch_amalgamated.hpp"

namespace {

const lv_font_t* font_of(lv_obj_t* obj) {
    return lv_obj_get_style_text_font(obj, LV_PART_MAIN);
}

/// A label measured on the active screen, then moved to the top layer: the
/// font it draws with and the height it measured must agree.
void check_label_moved_to_top_layer() {
    lv_obj_t* label = lv_label_create(lv_screen_active());
    lv_label_set_text(label, "Send Report");
    lv_obj_update_layout(label);
    const lv_font_t* screen_font = font_of(label);
    const int32_t measured_h = lv_obj_get_height(label);

    lv_obj_set_parent(label, lv_layer_top());

    CHECK(font_of(lv_layer_top()) == font_of(lv_screen_active()));
    CHECK(font_of(label) == screen_font);
    CHECK(lv_font_get_line_height(font_of(label)) == measured_h);
    lv_obj_delete(label);
}

} // namespace

TEST_CASE_METHOD(LVGLUITestFixture, "text on the top layer uses the screen's body font",
                 "[theme][modal]") {
    lv_display_t* disp = lv_display_get_default();
    REQUIRE(disp != nullptr);

    SECTION("at the fixture's resolution") {
        check_label_moved_to_top_layer();
    }

    SECTION("after the base font follows a breakpoint change") {
        const lv_font_t* before = font_of(lv_screen_active());
        {
            ScopedResolution res(disp, 480, 272);
            theme_manager_refresh_base_font(disp);
            // Precondition: the breakpoint really picked a different body font.
            REQUIRE(font_of(lv_screen_active()) != before);
            check_label_moved_to_top_layer();
        }
        theme_manager_refresh_base_font(disp);
        CHECK(font_of(lv_layer_top()) == before);
    }

    helix::ui::UpdateQueue::instance().drain();
}

/// LVGL's base theme sizes its paddings from the display it was built for, so a
/// refresh against another display has to rebuild it even when the body font
/// stays the same. A dropdown wears the base theme's small padding.
TEST_CASE_METHOD(LVGLUITestFixture, "a base-font refresh rebuilds the base theme for its display",
                 "[theme]") {
    lv_display_t* home = lv_display_get_default();
    REQUIRE(home != nullptr);
    auto dropdown_gap = []() {
        lv_obj_t* probe = lv_dropdown_create(lv_screen_active());
        const int32_t gap = lv_obj_get_style_pad_row(probe, LV_PART_MAIN);
        lv_obj_delete(probe);
        return gap;
    };
    theme_manager_refresh_base_font(home);
    const int32_t home_gap = dropdown_gap();

    // 1280x720 moves the body font on a large display; 1200x480 brings back the
    // fixture's font while the display is still large.
    for (const auto& [w, h] : {std::pair{1280, 720}, std::pair{1200, 480}}) {
        lv_display_t* other = lv_display_create(w, h);
        theme_manager_refresh_base_font(other);
        lv_display_delete(other);
    }
    lv_display_set_default(home);
    theme_manager_refresh_base_font(home);

    CHECK(dropdown_gap() == home_gap);
    helix::ui::UpdateQueue::instance().drain();
}
