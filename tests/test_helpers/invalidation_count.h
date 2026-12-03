// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "ui_update_queue.h"

#include "lvgl/lvgl.h"
#include "update_queue_test_access.h"

#include <cstdint>
#include <vector>

namespace helix::test {

/// Records every area invalidated on `disp`, for as long as it lives.
class InvalidatedAreas {
  public:
    explicit InvalidatedAreas(lv_display_t* disp) : disp_(disp) {
        lv_display_add_event_cb(disp_, on_invalidate, LV_EVENT_INVALIDATE_AREA, this);
    }
    ~InvalidatedAreas() {
        lv_display_remove_event_cb_with_user_data(disp_, on_invalidate, this);
    }
    InvalidatedAreas(const InvalidatedAreas&) = delete;
    InvalidatedAreas& operator=(const InvalidatedAreas&) = delete;

    /// The pixels the recorded areas cover, overlaps counted twice.
    int64_t pixels() const {
        int64_t sum = 0;
        for (const lv_area_t& a : areas) {
            sum += static_cast<int64_t>(lv_area_get_width(&a)) * lv_area_get_height(&a);
        }
        return sum;
    }

    std::vector<lv_area_t> areas;

  private:
    static void on_invalidate(lv_event_t* e) {
        auto* self = static_cast<InvalidatedAreas*>(lv_event_get_user_data(e));
        self->areas.push_back(*static_cast<const lv_area_t*>(lv_event_get_param(e)));
    }

    lv_display_t* disp_;
};

/// Areas @p fn invalidates on @p obj's display, counted through the next refresh
/// (labels repaint from the layout pass), after a refresh has drawn everything queued
/// before it.
template <typename Fn> int invalidations_during(lv_obj_t* obj, Fn&& fn) {
    helix::ui::UpdateQueueTestAccess::drain_all(helix::ui::UpdateQueue::instance());
    lv_refr_now(nullptr);
    InvalidatedAreas invalidated(lv_obj_get_display(obj));
    fn();
    helix::ui::UpdateQueueTestAccess::drain_all(helix::ui::UpdateQueue::instance());
    lv_refr_now(nullptr);
    return static_cast<int>(invalidated.areas.size());
}

} // namespace helix::test
