// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_content_width_cap.cpp
 * @brief The ultrawide content width cap: 2.4 x screen height
 *
 * These tests cover the pure rule in include/content_width_cap.h. The wiring
 * that writes it onto overlays and main panels lives in
 * test_content_width_cap_push.cpp.
 */

#include "content_width_cap.h"

#include "../catch_amalgamated.hpp"

using helix::content_cap_overflow;
using helix::content_max_width;
using helix::dialog_max_width;
using helix::fit_dialog_scroller;

TEST_CASE("The content cap is 2.4 x the height, which only an ultrawide screen reaches",
          "[content-cap]") {
    // 2.4 x 320 is 768 exactly; floating-point 2.4 would truncate to 767.
    struct Row {
        int32_t w, h, cap, overflow; // w is the view's width
    };
    for (const Row r : {Row{1480 - 54, 320, 768, 658}, Row{1920 - 76, 440, 1056, 788},
                        Row{800, 480, 1152, 0}, Row{1024, 600, 1440, 0}, Row{480, 800, 1920, 0},
                        Row{600, 1024, 2457, 0}, Row{320, 1480, 3552, 0}}) {
        CAPTURE(r.w, r.h);
        CHECK(content_max_width(r.h) == r.cap);
        CHECK(content_cap_overflow(r.w, content_max_width(r.h)) == r.overflow);
    }
    CHECK(content_cap_overflow(768, 768) == 0);
    CHECK(content_cap_overflow(769, 768) == 1);
    // No cap registered: nothing is taken from the view.
    CHECK(content_cap_overflow(1426, 0) == 0);
}

TEST_CASE("Dialogs cap at 1.8 x height, which no standard screen's dialog reaches",
          "[content-cap][dialog-cap]") {
    CHECK(dialog_max_width(320) == 576);
    CHECK(dialog_max_width(440) == 792);
    // Every standard landscape screen's own width fits under its cap.
    struct Screen {
        int32_t w;
        int32_t h;
    };
    for (const Screen s : {Screen{480, 272}, Screen{800, 480}, Screen{1920, 1080}}) {
        INFO(s.w << "x" << s.h);
        CHECK(dialog_max_width(s.h) >= s.w * 9 / 10);
    }
}

TEST_CASE("A dialog's scroll area grows into spare room and shrinks to fit", "[dialog-fit]") {
    // 40px hidden, 100px of room: shows all of it.
    CHECK(fit_dialog_scroller(150, 40, 200, 300) == 190);
    // 40px hidden, 25px of room: grows only as far as the screen allows.
    CHECK(fit_dialog_scroller(150, 40, 275, 300) == 175);
    // Nothing hidden: unchanged, however much room.
    CHECK(fit_dialog_scroller(150, 0, 200, 300) == 150);
    // The dialog overruns the screen by 30: the scroll area gives it back.
    CHECK(fit_dialog_scroller(150, 40, 330, 300) == 120);
    // Never negative.
    CHECK(fit_dialog_scroller(20, 0, 400, 300) == 0);
}

TEST_CASE("A page without a band stretches until the host is wider than kUncappedWidth",
          "[content-cap]") {
    using helix::panel_content_width;
    struct Size {
        int32_t host_w, ver_res, want;
    };
    for (const Size s : {Size{1280 - 76, 400, 1204},  // cap 960: no empty strip
                         Size{1920 - 76, 480, 1844},  // cap 1152: no empty strip
                         Size{1920 - 76, 1080, 1844}, // cap 2592 never binds
                         Size{800 - 76, 480, 724},    // unchanged
                         Size{480 - 54, 272, 426},    // unchanged
                         Size{2560 - 76, 720, 1920},  // genuinely huge: held back
                         Size{3840 - 76, 1080, 2592}}) {
        CAPTURE(s.host_w, s.ver_res);
        CHECK(panel_content_width(s.host_w, content_max_width(s.ver_res)) == s.want);
    }
}
