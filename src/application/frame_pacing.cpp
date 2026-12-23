// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "frame_pacing.h"

#include "helix_thread.h"
#include "lvgl/src/misc/lv_timer_private.h" // lv_timer_t::period, last_run: LVGL has no getters
#include "refresh_period_hold.h"

#include <spdlog/spdlog.h>

#include <algorithm>

namespace helix {

namespace {

/// The fastest redraw asked for, about 75 Hz. A faster panel is redrawn on every second or
/// later refresh, so each frame still stays up equally long.
constexpr uint32_t kFastestPeriodUs = 13'300;
constexpr unsigned kMinCores = 4;

} // namespace

FramePacing decide_frame_pacing(const FramePacingFacts& f) {
    if (f.forced_period_ms) {
        return {*f.forced_period_ms, "HELIX_TOUCH_REFR_PERIOD_MS"};
    }
    if (f.global_period_set) {
        return {0, "HELIX_REFR_PERIOD_MS paces the display"};
    }
    if (!board::info(f.board).fast_redraw_while_touched) {
        return {0, "not enabled on this board"};
    }
    if (!f.drm) {
        return {0, "not a DRM display"};
    }
    if (f.cores < kMinCores) {
        return {0, "fewer than 4 cores"};
    }
    if (f.panel_mhz == 0) {
        return {0, "panel rate unknown"};
    }
    // Rounded down: the page flip holds a frame that is early, and one that is late misses
    // its refresh.
    const uint32_t refresh_us = 1'000'000'000U / f.panel_mhz;
    const uint32_t refreshes = std::max(1U, (kFastestPeriodUs + refresh_us - 1) / refresh_us);
    const uint32_t period = refresh_us * refreshes / 1000;
    if (period >= LV_DEF_REFR_PERIOD) {
        return {0, "the panel is no faster than the default"};
    }
    return {period, "panel rate"};
}

bool RenderBudget::add(uint32_t cpu_us, uint32_t wall_us, uint32_t period_ms) {
    cpu_us_[count_++] = cpu_us;
    late_ += wall_us > period_ms * 1000 ? 1 : 0;
    if (count_ < kWindow) {
        return false;
    }
    std::nth_element(cpu_us_.begin(), cpu_us_.begin() + kWindow / 2, cpu_us_.end());
    median_us_ = cpu_us_[kWindow / 2];
    late_pct_ = static_cast<uint32_t>(late_ * 100 / kWindow);
    count_ = 0;
    late_ = 0;
    return median_us_ > period_ms * 10 * kBudgetPct || late_pct_ >= kLatePct;
}

void TouchPacer::start(lv_display_t* display, const FramePacing& pacing, uint32_t base_period_ms) {
    pacing_ = pacing;
    base_period_ms_ = base_period_ms;
    if (display == nullptr || pacing.period_ms == 0) {
        pacing_.period_ms = 0;
        return;
    }
    display_ = display;
    lv_display_add_event_cb(
        display,
        [](lv_event_t* e) {
            static_cast<TouchPacer*>(lv_event_get_user_data(e))->on_frame_start();
        },
        LV_EVENT_REFR_START, this);
    lv_display_add_event_cb(
        display,
        [](lv_event_t* e) { static_cast<TouchPacer*>(lv_event_get_user_data(e))->on_frame_done(); },
        LV_EVENT_REFR_READY, this);
}

void TouchPacer::update(bool display_sleeping) {
    if (pacing_.period_ms == 0) {
        return;
    }
    if (resting_) {
        if (lv_tick_elaps(rest_start_ms_) < rest_ms_) {
            return;
        }
        resting_ = false;
        rest_ms_ = std::min(rest_ms_ * 2, kLongestRestMs);
        budget_ = RenderBudget{};
        spdlog::info("[FramePacing] Trying {} ms again", pacing_.period_ms);
    }
    bool touched = false;
    scrolling_ = false;
    for (lv_indev_t* i = lv_indev_get_next(nullptr); i != nullptr; i = lv_indev_get_next(i)) {
        if (lv_indev_get_type(i) != LV_INDEV_TYPE_POINTER) {
            continue;
        }
        touched = touched || lv_indev_get_state(i) == LV_INDEV_STATE_PRESSED;
        // Set from the first scrolled pixel until the glide ends.
        scrolling_ = scrolling_ || lv_indev_get_scroll_obj(i) != nullptr;
    }
    const uint32_t now = lv_tick_get();
    if (touched || scrolling_) {
        last_active_ms_ = now;
    }
    const bool settling = fast_ && lv_tick_diff(now, last_active_ms_) < kSettleMs;
    set_fast(!display_sleeping && (touched || scrolling_ || settling));
}

void TouchPacer::set_fast(bool fast) {
    if (fast == fast_) {
        return;
    }
    fast_ = fast;
    set_global_refresh_period(fast ? pacing_.period_ms : base_period_ms_);
}

bool TouchPacer::frame_due() const {
    const lv_timer_t* refr = display_ != nullptr ? lv_display_get_refr_timer(display_) : nullptr;
    return refr != nullptr && !refr->paused && lv_tick_elaps(refr->last_run) >= refr->period;
}

void TouchPacer::on_frame_start() {
    frame_cpu_start_ns_ = 0;
    if (!fast_ || !scrolling_) {
        return;
    }
    const uint32_t now = lv_tick_get();
    if (lv_tick_diff(now, last_scrolled_ms_) > kPauseMs) {
        moving_since_ms_ = now;
    }
    if (lv_tick_diff(now, moving_since_ms_) < kWarmUpMs) {
        return;
    }
    frame_cpu_start_ns_ = thread_cpu_ns();
    frame_start_ = std::chrono::steady_clock::now();
}

void TouchPacer::on_frame_done() {
    if (fast_ && scrolling_) {
        // From its end, or a frame longer than kPauseMs would read as a pause.
        last_scrolled_ms_ = lv_tick_get();
    }
    if (frame_cpu_start_ns_ == 0) {
        return;
    }
    using std::chrono::duration_cast;
    using std::chrono::microseconds;
    const auto cpu_us = static_cast<uint32_t>((thread_cpu_ns() - frame_cpu_start_ns_) / 1000);
    const auto wall_us = static_cast<uint32_t>(
        duration_cast<microseconds>(std::chrono::steady_clock::now() - frame_start_).count());
    frame_cpu_start_ns_ = 0;
    if (!budget_.add(cpu_us, wall_us, pacing_.period_ms)) {
        return;
    }
    set_fast(false);
    resting_ = true;
    rest_start_ms_ = lv_tick_get();
    spdlog::warn("[FramePacing] Not keeping up with {} ms: scrolled frames took {:.1f} ms of "
                 "CPU (limit {}%), {}% came late (limit {}%). Redrawing every {} ms for {} minutes",
                 pacing_.period_ms, budget_.median_us() / 1000.0, RenderBudget::kBudgetPct,
                 budget_.late_pct(), RenderBudget::kLatePct, base_period_ms_, rest_ms_ / 60000);
}

} // namespace helix
