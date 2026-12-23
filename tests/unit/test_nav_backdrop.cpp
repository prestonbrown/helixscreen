// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_nav_backdrop.cpp
 * @brief OverlayBackdrop: per-overlay backdrops, the keyboard-dismiss latch, release
 */

#include "ui_nav_backdrop.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/navigation_manager_test_access.h"
#include "../test_helpers/widget_in_tree.h"

#include "../catch_amalgamated.hpp"

using helix::ui::OverlayBackdrop;

namespace {

struct BackdropFixture : public LVGLUITestFixture {
    lv_obj_t* make() {
        return lv_obj_create(test_screen());
    }
    static void track(OverlayBackdrop& b, lv_obj_t* overlay, lv_obj_t* backdrop) {
        NavigationManagerTestAccess::track_nested_backdrop(b, overlay, backdrop);
    }
};

} // namespace

TEST_CASE_METHOD(BackdropFixture, "The keyboard-dismiss latch is consumed once",
                 "[navigation][nav_backdrop]") {
    OverlayBackdrop b;
    CHECK_FALSE(b.take_keyboard_dismiss());

    b.note_press(true);
    CHECK(b.take_keyboard_dismiss());
    CHECK_FALSE(b.take_keyboard_dismiss());

    b.note_press(false);
    CHECK_FALSE(b.take_keyboard_dismiss());
}

TEST_CASE_METHOD(BackdropFixture, "backdrops are retired, rekeyed and scrubbed per overlay",
                 "[navigation][nav_backdrop]") {
    OverlayBackdrop b;
    lv_obj_t *retired = make(), *retired_bd = make(), *old_root = make(), *rekeyed_bd = make();
    lv_obj_t *new_root = make(), *scrubbed = make(), *scrubbed_bd = make();
    lv_obj_t *rest = make(), *rest_bd = make();
    track(b, retired, retired_bd);
    track(b, old_root, rekeyed_bd);
    track(b, scrubbed, scrubbed_bd);
    track(b, rest, rest_bd);

    b.retire(retired);
    CHECK(helix::test::widget_in_tree(retired_bd)); // deletion is deferred
    b.retire(retired);                              // already gone: no-op
    b.rekey(old_root, new_root);
    b.retire(old_root);
    b.scrub(scrubbed);
    b.retire(scrubbed);
    process_lvgl(50);
    CHECK_FALSE(helix::test::widget_in_tree(retired_bd));
    CHECK(helix::test::widget_in_tree(rekeyed_bd));
    CHECK(helix::test::widget_in_tree(rest_bd));

    b.retire(new_root);
    b.retire_all();
    process_lvgl(50);
    CHECK_FALSE(helix::test::widget_in_tree(rekeyed_bd));
    CHECK_FALSE(helix::test::widget_in_tree(rest_bd));
    CHECK(helix::test::widget_in_tree(scrubbed_bd)); // forgotten, never deleted
}
