// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "board_identity.h"

#include <array>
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
 * LVGL's default. Named boards are off unless listed here: the K1 series because busy cores
 * can end its prints (prestonbrown/helixscreen#2366), the Centauri Carbon because drawing a
 * scrolled frame takes it most of a 60 Hz period, the others because they are not measured.
 */
FramePacing decide_frame_pacing(const FramePacingFacts& facts);

/**
 * @brief Whether the board keeps up with the period it was given
 *
 * Takes the main thread's CPU time for each scrolled frame. CPU time leaves out the wait for
 * the panel, which is most of a frame on a board with room to spare. Judged on the median:
 * the slowest frames are the first ones after a pause, drawn before the CPU's clock comes up,
 * and boards that show every frame have those too. Pure.
 */
class RenderBudget {
  public:
    static constexpr size_t kWindow = 64;
    static constexpr uint32_t kBudgetPct = 50;

    /// @return true once the median of the last kWindow frames is over kBudgetPct of
    ///         @p period_ms
    bool add(uint32_t cpu_us, uint32_t period_ms);

    /// Median of the frames held, in microseconds; 0 before the first.
    uint32_t median_us() const;

  private:
    std::array<uint32_t, kWindow> us_{};
    size_t count_ = 0;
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
    uint32_t scroll_frame_cpu_us() const {
        return budget_.median_us();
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
    int64_t frame_cpu_start_ns_ = 0;
    bool fast_ = false;
    bool scrolling_ = false;
    bool resting_ = false;
    uint32_t rest_start_ms_ = 0;
    uint32_t rest_ms_ = kFirstRestMs; ///< how long the next or current rest lasts
};

} // namespace helix
