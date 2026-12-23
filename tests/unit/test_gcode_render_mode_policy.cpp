// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_gcode_render_mode_policy.cpp
 * @brief HELIX_GCODE_MODE handling and the preview mode ladder.
 *
 * have_3d_renderer is an #ifdef in the viewer; passing it in covers both builds.
 */

#include "gcode_render_mode_policy.h"

#include "../catch_amalgamated.hpp"

using helix::GcodeViewerRenderMode;

using helix::gcode_viewer::decide_render_mode;

using helix::gcode_viewer::RenderModeReason;

TEST_CASE("Render mode from HELIX_GCODE_MODE", "[gcode_viewer][render_mode]") {
    // Only an unset variable reaches Auto. Matching is case-sensitive, and a typo (or an
    // empty value) lands on 2D rather than hiding behind Auto. A 2D-only build cannot
    // honor 3D.
    struct Row {
        const char* env;
        bool have_3d;
        GcodeViewerRenderMode mode;
        RenderModeReason reason;
    };
    using M = GcodeViewerRenderMode;
    using R = RenderModeReason;
    const Row rows[] = {
        {nullptr, true, M::Auto, R::DefaultAuto},
        {nullptr, false, M::Auto, R::DefaultAuto},
        {"3D", true, M::Render3D, R::EnvForced3D},
        {"3D", false, M::Layer2D, R::Env3DUnavailable},
        {"2D", true, M::Layer2D, R::EnvForced2D},
        {"2D", false, M::Layer2D, R::EnvForced2D},
        {"", true, M::Layer2D, R::EnvUnrecognized},
        {"3d", true, M::Layer2D, R::EnvUnrecognized},
        {"2d", true, M::Layer2D, R::EnvUnrecognized},
        {"auto", true, M::Layer2D, R::EnvUnrecognized},
        {"Auto", false, M::Layer2D, R::EnvUnrecognized},
        {"gles", false, M::Layer2D, R::EnvUnrecognized},
        {"true", false, M::Layer2D, R::EnvUnrecognized},
        {"1", false, M::Layer2D, R::EnvUnrecognized},
    };
    for (const auto& r : rows) {
        CAPTURE((r.env ? r.env : "(unset)"), r.have_3d);
        const auto d = decide_render_mode(r.env, r.have_3d);
        CHECK(d.mode == r.mode);
        CHECK(d.reason == r.reason);
    }
}
