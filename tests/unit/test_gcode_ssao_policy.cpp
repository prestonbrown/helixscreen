// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_gcode_ssao_policy.cpp
 * @brief The viewer's enhanced-shading (SSAO) and antialiasing decisions.
 */

#include "gcode_ssao_policy.h"

#include "../catch_amalgamated.hpp"

using helix::gcode_viewer::decide_antialias_enabled;
using helix::gcode_viewer::decide_ssao_enabled;
using helix::gcode_viewer::SsaoReason;

TEST_CASE("HELIX_SSAO turns enhanced shading and antialiasing off with an exact 0",
          "[gcode_viewer][ssao]") {
    // Both are on by default, constrained devices included: on small previews aliased
    // strokes turn a solid fill into a dotted moire. Only "0" and "1" are honored.
    struct Row {
        const char* env;
        bool on;
        SsaoReason reason;
    };
    const Row rows[] = {
        {nullptr, true, SsaoReason::DefaultOn}, {"1", true, SsaoReason::EnvForcedOn},
        {"0", false, SsaoReason::EnvForcedOff}, {"", true, SsaoReason::DefaultOn},
        {"true", true, SsaoReason::DefaultOn},  {"yes", true, SsaoReason::DefaultOn},
        {"on", true, SsaoReason::DefaultOn},    {"2", true, SsaoReason::DefaultOn},
        {"01", true, SsaoReason::DefaultOn},    {"00", true, SsaoReason::DefaultOn},
    };
    for (const auto& r : rows) {
        CAPTURE((r.env ? r.env : "(unset)"));
        const auto d = decide_ssao_enabled(r.env);
        CHECK(d.enabled == r.on);
        CHECK(d.reason == r.reason);
        CHECK(decide_antialias_enabled(r.env) == r.on);
    }
}
