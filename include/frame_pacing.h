// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "board_identity.h"

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <lvgl.h>
#include <optional>

namespace helix {

/// What decides how fast this board redraws while someone touches it.
struct FramePacingFacts {
    board::Board board = board::Board::Generic;
    bool drm = false;       ///< frames go out by page flip, on the panel's own clock
    uint32_t panel_mhz = 0; ///< panel refresh rate in millihertz, 0 when unknown
    unsigned cores = 0;
    /// HELIX_TOUCH_REFR_PERIOD_MS: a period to use on any board, 0 for off.
    std::optional<uint32_t> forced_period_ms;
    /// HELIX_REFR_PERIOD_MS is set, which paces the display on its own.
    bool global_period_set = false;
};

struct FramePacing {
    /// Refresh and animation period while touched, or 0 to redraw and read touch at
    /// LVGL's default period throughout.
    uint32_t period_ms = 0;
    const char* reason = "";
};

/**
 * @brief The one place that says which boards redraw at the panel's rate while touched
 *
 * Pure. A board qualifies with four cores, a DRM display and a known panel rate faster than
 * LVGL's default, if its row allows it (board::Info::fast_redraw_while_touched).
 */
FramePacing decide_frame_pacing(const FramePacingFacts& facts);

/**
 * @brief Whether the board keeps up with the period it was given
 *
 * Fed each scrolled frame's cost and judged once per kWindow of them, two ways:
 *  - A board too slow for the period spends over kBudgetPct of it on the median frame.
 *  - A board fast enough on its own can still be starved, by Klipper in a print. Its CPU time
 *    per frame does not change, but the frames take longer than the period to come out.
 * Pure.
 */
class RenderBudget {
  public:
    static constexpr size_t kWindow = 64;
    static constexpr uint32_t kBudgetPct = 50;
    static constexpr uint32_t kLatePct = 25;

    /// @param cpu_us  main-thread CPU time the frame took
    /// @param wall_us time from its start to its end
    /// @return true when this frame completes a window that is over either limit
    bool add(uint32_t cpu_us, uint32_t wall_us, uint32_t period_ms);

    /// What the last complete window measured; 0 before the first.
    uint32_t median_us() const {
        return median_us_;
    }
    uint32_t late_pct() const {
        return late_pct_;
    }

  private:
    std::array<uint32_t, kWindow> cpu_us_{};
    size_t count_ = 0;
    size_t late_ = 0;
    uint32_t median_us_ = 0;
    uint32_t late_pct_ = 0;
};

/**
 * @brief Runs the display at the panel's rate from a touch until what it moved settles
 *
 * update() runs once per main-loop pass. While a pointer is down, a scroll is moving, or for
 * kSettleMs after, the refresh and animation timers run at the decided period; otherwise at
 * the one they had. An animation nobody touched therefore costs what it always did. A board
 * that goes over its RenderBudget stops doing this for kFirstRestMs, then tries again; each
 * time it goes over, the rest is twice as long, up to kLongestRestMs.
 *
 * With no period decided it does nothing at all. Main thread only.
 */
class TouchPacer {
  public:
    /// Long enough for the page change or snap a lift starts.
    static constexpr uint32_t kSettleMs = 500;
    /// The budget is not fed for this long after the content starts moving: a scaling CPU
    /// draws the first frames at its idle clock, at two to three times the cost.
    static constexpr uint32_t kWarmUpMs = 300;
    /// Content that stood still for this long starts a new movement.
    static constexpr uint32_t kPauseMs = 100;
    static constexpr uint32_t kFirstRestMs = 5 * 60 * 1000;
    static constexpr uint32_t kLongestRestMs = 80 * 60 * 1000;

    /// @param base_period_ms the refresh period to go back to
    void start(lv_display_t* display, const FramePacing& pacing, uint32_t base_period_ms);

    void update(bool display_sleeping);

    /// A period was decided and the board is not resting from it.
    bool enabled() const {
        return pacing_.period_ms != 0 && !resting_;
    }
    bool fast() const {
        return fast_;
    }
    bool resting() const {
        return resting_;
    }
    uint32_t period_ms() const {
        return pacing_.period_ms;
    }
    const RenderBudget& budget() const {
        return budget_;
    }
    /// The display has something to draw and its period has passed.
    bool frame_due() const;

  private:
    void set_fast(bool fast);
    void on_frame_start();
    void on_frame_done();

    lv_display_t* display_ = nullptr;
    FramePacing pacing_;
    RenderBudget budget_;
    uint32_t base_period_ms_ = LV_DEF_REFR_PERIOD;
    uint32_t last_active_ms_ = 0;
    uint32_t moving_since_ms_ = 0;
    uint32_t last_scrolled_ms_ = 0;
    int64_t frame_cpu_start_ns_ = 0; ///< 0 when the frame under way is not measured
    std::chrono::steady_clock::time_point frame_start_;
    bool fast_ = false;
    bool scrolling_ = false;
    bool resting_ = false;
    uint32_t rest_start_ms_ = 0;
    uint32_t rest_ms_ = kFirstRestMs; ///< how long the next or current rest lasts
};

} // namespace helix
