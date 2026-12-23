// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "screw_tilt_surface.h"

#include "../catch_amalgamated.hpp"

using helix::fit_screw_tilt_surface;
using helix::ScrewTiltSurface;

namespace {

ScrewTiltResult screw(float x, float y, float z) {
    ScrewTiltResult r;
    r.x_pos = x;
    r.y_pos = y;
    r.z_height = z;
    return r;
}

} // namespace

TEST_CASE("Three screws give the plane through them", "[calibration][screws_tilt]") {
    const std::vector<ScrewTiltResult> screws = {
        screw(0, 0, 0.0f),
        screw(200, 0, 0.2f),
        screw(100, 200, 0.4f),
    };
    const ScrewTiltSurface s = fit_screw_tilt_surface(screws, 0.0);
    REQUIRE(s.valid);
    CHECK(s.z_at(0, 0) == Catch::Approx(0.0).margin(1e-6));
    CHECK(s.z_at(1, 0) == Catch::Approx(0.2).margin(1e-6));
    CHECK(s.z_at(0.5, 1) == Catch::Approx(0.4).margin(1e-6));
    CHECK(s.coef[3] == 0.0);
}
