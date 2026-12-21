// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_gcode_ssao_policy.cpp
 * @brief Tests for the viewer's enhanced-shading (SSAO) and antialiasing decisions.
 *
 * These call the REAL helix::gcode_viewer::decide_ssao_enabled() and
 * decide_antialias_enabled() used by the viewer constructor.
 */

#include "gcode_ssao_policy.h"

#include "../catch_amalgamated.hpp"

using helix::gcode_viewer::decide_antialias_enabled;
using helix::gcode_viewer::decide_ssao_enabled;
using helix::gcode_viewer::SsaoReason;

TEST_CASE("SSAO: on by default", "[gcode_viewer][ssao]") {
    auto d = decide_ssao_enabled(/*env*/ nullptr);
    CHECK(d.enabled);
    CHECK(d.reason == SsaoReason::DefaultOn);
}

TEST_CASE("antialiasing is on by default", "[gcode_viewer][ssao]") {
    // Constrained devices included: their small previews put extrusions near one
    // pixel wide, where aliased strokes turn a solid fill into a dotted moire.
    CHECK(decide_antialias_enabled(/*env*/ nullptr));
}

TEST_CASE("SSAO: HELIX_SSAO=1 reports the override", "[gcode_viewer][ssao]") {
    // Same result as the default, but the reason must report the override so
    // the startup log says why.
    auto d = decide_ssao_enabled("1");
    CHECK(d.enabled);
    CHECK(d.reason == SsaoReason::EnvForcedOn);
}

TEST_CASE("SSAO: HELIX_SSAO=0 forces it off", "[gcode_viewer][ssao]") {
    auto d = decide_ssao_enabled("0");
    CHECK_FALSE(d.enabled);
    CHECK(d.reason == SsaoReason::EnvForcedOff);
}

TEST_CASE("SSAO: unrecognized env values fall through to the default", "[gcode_viewer][ssao]") {
    // Only the exact strings "0" and "1" are honored: anything else (including
    // empty, "true", "yes") leaves both halves at their default.
    for (const char* v : {"", "true", "yes", "on", "2", "01", "00"}) {
        CAPTURE(v);
        auto d = decide_ssao_enabled(v);
        CHECK(d.enabled);
        CHECK(d.reason == SsaoReason::DefaultOn);
        CHECK(decide_antialias_enabled(v));
    }
}

TEST_CASE("antialiasing follows HELIX_SSAO=0 off", "[gcode_viewer][ssao]") {
    // The override means ALL of enhanced shading, so comparisons stay honest.
    CHECK_FALSE(decide_antialias_enabled("0"));
    CHECK(decide_antialias_enabled("1"));
}
