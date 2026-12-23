// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
// When a layer derived from commanded Z may be shown, and which layer each fabricated tier
// lands on. A 0.4mm Z-hop over 0.13mm layers reads three layers high for under a second.

#include "height_layer_dwell.h"

#include "../catch_amalgamated.hpp"

using helix::decide_height_layer;
using helix::HeightLayerDecision;

using helix::kHeightLayerDwellSeconds;

TEST_CASE("Height layer dwell: a layer reached through a hop waits from where Z settled",
          "[layer_tracking][zhop]") {
    // Layer change with a hop: up to 41 at t=300, down onto 39 at t=300.8.
    HeightLayerDecision d = decide_height_layer(false, 38, 41, {}, 300.0);
    d = decide_height_layer(false, 38, 39, d.pending, 300.8);
    REQUIRE(d.show == 38);
    REQUIRE(d.pending.layer == 39);
    REQUIRE(d.pending.since_s == 300.8);

    // 1.5s after the hop began but not after Z settled on 39.
    d = decide_height_layer(false, 38, 39, d.pending, 301.6);
    REQUIRE(d.show == 38);

    d = decide_height_layer(false, 38, 39, d.pending, 300.8 + kHeightLayerDwellSeconds);
    REQUIRE(d.show == 39);
}
