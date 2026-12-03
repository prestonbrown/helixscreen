// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "core/update_queue.h"
#include "lvgl/lvgl.h"

namespace helix::test {

namespace detail {
inline int& invalidation_count() {
    static int count = 0;
    return count;
}
inline void count_invalidation(lv_event_t* /*e*/) {
    ++invalidation_count();
}
} // namespace detail

/// Repaint requests @p fn causes on @p obj's display, counted through the next refresh
/// (labels repaint from the layout pass), after a refresh has drawn everything queued
/// before it.
template <typename Fn> int invalidations_during(lv_obj_t* obj, Fn&& fn) {
    helix::ui::UpdateQueue::instance().drain_until_empty();
    lv_refr_now(nullptr);
    lv_display_t* disp = lv_obj_get_display(obj);
    detail::invalidation_count() = 0;
    // A partial-mode display reports each area; a full-mode one asks for a refresh.
    lv_display_add_event_cb(disp, detail::count_invalidation, LV_EVENT_INVALIDATE_AREA, nullptr);
    lv_display_add_event_cb(disp, detail::count_invalidation, LV_EVENT_REFR_REQUEST, nullptr);
    fn();
    helix::ui::UpdateQueue::instance().drain_until_empty();
    lv_refr_now(nullptr);
    lv_display_remove_event_cb_with_user_data(disp, detail::count_invalidation, nullptr);
    lv_display_remove_event_cb_with_user_data(disp, detail::count_invalidation, nullptr);
    return detail::invalidation_count();
}

} // namespace helix::test
