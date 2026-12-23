// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "glass_shading.h"

#include <cstdint>
#include <cstdlib>

#include "../catch_amalgamated.hpp"

using helix::ui::glass_rim_color;
using helix::ui::glass_stops;
using helix::ui::GlassFamily;
using helix::ui::GlassStops;

namespace {

bool same(lv_color_t a, lv_color_t b) {
    return a.red == b.red && a.green == b.green && a.blue == b.blue;
}

int hue_distance(int a, int b) {
    const int d = std::abs(a - b) % 360;
    return d > 180 ? 360 - d : d;
}

} // namespace

TEST_CASE("glass_stops: no hue shift", "[glass]") {
    for (uint32_t hex : {0x3A7CC8u, 0xD94848u, 0x5CB85Cu, 0xE8A83Au, 0x7C6CC8u}) {
        const lv_color_t base = lv_color_hex(hex);
        const lv_color_hsv_t base_hsv = lv_color_to_hsv(base);
        if (base_hsv.s < 10) {
            continue;
        }
        for (GlassFamily f : {GlassFamily::Raised, GlassFamily::Surface, GlassFamily::Recessed}) {
            for (bool dark : {true, false}) {
                for (bool pressed : {false, true}) {
                    const GlassStops s = glass_stops(f, base, dark, pressed);
                    for (int i = 0; i < s.count; ++i) {
                        CAPTURE(hex, static_cast<int>(f), dark, pressed, i);
                        const lv_color_hsv_t hsv = lv_color_to_hsv(s.color[i]);
                        CHECK(hue_distance(hsv.h, base_hsv.h) <= 4);
                    }
                }
            }
        }
    }
}

TEST_CASE("glass_stops: none has no stops", "[glass]") {
    const lv_color_t base = lv_color_hex(0x3A7CC8);
    CHECK(glass_stops(GlassFamily::None, base, true, false).count == 0);
    CHECK(glass_stops(GlassFamily::None, base, false, true).count == 0);
    CHECK(same(glass_rim_color(GlassFamily::None, base, true), base));
}
