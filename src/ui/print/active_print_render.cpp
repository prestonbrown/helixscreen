// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "active_print_render.h"

#include "ui_gcode_viewer.h"
#include "ui_gradient_canvas.h"

#include "app_globals.h"
#include "core/observer_factory.h"
#include "core/static_subject_registry.h"
#include "lv_draw_buf_guard.h"
#include "lvgl/src/misc/lv_area_private.h" // lv_area_intersect
#include "print_lifecycle_state.h"
#include "printer_print_state.h"
#include "printer_state.h"
#include "theme_manager.h"

#include <spdlog/spdlog.h>

#include <algorithm>

namespace helix::ui {

namespace {
/// Largest backdrop buffer side; a larger view scales it up, which a smooth
/// gradient shows no sign of.
constexpr int32_t kBackdropMaxDim = 512;
} // namespace

ActivePrintRender& ActivePrintRender::instance() {
    static ActivePrintRender instance;
    return instance;
}

void ActivePrintRender::init_subjects() {
    if (subjects_initialized_) {
        return;
    }
    UI_MANAGED_SUBJECT_INT(ready_, 0, "print_render_ready", subjects_);
    version_.init_int(0);
    subjects_.register_subject(version_.get());
    views_.init_int(view_count_);
    subjects_.register_subject(views_.get());
    subjects_initialized_ = true;
    StaticSubjectRegistry::instance().register_deinit(
        "ActivePrintRender", []() { ActivePrintRender::instance().deinit_subjects(); });
    // A job ending takes the render down even when nothing else asks again.
    auto& print_state = get_printer_state().print_state();
    lifecycle_observer_ = observe<int>(
        print_state.get_print_lifecycle_subject(), this,
        [](ActivePrintRender* self, int) { self->refresh(); },
        print_state.get_static_subjects_lifetime());
    refresh();
}

void ActivePrintRender::deinit_subjects() {
    if (!subjects_initialized_) {
        return;
    }
    lifecycle_observer_.reset();
    release_backdrop();
    subjects_.deinit_all();
    subjects_initialized_ = false;
    source_ = nullptr;
    last_bump_ms_ = 0;
    last_frame_version_ = 0;
}

void ActivePrintRender::set_source(lv_obj_t* viewer) {
    if (source_.get() != viewer) {
        source_ = viewer;
        last_frame_version_ = 0;
    }
    refresh();
}

void ActivePrintRender::refresh() {
    if (!subjects_initialized_ || !ready_.is_live()) {
        return;
    }
    lv_obj_t* viewer = source_.get();
    const bool job = job_holds_machine(get_printer_state().print_state().get_print_lifecycle());
    const bool ready =
        decide_render_ready(viewer != nullptr, viewer && gcode_viewer_is_using_2d_mode(viewer),
                            viewer && gcode_viewer_has_content(viewer),
                            viewer && gcode_viewer_2d_has_first_output(viewer), job);

    if ((lv_subject_get_int(ready_.get()) != 0) != ready) {
        spdlog::debug("[ActivePrintRender] render {}", ready ? "ready" : "not ready");
        lv_subject_set_int(ready_.get(), ready ? 1 : 0);
    }
    if (!ready) {
        release_backdrop();
        return;
    }

    const uint32_t frame = gcode_viewer_2d_frame_version(viewer);
    const uint32_t now = lv_tick_get();
    if (should_bump_tile(now, last_bump_ms_, frame != last_frame_version_, kTileBumpMinMs)) {
        last_bump_ms_ = now;
        last_frame_version_ = frame;
        lv_subject_set_int(version_.get(), lv_subject_get_int(version_.get()) + 1);
    }
}

void ActivePrintRender::add_view() {
    ++view_count_;
    if (subjects_initialized_ && views_.is_live()) {
        lv_subject_set_int(views_.get(), view_count_);
    }
}

void ActivePrintRender::remove_view() {
    view_count_ = std::max(0, view_count_ - 1);
    if (subjects_initialized_ && views_.is_live()) {
        lv_subject_set_int(views_.get(), view_count_);
    }
}

bool ActivePrintRender::draw(lv_layer_t* layer, const lv_area_t& view, const lv_area_t& frame) {
    if (!layer || !ready_.is_live() || lv_subject_get_int(ready_.get()) == 0) {
        return false;
    }
    draw_backdrop(layer, view);
    lv_obj_t* viewer = source_.get();
    return viewer && gcode_viewer_draw_2d_frame(viewer, layer, frame);
}

void ActivePrintRender::draw_backdrop(lv_layer_t* layer, const lv_area_t& area) {
    const int32_t area_w = lv_area_get_width(&area);
    const int32_t area_h = lv_area_get_height(&area);
    if (area_w <= 0 || area_h <= 0) {
        return;
    }
    const int32_t w = std::min(area_w, kBackdropMaxDim);
    const int32_t h = std::min(area_h, kBackdropMaxDim);
    const bool dark = theme_manager_is_dark_mode();
    const GradientEnds ends = gradient_canvas_theme_ends(dark);
    if (!backdrop_ || static_cast<int32_t>(backdrop_->header.w) != w ||
        static_cast<int32_t>(backdrop_->header.h) != h ||
        !lv_color_eq(ends.start, backdrop_start_) || !lv_color_eq(ends.end, backdrop_end_)) {
        release_backdrop();
        backdrop_ = ui_gradient_canvas_create_buf(w, h, dark, 0);
        if (!backdrop_) {
            return;
        }
        backdrop_start_ = ends.start;
        backdrop_end_ = ends.end;
    }

    // Cover: a buffer capped below the view's size scales up to fill it.
    const int32_t scale = std::max(area_w * LV_SCALE_NONE / w, area_h * LV_SCALE_NONE / h);
    lv_area_t clip;
    if (!lv_area_intersect(&clip, &layer->_clip_area, &area)) {
        return;
    }
    const lv_area_t saved_clip = layer->_clip_area;
    layer->_clip_area = clip;
    lv_draw_image_dsc_t dsc;
    lv_draw_image_dsc_init(&dsc);
    dsc.src = backdrop_;
    dsc.scale_x = scale;
    dsc.scale_y = scale;
    dsc.pivot.x = 0;
    dsc.pivot.y = 0;
    const lv_area_t coords = {area.x1, area.y1, area.x1 + w - 1, area.y1 + h - 1};
    lv_draw_image(layer, &dsc, &coords);
    layer->_clip_area = saved_clip;
}

void ActivePrintRender::release_backdrop() {
    if (backdrop_) {
        helix::safe_draw_buf_destroy(backdrop_, "print_render_bg");
    }
}

} // namespace helix::ui
