// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
// When a layer derived from commanded Z may be shown, and which layer each fabricated tier
// lands on. A 0.4mm Z-hop over 0.13mm layers reads three layers high for under a second.

#include "height_layer_dwell.h"
#include "layer_estimate.h"

#include "../catch_amalgamated.hpp"

using helix::decide_height_layer;
using helix::HeightLayerDecision;
using helix::HeightLayerPending;
using helix::kHeightLayerDwellSeconds;
using helix::layer_from_progress;
using helix::layer_from_z;

TEST_CASE("Height layer dwell: a layer shows once Z holds it, a shorter Z-hop never does",
          "[layer_tracking][zhop]") {
    const struct {
        const char* name;
        bool first;
        int shown, derived;
        double now;
        int show, pending;
        double since; // of the pending layer, when there is one
    } walk[] = {
        {"the first derived layer shows at once", true, 0, 38, 100.0, 38, 0, 0},
        {"hop up is only a candidate", false, 38, 41, 100.0, 38, 41, 100.0},
        {"still up short of the dwell", false, 38, 41, 100.0 + kHeightLayerDwellSeconds - 0.1, 38,
         41, 100.0},
        {"back down drops the candidate", false, 38, 38, 101.6, 38, 0, 0},
        {"the next hop starts its own dwell", false, 38, 41, 103.0, 38, 41, 103.0},
        {"a real layer change", false, 38, 39, 200.0, 38, 39, 200.0},
        {"held for the dwell", false, 38, 39, 200.0 + kHeightLayerDwellSeconds, 39, 0, 0},
    };
    HeightLayerPending pending;
    for (const auto& step : walk) {
        INFO(step.name);
        const HeightLayerDecision d =
            decide_height_layer(step.first, step.shown, step.derived, pending, step.now);
        CHECK(d.show == step.show);
        CHECK(d.pending.layer == step.pending);
        if (step.pending != 0) {
            CHECK(d.pending.since_s == step.since);
        }
        pending = d.pending;
    }
}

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

TEST_CASE("Layer estimate: both fabricated tiers round, then clamp to 1..total",
          "[layer_tracking][estimation]") {
    CHECK(layer_from_progress(50, 320) == 160);
    CHECK(layer_from_progress(99, 320) == 317); // 316.8 rounds up
    CHECK(layer_from_progress(1, 20) == 1);     // 0.2 rounds to 0, held at 1
    CHECK(layer_from_progress(120, 75) == 75);  // past the end stays on the last layer

    // 0.2mm first layer, 0.2mm layers: Z 1.0 is the fifth layer.
    CHECK(layer_from_z(1.0, 0.2, 0.2, 75) == 5);
    CHECK(layer_from_z(1.09, 0.2, 0.2, 75) == 5); // float noise inside half a layer
    CHECK(layer_from_z(0.0, 0.2, 0.2, 75) == 1);  // below the first layer
    CHECK(layer_from_z(40.0, 0.2, 0.2, 75) == 75);
}
