// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "gcode_gles_renderer.h"

#include <utility>

namespace helix {
namespace gcode {

/// What the 3D renderer holds that a test without a GL context can still read.
class GCodeGLESRendererTestAccess {
  public:
    /// Stand in for a GPU that came up. Tests have none, and a viewer builds no mesh without.
    static void mark_gl_ready(GCodeGLESRenderer& renderer) {
        renderer.gl_initialized_ = true;
    }

    /// Stand in for a finished VBO upload. With no GL context no upload ever
    /// completes, so a test marks the geometry uploaded and then watches whether
    /// anything clears the flag, which is what forces a re-upload.
    static void mark_uploaded(GCodeGLESRenderer& renderer) {
        renderer.geometry_uploaded_ = true;
    }

    static bool is_uploaded(const GCodeGLESRenderer& renderer) {
        return renderer.geometry_uploaded_;
    }

    /// Whether the next frame colors the model from its per-vertex palette
    /// rather than one filament color.
    static bool draws_vertex_colors(const GCodeGLESRenderer& renderer) {
        return renderer.draws_vertex_colors(renderer.geometry_.get());
    }

    static const SelectionState& selection(const GCodeGLESRenderer& renderer) {
        return renderer.selection_;
    }

    /// What a finished frame leaves behind, minus the GL: setup_frame() records
    /// the camera's MVP and the blit latches it as the image on screen.
    static void show_frame(GCodeGLESRenderer& renderer, const GCodeCamera& camera, int width,
                           int height) {
        start_frame(renderer, camera);
        renderer.latch_shown_image(renderer.frame_mvp_, width, height);
    }

    /// Hand the renderer a frame as if the worker had finished it, the way
    /// the frame-ready hop does.
    static void install(GCodeGLESRenderer& renderer, const RenderFrame& frame) {
        renderer.install_frame(frame);
    }

    /// The scene generation a frame drawn now would carry.
    static uint64_t scene_generation(const GCodeGLESRenderer& renderer) {
        return renderer.scene_gen_.load();
    }

    /// The viewport the next frame's FBO is sized from, width then height.
    static std::pair<int, int> viewport(const GCodeGLESRenderer& renderer) {
        return {renderer.viewport_width_, renderer.viewport_height_};
    }

    /// A frame begun (setup_frame ran) but not finished: refinement in progress.
    static void start_frame(GCodeGLESRenderer& renderer, const GCodeCamera& camera) {
        renderer.frame_mvp_ = renderer.build_mvp(camera);
    }
};

} // namespace gcode
} // namespace helix
