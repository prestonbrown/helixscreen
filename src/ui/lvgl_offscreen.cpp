// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "lvgl_offscreen.h"

// The C++ header declares helix_lvgl_thread_check with C linkage; included
// first, it gives the plain C declaration in the LVGL header that linkage too,
// so this file calls the same symbol the LVGL entry points do. The order matters.
// clang-format off
#include "system/lvgl_thread_check.h"
#include "lvgl/src/misc/lv_helix_thread_check.h"
// clang-format on

namespace helix::ui {

void drain_layer(lv_layer_t* layer, lv_display_t* display) {
    layer->all_tasks_added = true;
    while (layer->draw_task_head) {
        lv_draw_dispatch_wait_for_request();
        if (!lv_draw_dispatch_layer(display, layer)) {
            lv_draw_wait_for_finish();
            lv_draw_dispatch_request();
        }
    }
    // A GPU draw unit (NanoVG) reads its result back into the layer's buffer on this event, as
    // lv_canvas_finish_layer() and lv_snapshot do; without it the buffer stays as it was cleared.
    lv_draw_unit_send_event(nullptr, LV_EVENT_SCREEN_LOAD_START, layer);
}

void paint_offscreen(lv_draw_buf_t* buf, const OffscreenPaint& paint) {
    LV_HELIX_ASSERT_LVGL_THREAD();
    lv_layer_t layer;
    lv_layer_init(&layer);
    const lv_area_t area = {0, 0, (int32_t)buf->header.w - 1, (int32_t)buf->header.h - 1};
    layer.draw_buf = buf;
    layer.display = lv_display_get_default();
    layer.color_format = LV_COLOR_FORMAT_ARGB8888;
    layer.buf_area = area;
    layer._clip_area = area;
    layer.phy_clip_area = area;
    lv_draw_unit_send_event(nullptr, LV_EVENT_CHILD_CREATED, &layer);
    paint(&layer, area);
    if (layer.draw_task_head)
        drain_layer(&layer, layer.display);
    lv_draw_unit_send_event(nullptr, LV_EVENT_CHILD_DELETED, &layer);
}

} // namespace helix::ui
