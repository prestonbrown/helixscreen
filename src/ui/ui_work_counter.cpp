// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_work_counter.h"

#include "lvgl.h"
#include "lvgl/src/display/lv_display_private.h" // screens[]: no public screen iterator

namespace helix::ui {

namespace {

UiWorkSample g_totals;
bool g_in_refresh = false;

// A layout pass inside a refresh is the frame's own; one outside it was forced by code
// that asked for a size before the frame.
void on_display_event(lv_event_t* e) {
    switch (lv_event_get_code(e)) {
    case LV_EVENT_REFR_START:
        ++g_totals.refreshes;
        g_in_refresh = true;
        break;
    case LV_EVENT_REFR_READY:
        g_in_refresh = false;
        break;
    case LV_EVENT_UPDATE_LAYOUT_COMPLETED:
        if (!g_in_refresh) {
            ++g_totals.forced_layouts;
        }
        break;
    default:
        break;
    }
}

// Re-hooked on every sample so a display created since the last one is the one watched,
// and the hook never stacks.
void watch(lv_display_t* display) {
    if (!display) {
        return;
    }
    lv_display_remove_event_cb_with_user_data(display, on_display_event, nullptr);
    lv_display_add_event_cb(display, on_display_event, LV_EVENT_REFR_START, nullptr);
    lv_display_add_event_cb(display, on_display_event, LV_EVENT_REFR_READY, nullptr);
    lv_display_add_event_cb(display, on_display_event, LV_EVENT_UPDATE_LAYOUT_COMPLETED, nullptr);
}

uint32_t count_tree(lv_obj_t* obj) {
    if (!obj) {
        return 0;
    }
    uint32_t n = 1;
    const uint32_t children = lv_obj_get_child_count(obj);
    for (uint32_t i = 0; i < children; ++i) {
        n += count_tree(lv_obj_get_child(obj, static_cast<int32_t>(i)));
    }
    return n;
}

uint32_t count_live(lv_display_t* display) {
    uint32_t n = 0;
    for (uint32_t i = 0; i < display->screen_cnt; ++i) {
        n += count_tree(display->screens[i]);
    }
    n += count_tree(lv_display_get_layer_bottom(display));
    n += count_tree(lv_display_get_layer_top(display));
    n += count_tree(lv_display_get_layer_sys(display));
    return n;
}

uint32_t grew(uint32_t from, uint32_t to) {
    return to > from ? to - from : 0;
}

} // namespace

UiWork ui_work_between(const UiWorkSample& from, const UiWorkSample& to) {
    UiWork w;
    w.widgets_created = grew(from.widgets_created, to.widgets_created);
    w.forced_layouts = grew(from.forced_layouts, to.forced_layouts);
    w.sync_refreshes = grew(from.refreshes, to.refreshes);
    // Whatever was created and is not part of the growth in live widgets was deleted.
    const int64_t net = static_cast<int64_t>(to.live_widgets) - from.live_widgets;
    const int64_t deleted = static_cast<int64_t>(w.widgets_created) - net;
    w.widgets_deleted = deleted > 0 ? static_cast<uint32_t>(deleted) : 0;
    return w;
}

void note_widget_created() {
    ++g_totals.widgets_created;
}

UiWorkSample sample_ui_work_counters() {
    watch(lv_display_get_default());
    UiWorkSample s = g_totals;
    s.live_widgets = 0;
    return s;
}

UiWorkSample sample_ui_work(lv_display_t* display) {
    watch(display);
    UiWorkSample s = g_totals;
    s.live_widgets = display ? count_live(display) : 0;
    return s;
}

} // namespace helix::ui
