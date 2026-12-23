// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// Chevron geometry shared by the AMS path canvas and the filament panel's
// motion glyph, and the manual-move duration that times the glyph.

#include "filament_motion.h"
#include "filament_path_geometry.h"

#include <cmath>

#include "../catch_amalgamated.hpp"

using namespace helix::ui::pathgeo;
using Catch::Approx;

namespace {

FilamentPath vertical(float y0, float y1) {
    FilamentPath p;
    p.add_line(10.0f, y0, 10.0f, y1);
    return p;
}

} // namespace

TEST_CASE("chevrons_along keeps whole chevrons inside the path", "[filament-chevrons]") {
    const FilamentPath p = vertical(0.0f, 41.0f);
    const ChevronSize s{3.0f, 4.0f, 1.0f, 20.0f};
    Chevron out[16];
    // Phase 0: the centers at 0 and 40 would trail above the start or pass 41.
    REQUIRE(chevrons_along(p, s, 0.0f, false, out, 16) == 1);
    CHECK(out[0].tip.y == Approx(22.0f));
    // A phase past one spacing wraps, and a negative one wraps forward.
    CHECK(chevrons_along(p, s, 20.0f, false, out, 16) == 1);
    CHECK(chevrons_along(p, s, -15.0f, false, out, 16) == 2);                   // centers 5, 25
    CHECK(chevrons_along(vertical(0.0f, 400.0f), s, 5.0f, false, out, 3) == 3); // capped

    const ChevronSize no_spacing{3.0f, 4.0f, 1.0f, 0.0f};
    CHECK(chevrons_along(FilamentPath{}, s, 0.0f, false, out, 16) == 0);
    CHECK(chevrons_along(vertical(0.0f, 2.0f), s, 0.0f, false, out, 16) == 0);
    CHECK(chevrons_along(vertical(0.0f, 100.0f), s, 0.0f, false, nullptr, 16) == 0);
    CHECK(chevrons_along(vertical(0.0f, 100.0f), no_spacing, 0.0f, false, out, 16) == 0);
}

TEST_CASE("manual_motion_duration_ms times a move by its length and speed", "[filament-chevrons]") {
    CHECK(helix::manual_motion_duration_ms(10, 5) == 2000u);
    CHECK(helix::manual_motion_duration_ms(25, 10) == 2500u);
    CHECK(helix::manual_motion_duration_ms(1, 50) == helix::kMinManualMotionMs);
    CHECK(helix::manual_motion_duration_ms(10, 0) == helix::kMinManualMotionMs);
    CHECK(helix::manual_motion_duration_ms(0, 5) == helix::kMinManualMotionMs);
    CHECK(helix::manual_motion_duration_ms(100000, 1) == helix::kMaxManualMotionMs);
}
