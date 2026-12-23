// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#include "ui_obj_flags.h"
#include "ui_settings_touch.h"

#include "../lvgl_ui_test_fixture.h"
#include "display_settings_manager.h"
#include "page_scroll_auto_inject.h"
#include "panel_widget.h"

#include "../catch_amalgamated.hpp"

using namespace helix::ui;

namespace {
lv_obj_t* add_vscroll(lv_obj_t* parent, int n) {
    lv_obj_t* c = lv_obj_create(parent);
    lv_obj_set_size(c, 400, 200);
    lv_obj_set_scrollable(c, true);
    lv_obj_set_flex_flow(c, LV_FLEX_FLOW_COLUMN);
    for (int i = 0; i < n; ++i) {
        lv_obj_t* r = lv_obj_create(c);
        lv_obj_set_size(r, lv_pct(100), 60);
    }
    return c;
}
} // namespace

TEST_CASE_METHOD(LVGLUITestFixture, "AutoInject equips only the page's own overflowing list",
                 "[page_scroll_buttons][ui]") {
    auto& dsm = helix::DisplaySettingsManager::instance();
    dsm.init_subjects();
    auto& inj = PageScrollAutoInject::instance();
    inj.shutdown(); // clean slate
    inj.init();
    dsm.set_page_scroll_buttons(true);

    lv_draw_buf_t* src = lv_draw_buf_create(200, 200, LV_COLOR_FORMAT_RGB565, 0);
    REQUIRE(src != nullptr);
    lv_obj_t* root = lv_obj_create(test_screen());
    lv_obj_set_size(root, 480, 320);

    lv_obj_t* page = add_vscroll(root, 5);
    lv_obj_t* nested = add_vscroll(page, 20);
    lv_obj_t* fits = add_vscroll(root, 1);
    lv_obj_t* horizontal = add_vscroll(root, 20);
    lv_obj_set_scroll_dir(horizontal, LV_DIR_HOR);

    // A home tile's gutter would be most of the tile's height, so the walk stops at the tile's
    // mark. Most tile roots do not scroll and hold something that does; one scrolls itself.
    lv_obj_t* tile = lv_obj_create(root);
    lv_obj_set_size(tile, 240, 200);
    lv_obj_set_scrollable(tile, false);
    helix::ui::obj_set_flags(tile, helix::kPanelWidgetTileFlag, true);
    lv_obj_t* in_tile = add_vscroll(tile, 20);
    lv_obj_t* scrolling_tile = add_vscroll(root, 20);
    helix::ui::obj_set_flags(scrolling_tile, helix::kPanelWidgetTileFlag, true);

    // An lv_image reports its source size as content, so a picture larger than its box
    // "overflows"; it draws scaled and a gutter would page nothing.
    lv_obj_t* img = lv_image_create(root);
    lv_image_set_src(img, src);
    lv_obj_set_size(img, 160, 160);
    lv_image_set_inner_align(img, LV_IMAGE_ALIGN_CONTAIN);
    lv_obj_update_layout(root);
    REQUIRE(lv_obj_get_scroll_bottom(img) > 0);

    // The second walk is navigating back to a cached panel: the page list is already managed,
    // and its claim still covers the list nested in it.
    for (int walk = 1; walk <= 2; ++walk) {
        CAPTURE(walk);
        inj.on_root_shown(root);
        process_lvgl(20);
        CHECK(inj.managed_count() == 1);
        CHECK(lv_obj_find_by_name(page, "up") != nullptr);
        for (lv_obj_t* skipped : {nested, fits, horizontal, tile, in_tile, scrolling_tile, img})
            CHECK(lv_obj_find_by_name(skipped, "up") == nullptr);
    }

    inj.shutdown();
    lv_obj_delete(root);
    process_lvgl(20);
    lv_draw_buf_destroy(src);
}

// Print Files fills its list after NavigationManager has walked the panel. LVGL lays out a
// hidden subtree too, but the walk never claims inside one.
TEST_CASE_METHOD(LVGLUITestFixture, "AutoInject equips a list filled after the walk once it shows",
                 "[page_scroll_buttons][page_scroll_late_fill][ui]") {
    auto& dsm = helix::DisplaySettingsManager::instance();
    dsm.init_subjects();
    auto& inj = PageScrollAutoInject::instance();

    for (const bool hidden : {false, true}) {
        CAPTURE(hidden);
        inj.shutdown();
        inj.init();
        dsm.set_page_scroll_buttons(true);

        lv_obj_t* root = lv_obj_create(test_screen());
        lv_obj_set_size(root, 480, 320);
        lv_obj_t* list = add_vscroll(root, 0);
        lv_obj_update_layout(root);
        inj.on_root_shown(root);
        REQUIRE(inj.managed_count() == 0);

        lv_obj_set_hidden(root, hidden);
        for (int i = 0; i < 20; ++i) {
            lv_obj_t* r = lv_obj_create(list);
            lv_obj_set_size(r, lv_pct(100), 60);
        }
        const std::size_t before = inj.late_rewalk_count();
        for (int pass = 0; pass < 10; ++pass) {
            lv_obj_mark_layout_as_dirty(list);
            lv_obj_update_layout(root); // the display refresh does this each frame
            process_lvgl(10);
        }
        if (hidden) {
            CHECK(inj.late_rewalk_count() == before);
            CHECK(inj.managed_count() == 0);
            lv_obj_set_hidden(root, false);
            inj.on_root_shown(root);
        }
        CHECK(inj.managed_count() == 1);
        CHECK(lv_obj_find_by_name(list, "up") != nullptr);

        inj.shutdown();
        lv_obj_delete(root);
        process_lvgl(20);
    }
}

// The Touch page's toggle and Web Setup apply the setting to the screen already showing.
TEST_CASE_METHOD(LVGLUITestFixture, "turning page scroll buttons on equips the current screen",
                 "[page_scroll_buttons][ui]") {
    auto& dsm = helix::DisplaySettingsManager::instance();
    dsm.init_subjects();
    auto& inj = PageScrollAutoInject::instance();
    inj.shutdown();
    inj.init();
    add_vscroll(test_screen(), 20);
    lv_obj_update_layout(test_screen());

    helix::settings::apply_page_scroll_buttons(true);
    const std::size_t on = inj.managed_count();
    helix::settings::apply_page_scroll_buttons(false);
    process_lvgl(20);
    const std::size_t off = inj.managed_count();
    inj.shutdown();

    CHECK(on == 1);
    CHECK(off == 0);
}
