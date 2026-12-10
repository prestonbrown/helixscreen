// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file active_print_render.h
 * @brief The running print's live 2D render, for surfaces other than Print Status.
 *
 * The Print Status overlay's G-code viewer keeps the one render of the running
 * print: one download, one parse, one renderer, one set of pixel buffers. This
 * names that viewer and tells other surfaces (the home Print Status tile)
 * whether its 2D frame is ready, and draws the frame into their own area at
 * draw time, over one shared gradient backdrop. It holds no renderer pointer
 * across frames; the backdrop buffer lives only while a frame is ready.
 *
 * Subjects:
 * - print_render_ready (int, XML): 1 while a 2D frame of the running print is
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

/// Is there a 2D frame of the running print worth showing instead of the thumbnail?
///
/// @param source       a viewer is named
/// @param is_2d        it renders in 2D
/// @param content      it holds a loaded file
/// @param first_output its renderer has drawable content
/// @param job          a job holds the machine
constexpr bool decide_render_ready(bool source, bool is_2d, bool content, bool first_output,
                                   bool job) {
    return source && is_2d && content && first_output && job;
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

    /// Draw the shared gradient backdrop over @p view and the source's 2D
    /// frame, contain-fit, into @p frame. Only while print_render_ready is
    /// set: the one backdrop buffer exists only then, and is rebuilt when the
    /// view's size or the theme changes.
    /// @return false when the frame was not drawn.
    bool draw(lv_layer_t* layer, const lv_area_t& view, const lv_area_t& frame);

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

    void draw_backdrop(lv_layer_t* layer, const lv_area_t& area);
    void release_backdrop();
    /// The preview gradient behind every view, built at the last view's size.
    lv_draw_buf_t* backdrop_ = nullptr;
    lv_color_t backdrop_start_{};
    lv_color_t backdrop_end_{};
};

} // namespace helix::ui
