// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_obj_flags.h"
#include "ui_settings_touch.h"

#include "../lvgl_ui_test_fixture.h"
#include "display_settings_manager.h"
#include "page_scroll_auto_inject.h"
#include "page_scroll_controller.h"
#include "page_scroll_math.h"
#include "panel_widget.h"

#include "../catch_amalgamated.hpp"

using namespace helix::ui;

namespace {
// Build a column-flex scrollable container with `n` fixed-height rows.
lv_obj_t* make_scroll_container(lv_obj_t* parent, int n, int32_t h) {
    lv_obj_t* c = lv_obj_create(parent);
    lv_obj_set_size(c, 400, 200);
    lv_obj_set_scrollable(c, true);
    lv_obj_set_flex_flow(c, LV_FLEX_FLOW_COLUMN);
    for (int i = 0; i < n; ++i) {
        lv_obj_t* row = lv_obj_create(c);
        lv_obj_set_size(row, lv_pct(100), h);
    }
    lv_obj_update_layout(c);
    return c;
}
} // namespace

TEST_CASE_METHOD(LVGLUITestFixture, "PageScrollController adds a gutter and detach takes it back",
                 "[page_scroll_buttons][ui]") {
    lv_obj_t* c = make_scroll_container(test_screen(), 20, 60); // 1200px >> 200px
    REQUIRE(lv_obj_get_scroll_bottom(c) > 0);
    const lv_scrollbar_mode_t original = lv_obj_get_scrollbar_mode(c);

    PageScrollController ctl;
    REQUIRE(ctl.attach(c));
    CHECK(ctl.gutter() != nullptr);
    CHECK(ctl.up_button() != nullptr);
    CHECK(ctl.down_button() != nullptr);
    lv_obj_update_layout(c);
    CHECK(lv_obj_get_content_width(c) < 400);
    CHECK(lv_obj_get_scrollbar_mode(c) == LV_SCROLLBAR_MODE_OFF);

    ctl.detach();
    process_lvgl(20); // flush lv_obj_delete_async
    CHECK(ctl.gutter() == nullptr);
    CHECK(lv_obj_get_style_pad_right(c, LV_PART_MAIN) == 0);
    CHECK(lv_obj_get_scrollbar_mode(c) == original);
}

TEST_CASE_METHOD(LVGLUITestFixture, "PageScrollController disables up at top and pages down",
                 "[page_scroll_buttons][ui]") {
    lv_obj_t* c = make_scroll_container(test_screen(), 20, 60);
    // page_down() animates when the Animations setting is on; force it off so the
    // scroll offset is deterministic immediately after the call.
    helix::DisplaySettingsManager::instance().init_subjects();
    helix::DisplaySettingsManager::instance().set_animations_enabled(false);

    PageScrollController ctl;
    REQUIRE(ctl.attach(c));
    // A second scroller on the screen: a tap pages only its own container.
    lv_obj_t* other = make_scroll_container(test_screen(), 20, 60);
    PageScrollController other_ctl;
    REQUIRE(other_ctl.attach(other));

    // At top: up disabled, down enabled.
    CHECK(lv_obj_has_state(ctl.up_button(), LV_STATE_DISABLED));
    CHECK_FALSE(lv_obj_has_state(ctl.down_button(), LV_STATE_DISABLED));

    int32_t before = lv_obj_get_scroll_y(c);
    lv_obj_send_event(ctl.down_button(), LV_EVENT_CLICKED, nullptr); // no animation, see above
    lv_obj_update_layout(c);
    CHECK(lv_obj_get_scroll_y(c) > before);
    CHECK(lv_obj_get_scroll_y(other) == 0);

    // Scroll to the very bottom: down disabled.
    lv_obj_scroll_to_y(c, lv_obj_get_scroll_bottom(c) + lv_obj_get_scroll_y(c), LV_ANIM_OFF);
    ctl.refresh_reach_state();
    CHECK(lv_obj_has_state(ctl.down_button(), LV_STATE_DISABLED));
    CHECK_FALSE(lv_obj_has_state(ctl.up_button(), LV_STATE_DISABLED));
}

TEST_CASE_METHOD(LVGLUITestFixture, "PageScrollController hides gutter when content fits",
                 "[page_scroll_buttons][ui]") {
    lv_obj_t* c = make_scroll_container(test_screen(), 1, 40); // 40px << 200px, no overflow
    // LVGL doesn't clamp lv_obj_get_scroll_bottom() to 0 when content is smaller
    // than the viewport, it goes negative (see lv_obj_scroll_by_bounded's own
    // `if (scroll_max < 0) scroll_max = 0;` clamp). <=0 is the real "no room
    // below" invariant, matching page_scroll_math.h's documented contract.
    REQUIRE(lv_obj_get_scroll_bottom(c) <= 0);

    PageScrollController ctl;
    REQUIRE(ctl.attach(c));
    CHECK(lv_obj_is_hidden(ctl.gutter()));
    // No reserved padding while hidden, content keeps full width.
    CHECK(lv_obj_get_style_pad_right(c, LV_PART_MAIN) == 0);
}

TEST_CASE_METHOD(LVGLUITestFixture, "PageScrollController survives container deletion",
                 "[page_scroll_buttons][ui]") {
    lv_obj_t* c = make_scroll_container(test_screen(), 20, 60);

    // ctl must outlive the container deletion below so its destructor runs
    // (safely, since container_ is already null) after the container is gone.
    PageScrollController ctl;
    REQUIRE(ctl.attach(c));

    bool deleted_fired = false;
    ctl.set_on_container_deleted([&deleted_fired]() { deleted_fired = true; });

    // LV_EVENT_DELETE fires synchronously within lv_obj_delete, which invokes
    // container_event_cb -> on_container_deleted() before this call returns.
    lv_obj_delete(c);
    process_lvgl(20); // flush any async gutter deletion from LVGL's own teardown

    CHECK_FALSE(ctl.alive());
    CHECK(ctl.gutter() == nullptr);
    CHECK(deleted_fired);
}

TEST_CASE_METHOD(LVGLUITestFixture,
                 "PageScrollController survives gutter destruction via container repopulation",
                 "[page_scroll_buttons][ui]") {
    lv_obj_t* c = make_scroll_container(test_screen(), 20, 60);

    PageScrollController ctl;
    REQUIRE(ctl.attach(c));
    REQUIRE(ctl.gutter() != nullptr);
    // Container mutated by attach: native scrollbar suppressed while the gutter owns
    // the right strip.
    REQUIRE(lv_obj_get_scrollbar_mode(c) == LV_SCROLLBAR_MODE_OFF);

    bool pruned = false;
    ctl.set_on_container_deleted([&pruned]() { pruned = true; });

    // Repopulate: wipe the container's children (the gutter among them) while the
    // container object itself survives. This is the #1123 pattern, the gutter is a
    // child of the container, so lv_obj_clean() destroys it, but the container's own
    // LV_EVENT_DELETE never fires. Without a gutter-death subscription the controller
    // keeps a dangling gutter_ and the next scroll drives refresh_reach_state() into a
    // use-after-free (SIGBUS in lv_obj_get_screen while invalidating the freed gutter).
    lv_obj_clean(c);
    process_lvgl(20); // flush any async deletions

    // The controller must have noticed its gutter died and detached cleanly.
    CHECK(ctl.gutter() == nullptr); // no dangling gutter pointer
    CHECK(ctl.up_button() == nullptr);
    CHECK(ctl.down_button() == nullptr);
    CHECK_FALSE(ctl.alive()); // owner notified to prune + allow re-inject
    CHECK(pruned);
    // Surviving container restored to its pre-attach state.
    CHECK(lv_obj_get_style_pad_right(c, LV_PART_MAIN) == 0);
    CHECK(lv_obj_get_scrollbar_mode(c) != LV_SCROLLBAR_MODE_OFF);

    // Smoking gun: a scroll event after repopulation must not touch freed memory.
    lv_obj_send_event(c, LV_EVENT_SCROLL, nullptr);
    process_lvgl(20);
    CHECK(ctl.gutter() == nullptr);
}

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
