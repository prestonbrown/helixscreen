// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "active_print_render.h"

#include "ui_gcode_viewer.h"

#include "app_globals.h"
#include "core/observer_factory.h"
#include "core/static_subject_registry.h"
#include "print_lifecycle_state.h"
#include "printer_print_state.h"
#include "printer_state.h"

#include <spdlog/spdlog.h>

#include <algorithm>

namespace helix::ui {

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
    subjects_.deinit_all();
    subjects_initialized_ = false;
    source_ = nullptr;
    last_bump_ms_ = 0;
    last_frame_version_ = 0;
    last_frame_2d_ = true;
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
        decide_render_ready(viewer != nullptr, viewer && gcode_viewer_shares_frames(viewer),
                            viewer && gcode_viewer_has_content(viewer),
                            viewer && gcode_viewer_has_first_frame(viewer), job);

    if ((lv_subject_get_int(ready_.get()) != 0) != ready) {
        spdlog::debug("[ActivePrintRender] render {}", ready ? "ready" : "not ready");
        lv_subject_set_int(ready_.get(), ready ? 1 : 0);
    }
    if (!ready) {
        return;
    }

    // Each renderer counts its own frames, so the version names a picture
    // only together with the renderer it came from.
    const bool is_2d = gcode_viewer_is_using_2d_mode(viewer);
    const uint32_t frame = gcode_viewer_frame_version(viewer);
    const bool changed = frame != last_frame_version_ || is_2d != last_frame_2d_;
    const uint32_t now = lv_tick_get();
    if (should_bump_tile(now, last_bump_ms_, changed, kTileBumpMinMs)) {
        last_bump_ms_ = now;
        last_frame_version_ = frame;
        last_frame_2d_ = is_2d;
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

bool ActivePrintRender::draw(lv_layer_t* layer, const lv_area_t& dest) const {
    lv_obj_t* viewer = source_.get();
    if (!viewer || !layer) {
        return false;
    }
    return gcode_viewer_draw_frame(viewer, layer, dest);
}

} // namespace helix::ui
