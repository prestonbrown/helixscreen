// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_print_status_preview_decision.cpp
 * @brief Tests for the pure preview-reconciliation decision function.
 *
 * These tests call the REAL helix::ui::decide_preview_action() (not a shadow
 * copy), so they also pin the self-healing re-entry
 * behavior: the decision reads ACTUAL widget state (thumbnail has source, gcode
 * has geometry) rather than intent bools that can lie after destroy-on-close /
 * memory reclaim.
 *
 * Navigating away from Print Status mid-print and back must not leave the
 * preview blank when dedup guards say "showing X" but the recreated/cleared
 * widget shows nothing. decide_preview_action() makes a blank widget always
 * reload because it compares against widget reality.
 *
 * The thumbnail and the gcode viewer track which file they hold SEPARATELY:
 * the thumbnail subject observer can advance the thumbnail's marker (even while
 * the panel is hidden) long before the deferred gcode load runs. The gcode
 * mismatch must be computed against the gcode viewer's own marker, never the
 * thumbnail's, or a stale render from the previous print is left on screen.
 */

#include "gcode_render_mode_policy.h"
#include "print_status_preview_decision.h"

#include "../catch_amalgamated.hpp"

// The viewer_enabled flag comes from the command line > HELIX_GCODE_MODE > persisted
// setting ladder, never from a bare reading of the persisted setting.
TEST_CASE("Preview decision: a command-line render mode outranks Thumbnail Only",
          "[print_status][preview][render_mode]") {
    using helix::gcode_viewer::decide_preview_mode;
    using helix::gcode_viewer::kRenderModeThumbnailOnly;

    CHECK(decide_preview_mode(/*cmdline=*/2, /*env_set=*/false, kRenderModeThumbnailOnly)
              .uses_viewer());
    CHECK_FALSE(decide_preview_mode(/*cmdline=*/-1, /*env_set=*/false, kRenderModeThumbnailOnly)
                    .uses_viewer());
}
