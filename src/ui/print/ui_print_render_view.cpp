// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_print_render_view.h"

#include "ui_gradient_canvas.h"

#include "active_print_render.h"
#include "core/observer_factory.h"
#include "core/update_queue.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "helix-xml/src/xml/lv_xml_parser.h"
#include "helix-xml/src/xml/lv_xml_widget.h"
#include "helix-xml/src/xml/parsers/lv_xml_obj_parser.h"
#include "lv_draw_buf_guard.h"
#include "lvgl/lvgl.h"
#include "lvgl/src/misc/lv_area_private.h" // lv_area_intersect
#include "theme_manager.h"

#include <spdlog/spdlog.h>

#include <algorithm>

namespace helix::ui {

namespace {

/// Largest backdrop buffer side; a larger view scales it up, which a smooth
/// gradient shows no sign of.
constexpr int32_t kBackdropMaxDim = 512;

uint32_t g_backdrop_builds = 0;

struct PrintRenderViewData {
    ObserverGuard version_observer;
    ObserverGuard ready_observer;
    ObserverGuard theme_observer;
    /// The preview gradient behind this view's frame. Built and freed only
    /// outside a draw; the draw reads it as it is.
    lv_draw_buf_t* backdrop = nullptr;
    lv_color_t backdrop_start{};
    lv_color_t backdrop_end{};
};

PrintRenderViewData* view_data(lv_obj_t* obj) {
    return static_cast<PrintRenderViewData*>(lv_obj_get_user_data(obj));
}

void release_backdrop(PrintRenderViewData& data) {
    if (data.backdrop) {
        helix::safe_draw_buf_destroy(data.backdrop, "print_render_bg");
    }
}

/// Bring the view's backdrop in line with its size, the theme and whether a
/// render is ready to show. Never called from a draw.
void sync_backdrop(lv_obj_t* obj) {
    PrintRenderViewData* data = view_data(obj);
    if (!data) {
        return;
    }
    lv_subject_t* ready = ActivePrintRender::instance().subjects_initialized()
                              ? ActivePrintRender::instance().ready_subject()
                              : nullptr;
    const int32_t w = std::min(lv_obj_get_width(obj), kBackdropMaxDim);
    const int32_t h = std::min(lv_obj_get_height(obj), kBackdropMaxDim);
    if (!ready || lv_subject_get_int(ready) == 0 || w <= 0 || h <= 0) {
        release_backdrop(*data);
        return;
    }
    const bool dark = theme_manager_is_dark_mode();
    const GradientEnds ends = gradient_canvas_theme_ends(dark);
    if (data->backdrop && static_cast<int32_t>(data->backdrop->header.w) == w &&
        static_cast<int32_t>(data->backdrop->header.h) == h &&
        lv_color_eq(ends.start, data->backdrop_start) &&
        lv_color_eq(ends.end, data->backdrop_end)) {
        return;
    }
    release_backdrop(*data);
    data->backdrop = ui_gradient_canvas_create_buf(w, h, dark, 0);
    if (!data->backdrop) {
        return;
    }
    ++g_backdrop_builds;
    data->backdrop_start = ends.start;
    data->backdrop_end = ends.end;
    lv_obj_invalidate(obj);
}

void draw_backdrop(lv_layer_t* layer, const lv_area_t& area, const lv_draw_buf_t* buf) {
    const int32_t area_w = lv_area_get_width(&area);
    const int32_t area_h = lv_area_get_height(&area);
    const int32_t w = static_cast<int32_t>(buf->header.w);
    const int32_t h = static_cast<int32_t>(buf->header.h);
    if (area_w <= 0 || area_h <= 0 || w <= 0 || h <= 0) {
        return;
    }
    lv_area_t clip;
    if (!lv_area_intersect(&clip, &layer->_clip_area, &area)) {
        return;
    }
    // Cover: a buffer smaller than the view scales up to fill it.
    const int32_t scale = std::max(area_w * LV_SCALE_NONE / w, area_h * LV_SCALE_NONE / h);
    const lv_area_t saved_clip = layer->_clip_area;
    layer->_clip_area = clip;
    lv_draw_image_dsc_t dsc;
    lv_draw_image_dsc_init(&dsc);
    dsc.src = buf;
    dsc.scale_x = scale;
    dsc.scale_y = scale;
    dsc.pivot.x = 0;
    dsc.pivot.y = 0;
    const lv_area_t coords = {area.x1, area.y1, area.x1 + w - 1, area.y1 + h - 1};
    lv_draw_image(layer, &dsc, &coords);
    layer->_clip_area = saved_clip;
}

void draw_cb(lv_event_t* e) {
    lv_obj_t* obj = lv_event_get_target_obj(e);
    lv_layer_t* layer = lv_event_get_layer(e);
    PrintRenderViewData* data = view_data(obj);
    if (!layer || !data) {
        return;
    }
    if (data->backdrop) {
        lv_area_t view;
        lv_obj_get_coords(obj, &view);
        draw_backdrop(layer, view, data->backdrop);
    }
    lv_area_t frame;
    lv_obj_get_content_coords(obj, &frame);
    ActivePrintRender::instance().draw(layer, frame);
}

void size_changed_cb(lv_event_t* e) {
    // Layout runs inside a refresh; the rebuild waits for the update queue.
    queue_widget_update(lv_event_get_target_obj(e), [](lv_obj_t* live) { sync_backdrop(live); });
}

void delete_cb(lv_event_t* e) {
    lv_obj_t* obj = lv_event_get_target_obj(e);
    ActivePrintRender::instance().remove_view();
    PrintRenderViewData* data = view_data(obj);
    if (data) {
        release_backdrop(*data);
    }
    delete data;
    lv_obj_set_user_data(obj, nullptr);
}

void* xml_create(lv_xml_parser_state_t* state, const char** /*attrs*/) {
    auto* parent = static_cast<lv_obj_t*>(lv_xml_state_get_parent(state));
    lv_obj_t* obj = lv_obj_create(parent);
    lv_obj_remove_style_all(obj);
    lv_obj_set_scrollable(obj, false);
    lv_obj_set_clickable(obj, false);
    auto* data = new PrintRenderViewData{};
    lv_obj_set_user_data(obj, data);

    // DECLARATIVE_OK: a custom widget's own draw, size and teardown hooks.
    lv_obj_add_event_cb(obj, draw_cb, LV_EVENT_DRAW_MAIN, nullptr);
    lv_obj_add_event_cb(obj, size_changed_cb, LV_EVENT_SIZE_CHANGED, nullptr);
    lv_obj_add_event_cb(obj, delete_cb, LV_EVENT_DELETE, nullptr);

    auto& render = ActivePrintRender::instance();
    render.add_view();
    if (render.subjects_initialized()) {
        // The frame is read at draw time, so a new frame only needs a redraw.
        data->version_observer = observe<int>(
            render.version_subject(), obj, [](lv_obj_t* self, int) { lv_obj_invalidate(self); },
            render.subjects_lifetime(), Dispatch::Immediate);
        data->ready_observer = observe<int>(
            render.ready_subject(), obj, [](lv_obj_t* self, int) { sync_backdrop(self); },
            render.subjects_lifetime());
    }
    if (lv_subject_t* theme = theme_manager_get_changed_subject()) {
        data->theme_observer = observe<int>(
            theme, obj, [](lv_obj_t* self, int) { sync_backdrop(self); }, subject_never_freed());
    }
    return obj;
}

void xml_apply(lv_xml_parser_state_t* state, const char** attrs) {
    lv_xml_obj_apply(state, attrs);
}

} // namespace

const lv_draw_buf_t* print_render_view_backdrop(lv_obj_t* view) {
    const PrintRenderViewData* data = view ? view_data(view) : nullptr;
    return data ? data->backdrop : nullptr;
}

uint32_t print_render_view_backdrop_builds() {
    return g_backdrop_builds;
}

void register_print_render_view_widget() {
    lv_xml_register_widget("print_render_view", xml_create, xml_apply);
    spdlog::trace("[PrintRenderView] Registered <print_render_view> widget");
}

} // namespace helix::ui
