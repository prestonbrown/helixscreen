// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "ams_subscription_backend.h"
#include "core/update_queue.h"
#include "misc/lv_timer_private.h"

#include <chrono>

namespace helix {

/// Friend of AmsSubscriptionBackend: ends the wait of clear_after_reread_locked().
class HeldClearTestAccess {
  public:
    static lv_timer_t* timer(const AmsSubscriptionBackend& b) {
        return b.held_clear_timer_.get();
    }
    /// The delay passes and the lane records are read again: by the backend's own timer where LVGL
    /// runs, else as its poll would.
    static void pass_delay(AmsSubscriptionBackend& b) {
        b.local_clock_ = [clock = b.local_clock_] { return clock() + std::chrono::seconds(4); };
        if (lv_timer_t* t = timer(b)) {
            t->timer_cb(t);
        } else {
            b.refresh_lane_records();
        }
        helix::ui::UpdateQueue::instance().drain_until_empty();
    }
};

} // namespace helix
