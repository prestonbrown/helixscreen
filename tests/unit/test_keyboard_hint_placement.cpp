// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_keyboard_hint_placement.cpp
 * @brief Containment tests for on-screen keyboard alternate-character hints
 *
 * The keyboard draws a small glyph in each key's top-right corner showing the
 * character you get by long-pressing it. Key sizes vary enormously — a 2-unit
 * "?123" next to a 12-unit spacebar, across breakpoints from micro panels to
 * 1024px displays — so the hint must be placed against the key's real rect and
 * must never spill onto a neighbouring key.
 *
 * These call the real KeyboardManager::compute_hint_area. It is static and takes
 * plain geometry, so no keyboard widget or LVGL display is constructed.
 */

#include "ui_keyboard_manager.h"

#include "lvgl.h"

#include <vector>

#include "../catch_amalgamated.hpp"

namespace {

lv_area_t make_area(int32_t x1, int32_t y1, int32_t w, int32_t h) {
    // LVGL areas are inclusive on both edges.
    lv_area_t a;
    a.x1 = x1;
    a.y1 = y1;
    a.x2 = x1 + w - 1;
    a.y2 = y1 + h - 1;
    return a;
}

// TEST_MIRROR_OK: contains() is a one-line assertion utility (area containment), not logic
// under test
bool contains(const lv_area_t& outer, const lv_area_t& inner) {
    return inner.x1 >= outer.x1 && inner.y1 >= outer.y1 && inner.x2 <= outer.x2 &&
           inner.y2 <= outer.y2;
}

} // namespace

TEST_CASE("Keyboard hint: never escapes the key at any realistic size", "[ui][keyboard_hint]") {
    // The invariant that matters. Sweeps key widths from a cramped micro-breakpoint
    // key up to a full-width spacebar, key heights across every row height we ship,
    // and glyph sizes spanning font_xs at every DPI. Either the call refuses, or the
    // rect it produces is fully inside the key. There is no third outcome.
    const std::vector<int32_t> widths = {4, 8, 12, 16, 20, 24, 32, 40, 56, 64, 80, 120, 200, 420};
    const std::vector<int32_t> heights = {6, 10, 14, 18, 24, 30, 36, 48, 60, 72};
    const std::vector<int32_t> glyphs = {4, 6, 8, 9, 10, 12, 14, 16, 20};

    // Offset origin: real keys are never at (0,0), and an anchoring bug that
    // happens to work at the origin must still be caught.
    const int32_t ox = 137;
    const int32_t oy = 291;

    size_t fitted = 0;
    size_t refused = 0;

    for (int32_t w : widths) {
        for (int32_t h : heights) {
            for (int32_t g : glyphs) {
                lv_area_t btn = make_area(ox, oy, w, h);
                lv_area_t hint{};
                const int32_t gw = (g * 9) / 10; // hint_w is 0.9 * hint_h in the caller

                if (KeyboardManager::compute_hint_area(btn, gw, g, &hint)) {
                    INFO("key " << w << "x" << h << " glyph " << gw << "x" << g);
                    REQUIRE(contains(btn, hint));
                    fitted++;
                } else {
                    refused++;
                }
            }
        }
    }

    // Guard against a vacuous pass: the sweep must actually exercise both branches.
    REQUIRE(fitted > 0);
    REQUIRE(refused > 0);
}
