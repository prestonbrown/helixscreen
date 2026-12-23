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

#include <string>

#include "../catch_amalgamated.hpp"

using helix::ui::decide_preview_action;
using helix::ui::PreviewAction;

TEST_CASE("Preview decision: what loads and what is cleared", "[print_status][preview]") {
    struct Row {
        const char* name;
        const char* thumb_file;
        const char* gcode_file;
        const char* desired;
        bool thumb_src, gcode_content, want_viewer, viewer_enabled;
        bool load_thumbnail, load_gcode, clear_gcode;
    };
    // clang-format off
    const Row rows[] = {
        {"fresh open", "", "", "benchy.gcode", false, false, true, true, true, true, false},
        {"re-entry, all valid", "benchy.gcode", "benchy.gcode", "benchy.gcode", true, true, true, true, false, false, false},
        {"blank thumbnail, same file", "benchy.gcode", "benchy.gcode", "benchy.gcode", false, true, true, true, true, false, false},
        {"unloaded viewer, same file", "benchy.gcode", "benchy.gcode", "benchy.gcode", true, false, true, true, false, true, false},
        // The thumbnail marker advances while the panel is hidden; the viewer's own does not.
        {"thumbnail advanced, gcode stale", "tires.gcode", "tower.gcode", "tires.gcode", true, true, true, true, false, true, true},
        {"filename change", "old.gcode", "old.gcode", "new.gcode", true, true, true, true, true, true, true},
        {"viewer not wanted", "", "", "benchy.gcode", false, false, false, true, true, false, false},
        {"neither gate open", "", "", "new.gcode", false, false, false, false, true, false, false},
        {"Thumbnail Only", "", "", "benchy.gcode", false, false, true, false, true, false, false},
        {"Thumbnail Only clears another print's geometry", "old.gcode", "old.gcode", "new.gcode", true, true, true, false, true, false, true},
        {"clearing does not need the viewer wanted", "old.gcode", "old.gcode", "new.gcode", true, true, false, true, true, false, true},
        // desired == "" is the frozen final frame of a finished print.
        {"nothing to show, blank", "", "", "", false, false, true, true, false, false, false},
        {"finished-print freeze", "done.gcode", "done.gcode", "", true, true, true, true, false, false, false},
        {"finished-print freeze, Thumbnail Only", "done.gcode", "done.gcode", "", true, true, true, false, false, false, false},
        // Kalico's PRINT_PA_TOWER prints as "PA tower": there is no file to download.
        {"job with no file", "", "", "PA tower", false, false, true, true, true, false, false},
        {"a file with a space in its name", "", "", "PA tower v2.gcode", false, false, true, true, true, true, false},
        {"a .nc file", "", "", "router job.nc", false, false, true, true, true, true, false},
    };
    // clang-format on
    for (const auto& row : rows) {
        CAPTURE(row.name);
        const PreviewAction a =
            decide_preview_action(row.thumb_file, row.gcode_file, row.desired, row.thumb_src,
                                  row.gcode_content, row.want_viewer, row.viewer_enabled);
        CHECK(a.load_thumbnail == row.load_thumbnail);
        CHECK(a.load_gcode == row.load_gcode);
        CHECK(a.clear_gcode == row.clear_gcode);
    }
}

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

TEST_CASE("preview_viewer_hidden: which widget the preview shows while it builds",
          "[print_status][preview]") {
    using namespace helix::ui;
    struct Row {
        int mode;
        bool has_first_frame, hidden;
    };
    // A hidden 3D viewer would never upload its VBOs (that happens in the draw pass),
    // so it stays visible under the thumbnail until its first frame.
    const Row rows[] = {
        {kPreviewModeThumbnail, false, true}, {kPreviewModeThumbnail, true, true},
        {kPreviewMode2d, false, true},        {kPreviewMode2d, true, false},
        {kPreviewMode3d, false, false},       {kPreviewMode3d, true, false},
    };
    for (const auto& row : rows) {
        CAPTURE(row.mode, row.has_first_frame);
        CHECK(preview_viewer_hidden(row.mode, row.has_first_frame) == row.hidden);
    }
}

TEST_CASE("preview_build_size: a hidden viewer builds at its parent's size",
          "[print_status][preview]") {
    // A hidden widget is out of layout, so it measures zero however its width is declared.
    struct Row {
        int own_w, own_h, parent_w, parent_h, w, h;
    };
    const Row rows[] = {
        {0, 0, 368, 390, 368, 390},
        {320, 240, 368, 390, 320, 240},
        {0, 0, 0, 0, 0, 0},
        {0, 0, 368, 0, 0, 0}, // a half-measured parent is not a usable canvas
    };
    for (const auto& row : rows) {
        CAPTURE(row.own_w, row.own_h, row.parent_w, row.parent_h);
        const auto size =
            helix::ui::preview_build_size(row.own_w, row.own_h, row.parent_w, row.parent_h);
        CHECK(size.first == row.w);
        CHECK(size.second == row.h);
    }
}

TEST_CASE("print_status_destroy_on_close: only with no job, on a host that gives trees back",
          "[print_status][preview][destroy_on_close]") {
    struct Row {
        PrintState state;
        bool holds_machine;
    };
    const Row rows[] = {
        {PrintState::Idle, false},  {PrintState::Preparing, true}, {PrintState::Printing, true},
        {PrintState::Paused, true}, {PrintState::Complete, false}, {PrintState::Cancelled, false},
        {PrintState::Error, false},
    };
    for (const auto& row : rows) {
        CAPTURE(helix::print_state_name(row.state));
        CHECK(helix::ui::print_status_destroy_on_close(/*keep_trees*/ false, row.state) ==
              !row.holds_machine);
        CHECK_FALSE(helix::ui::print_status_destroy_on_close(/*keep_trees*/ true, row.state));
    }
}

TEST_CASE("print_status_recreation_warns: a lost preview warns, anything else is INFO",
          "[print_status][preview][destroy_on_close]") {
    using Cause = helix::ui::PrintStatusTreeDestroyCause;
    struct Row {
        PrintState created;
        bool recorded;
        Cause cause;
        PrintState destroyed;
        bool warns;
    };
    const auto close = Cause::OverlayClose;
    const auto reclaim = Cause::MemoryReclaim;
    const auto teardown = Cause::PanelRegistryTeardown;
    const Row rows[] = {
        {PrintState::Preparing, true, close, PrintState::Complete, true},
        {PrintState::Printing, true, close, PrintState::Complete, true},
        {PrintState::Paused, true, close, PrintState::Complete, true},
        {PrintState::Idle, true, reclaim, PrintState::Preparing, true},
        {PrintState::Idle, true, reclaim, PrintState::Printing, true},
        {PrintState::Idle, true, reclaim, PrintState::Paused, true},
        {PrintState::Idle, true, close, PrintState::Idle, false},
        {PrintState::Complete, true, close, PrintState::Complete, false},
        {PrintState::Cancelled, true, close, PrintState::Cancelled, false},
        {PrintState::Error, true, close, PrintState::Error, false},
        {PrintState::Idle, false, teardown, PrintState::Idle, true}, // nothing recorded
        {PrintState::Printing, true, teardown, PrintState::Printing, false},
    };
    for (const auto& row : rows) {
        CAPTURE(helix::print_state_name(row.created), row.recorded, static_cast<int>(row.cause),
                helix::print_state_name(row.destroyed));
        CHECK(helix::ui::print_status_recreation_warns(row.created, row.recorded, row.cause,
                                                       row.destroyed) == row.warns);
    }
}
