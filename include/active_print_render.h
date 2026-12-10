// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file active_print_render.h
 * @brief The running print's live render, for surfaces other than Print Status.
 *
 * The Print Status overlay's G-code viewer keeps the one render of the running
 * print: one download, one parse, one renderer, one set of pixel buffers. This
 * names that viewer and tells other surfaces (the home Print Status tile)
 * whether its frame (2D, or 3D from the GLES renderer) is ready, and draws the
 * frame, cropped to the model, into their own area at draw time. It holds no
 * buffer and no renderer pointer across frames.
 *
 * Subjects:
 * - print_render_ready (int, XML): 1 while a frame of the running print is
 *   ready to show.
 * - print_render_version (int, internal): moves when a shown frame should be
 *   redrawn; at most once per kTileBumpMinMs.
 * - views (int, internal): live print_render_view count.
 *
 * @threading Main thread only.
 */

#pragma once

#include "ui_widget_ref.h"

#include "core/observer_guard.h"
#include "core/subject.h"
#include "lvgl.h"
#include "subject_managed_panel.h"

#include <cstdint>

namespace helix::ui {

/// Is there a frame of the running print worth showing instead of the thumbnail?
///
/// @param source        a viewer is named
/// @param shares_frames its frames can be shown elsewhere (gcode_viewer_shares_frames)
/// @param content       it holds a loaded file
/// @param first_output  its renderer has drawable content
/// @param job           a job holds the machine
constexpr bool decide_render_ready(bool source, bool shares_frames, bool content, bool first_output,
                                   bool job) {
    return source && shares_frames && content && first_output && job;
}

/// May a hidden viewer render for the tile? A 3D render held for the whole
/// print keeps its VBOs and readback resident, which a constrained device
/// cannot spare; 2D is always allowed.
///
/// @param is_2d       the viewer renders in 2D
/// @param constrained MemoryInfo::is_constrained_device()
constexpr bool hidden_render_allowed(bool is_2d, bool constrained) {
    return is_2d || !constrained;
}

/// Should a shown frame be redrawn now? Only when the picture changed, and no
/// sooner than @p min_ms after the last redraw.
///
/// @param now     current tick (ms)
/// @param last    tick of the last redraw
/// @param changed the frame differs from the one last redrawn
/// @param min_ms  shortest gap between redraws
constexpr bool should_bump_tile(uint32_t now, uint32_t last, bool changed, uint32_t min_ms) {
    return changed && (now - last) >= min_ms;
}

class ActivePrintRender {
  public:
    /// Shortest gap between two redraws of a surface showing the render.
    static constexpr uint32_t kTileBumpMinMs = 2000;

    static ActivePrintRender& instance();

    ActivePrintRender(const ActivePrintRender&) = delete;
    ActivePrintRender& operator=(const ActivePrintRender&) = delete;

    /// Register print_render_ready with XML and create print_render_version.
    /// Self-registers deinit_subjects() with StaticSubjectRegistry.
    void init_subjects();
    void deinit_subjects();

    /// Name the viewer whose 2D render is shared, or nullptr; then refresh().
    void set_source(lv_obj_t* viewer);

    /// Re-derive print_render_ready from the source and the job, and move
    /// print_render_version when the frame changed (throttled).
    void refresh();

    /// Draw the source's frame (2D or 3D), cropped to the model and
    /// contain-fit, into @p dest. Resolves the viewer and its renderer at the call.
    /// @return false when there is nothing to draw (the caller shows nothing).
    bool draw(lv_layer_t* layer, const lv_area_t& dest) const;

    /// A print_render_view was created or deleted. Nothing renders while
    /// hidden unless a view exists to show it.
    void add_view();
    void remove_view();
    int view_count() const {
        return view_count_;
    }
    /// Moves with view_count(); for observers that start or stop the work.
    lv_subject_t* views_subject() {
        return views_.get();
    }

    lv_subject_t* ready_subject() {
        return ready_.get();
    }
    lv_subject_t* version_subject() {
        return version_.get();
    }
    /// Death signal for both subjects, for observe<>().
    SubjectLifetime subjects_lifetime() const {
        return subjects_.get_subjects_lifetime();
    }
    bool subjects_initialized() const {
        return subjects_initialized_;
    }

  private:
    ActivePrintRender() = default;
    ~ActivePrintRender() = default;

    SubjectManager subjects_;
    helix::Subject ready_{};
    helix::Subject version_{};
    helix::Subject views_{};
    /// Live print_render_view instances; counted with or without subjects.
    int view_count_ = 0;
    bool subjects_initialized_ = false;

    ObserverGuard lifecycle_observer_;
    WidgetRef source_;
    uint32_t last_bump_ms_ = 0;
    uint32_t last_frame_version_ = 0;
    /// The renderer last_frame_version_ came from: a mode flip is a new picture.
    bool last_frame_2d_ = true;
};

} // namespace helix::ui
