// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_overlay_open_trace.h"

#include "lvgl.h"

namespace helix::nav {

std::size_t OverlayOpenTracker::record_for(const char* name) {
    const char* key = name ? name : "?";
    for (std::size_t i = 0; i < records_.size(); ++i) {
        if (records_[i].name == key) {
            return i;
        }
    }
    if (records_.size() >= kMaxOverlays) {
        return kMaxOverlays;
    }
    records_.push_back(OverlayOpenRecord{});
    records_.back().name = key;
    return records_.size() - 1;
}

void OverlayOpenTracker::drop_pending(std::size_t index) {
    for (std::size_t i = index + 1; i < pending_count_; ++i) {
        pending_[i - 1] = pending_[i];
    }
    --pending_count_;
}

void OverlayOpenTracker::requested(const void* root, const char* name, bool built, double t0_ms,
                                   const ui::UiWorkSample& at_request, uint32_t sync_refreshes) {
    const std::size_t record = record_for(name);
    if (record >= kMaxOverlays) {
        return;
    }
    if (built) {
        ++records_[record].builds;
    }
    for (std::size_t i = 0; i < pending_count_; ++i) {
        if (pending_[i].root == root) {
            drop_pending(i);
            break;
        }
    }
    if (pending_count_ == kMaxPending) {
        drop_pending(0);
    }
    pending_[pending_count_++] =
        Pending{root, record, t0_ms, false, built, at_request, sync_refreshes};
}

void OverlayOpenTracker::pushed(const void* root) {
    for (std::size_t i = 0; i < pending_count_; ++i) {
        if (pending_[i].root == root) {
            pending_[i].pushed = true;
        }
    }
}

bool OverlayOpenTracker::awaiting_pushed() const {
    for (std::size_t i = 0; i < pending_count_; ++i) {
        if (pending_[i].pushed) {
            return true;
        }
    }
    return false;
}

void OverlayOpenTracker::frame_drawn(double now_ms, const ui::UiWorkSample& now) {
    std::size_t i = 0;
    while (i < pending_count_) {
        const Pending& p = pending_[i];
        if (now_ms - p.t0_ms > kStaleMs) {
            drop_pending(i);
        } else if (p.pushed) {
            OverlayOpenRecord& r = records_[p.record];
            const double ms = now_ms > p.t0_ms ? now_ms - p.t0_ms : 0.0;
            ++r.opens;
            r.last_ms = ms;
            r.total_ms += ms;
            if (ms > r.max_ms) {
                r.max_ms = ms;
            }
            ui::UiWork work = ui::ui_work_between(p.at_request, now);
            work.sync_refreshes = p.sync_refreshes;
            r.last = work;
            if (p.built && !r.first_build_measured) {
                r.first_build = work;
                r.first_build_measured = true;
            }
            drop_pending(i);
        } else {
            ++i;
        }
    }
}

namespace {

OverlayOpenTracker g_tracker;

double to_ms(std::chrono::steady_clock::time_point t) {
    return std::chrono::duration<double, std::milli>(t.time_since_epoch()).count();
}

// Returns at once unless an open is waiting for its frame, so a drawn frame with no
// overlay opening reads no clock.
void on_render_ready(lv_event_t* e) {
    if (g_tracker.awaiting_frame()) {
        const auto now = std::chrono::steady_clock::now();
        // The walk of the live widgets runs only for the frame that ends an open.
        const ui::UiWorkSample work =
            g_tracker.awaiting_pushed()
                ? ui::sample_ui_work(static_cast<lv_display_t*>(lv_event_get_target(e)))
                : ui::UiWorkSample{};
        g_tracker.frame_drawn(to_ms(now), work);
    }
}

} // namespace

void overlay_open_requested(lv_obj_t* root, const char* name, bool built,
                            std::chrono::steady_clock::time_point t0,
                            const ui::UiWorkSample& at_request, uint32_t sync_refreshes) {
    // Re-hooked on every request so a display created since the last one is the one
    // watched, and the hook never stacks.
    if (lv_display_t* disp = lv_display_get_default()) {
        lv_display_remove_event_cb_with_user_data(disp, on_render_ready, nullptr);
        lv_display_add_event_cb(disp, on_render_ready, LV_EVENT_RENDER_READY, nullptr);
    }
    g_tracker.requested(root, name, built, to_ms(t0), at_request, sync_refreshes);
}

void overlay_open_pushed(lv_obj_t* root) {
    g_tracker.pushed(root);
}

std::vector<OverlayOpenRecord> overlay_open_records() {
    return g_tracker.records();
}

void reset_overlay_open_trace_for_test() {
    g_tracker = OverlayOpenTracker{};
}

} // namespace helix::nav
