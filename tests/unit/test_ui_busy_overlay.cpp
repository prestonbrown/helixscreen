// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_busy_overlay.h"

#include "../lvgl_test_fixture.h"

#include "../catch_amalgamated.hpp"

using helix::BusyOverlay;

TEST_CASE_METHOD(LVGLTestFixture, "BusyOverlay shows after its grace time unless hidden first",
                 "[ui_busy_overlay]") {
    BusyOverlay::hide();

    // Hidden inside the grace time: nothing appears when it runs out.
    BusyOverlay::show("Testing...", 300);
    REQUIRE(BusyOverlay::is_pending());
    REQUIRE_FALSE(BusyOverlay::is_visible());
    BusyOverlay::hide();
    REQUIRE_FALSE(BusyOverlay::is_pending());
    process_lvgl(400);
    REQUIRE_FALSE(BusyOverlay::is_visible());

    // Left alone, a second show() joining the first: it appears.
    BusyOverlay::show("First", 300);
    BusyOverlay::show("Second", 300);
    process_lvgl(400);
    REQUIRE(BusyOverlay::is_visible());
    REQUIRE_FALSE(BusyOverlay::is_pending());
    BusyOverlay::hide();
    REQUIRE_FALSE(BusyOverlay::is_visible());

    // No grace time: shown at once.
    BusyOverlay::show("Testing...", 0);
    REQUIRE(BusyOverlay::is_visible());
    REQUIRE_FALSE(BusyOverlay::is_pending());
    BusyOverlay::hide();
    REQUIRE_FALSE(BusyOverlay::is_visible());
    process_lvgl(20); // the backdrop's deferred delete
}
