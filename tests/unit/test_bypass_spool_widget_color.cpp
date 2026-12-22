// SPDX-License-Identifier: GPL-3.0-or-later
/**
 * @file test_bypass_spool_widget_color.cpp
 * @brief The bypass swatch must paint black, which is the same integer as "unset".
 */

#include "ui_bypass_spool_widget.h"
#include "ui_spool_canvas.h"

#include "../test_fixtures.h"
#include "translation_loader.h"

#include <string>

#include "../catch_amalgamated.hpp"

using helix::ui::bypass_spool_create;
using helix::ui::bypass_spool_set_color;
using helix::ui::BypassSpoolWidgets;

namespace {

/// The canvas's own pre-any-set_color() default (ui_spool_canvas.cpp).
constexpr uint32_t kCanvasDefault = 0xE0E0E0;

uint32_t canvas_rgb(const BypassSpoolWidgets& w) {
    lv_color_t c = ui_spool_canvas_get_color(w.spool_canvas);
    return (static_cast<uint32_t>(c.red) << 16) | (static_cast<uint32_t>(c.green) << 8) |
           static_cast<uint32_t>(c.blue);
}

} // namespace

TEST_CASE_METHOD(LVGLTestFixture, "bypass swatch paints black, a color, and black again",
                 "[ams][bypass][spool_widget]") {
    BypassSpoolWidgets w = bypass_spool_create(lv_screen_active(), nullptr, nullptr);
    REQUIRE(w.valid());
    REQUIRE(w.spool_canvas != nullptr);
    REQUIRE(canvas_rgb(w) == kCanvasDefault);

    // Black first: a dedup cache that starts at 0 would read it as unchanged.
    for (uint32_t rgb : {0x000000u, 0x00AEFFu, 0x00AEFFu, 0x000000u}) {
        CAPTURE(rgb);
        bypass_spool_set_color(w, rgb);
        CHECK(canvas_rgb(w) == rgb);
        CHECK(w.color_painted);
    }

    helix::ui::bypass_spool_destroy(w);
}
