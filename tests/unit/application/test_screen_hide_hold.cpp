// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "lvgl_test_fixture.h"
#include "screen_hide_hold.h"

#include "../../catch_amalgamated.hpp"

using helix::ScreenHideHold;

namespace {

bool is_hidden(lv_obj_t* obj) {
    return lv_obj_is_hidden(obj);
}

} // namespace

TEST_CASE_METHOD(LVGLTestFixture, "ScreenHideHold skips a screen deleted mid-hold",
                 "[application][display][screen_hide]") {
    ScreenHideHold hold;
    lv_obj_t* doomed = lv_obj_create(nullptr);
    hold.acquire(doomed);
    REQUIRE(is_hidden(doomed));
    lv_obj_delete(doomed);

    // Must not write to the freed screen.
    hold.release();
    CHECK_FALSE(hold.is_held());

    // And the next hold starts clean.
    hold.acquire(test_screen());
    CHECK(is_hidden(test_screen()));
    hold.release();
    CHECK_FALSE(is_hidden(test_screen()));
}
