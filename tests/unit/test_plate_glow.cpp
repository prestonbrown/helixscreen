// SPDX-License-Identifier: GPL-3.0-or-later
#include "plate_glow.h"

#include "../catch_amalgamated.hpp"

using namespace helix;

TEST_CASE("render_region_glow: a huge region renders coarser, not bigger", "[plate_glow]") {
    const GlowQuad q{{{0, 0}, {1600, 0}, {1600, 1200}, {0, 1200}}};
    const PlateGlowMask m = render_region_glow({q}, {800, 600}, 1000.f, 0.5f, 200.f);
    CHECK(m.step > 1);
    CHECK(m.alpha.size() <= kMaxGlowMaskBytes);
    CHECK(m.alpha.size() == size_t(m.w) * size_t(m.h));
    // The mask still spans the whole region once drawn at its step.
    CHECK(m.w * m.step >= 1600);
    CHECK(m.h * m.step >= 1200);
    CHECK(m.w * m.step < 1600 + m.step);
}
