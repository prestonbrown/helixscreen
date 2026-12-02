// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
#include <cstdint>
#include <string>

/**
 * @file grid_edit_press_motion.h
 * @brief Pure swipe-or-grab rule for a home-grid edit press that lands on a
 * widget and moves.
 *
 * A press on a widget in edit mode can be a page swipe that happened to start
 * on a tile, or the start of a drag (or resize) of that tile. The pointer's
 * speed tells them apart: GridEditMode holds the page scroller off while a
 * press on a widget is undecided, samples the pointer into a PressMotionTracker,
 * and asks classify_press_motion() once the travel passes the drag threshold.
 * Free of LVGL; speeds are in millimeters so one rule fits every panel.
 */

namespace helix {

/// What a press that moved past the drag threshold is.
enum class PressMotion {
    Swipe, ///< A page swipe: the scroller takes the gesture, the tile stays put.
    Grab,  ///< A drag or resize of the tile the press landed on.
};

/// Pointer speed at or above which a press is a swipe, in mm/s.
///
/// A tile drag starts from rest: the finger lands, then accelerates, and covers
/// the first couple of millimeters at well under 100 mm/s. A flick is already
/// moving when it lands, and its first samples run at 200 mm/s and up. 120 sits
/// between the two with room for a brisk drag, and is about 750 px/s on a
/// 160 DPI panel, or 25 px in one 33 ms touch read.
inline constexpr double kSwipeMinSpeedMmPerS = 120.0;

/// Shortest span the recent speed is measured over, in ms.
///
/// The speed rule looks at where the finger is going now, not only at its
/// average since touch-down, so a press that rests and then flicks still
/// swipes. One sample pair is too noisy at a 60 Hz read rate (16 ms of
/// quantized pixels); 50 ms spans at least two reads at the 33 ms read period
/// the Linux panels use, and three at 60 Hz.
inline constexpr uint32_t kSwipeRecentWindowMs = 50;

/// Fallback pixel density when the display's is unknown: the 160 DPI that UI
/// pixel constants are authored against.
inline constexpr double kPressMotionFallbackPxPerMm = 160.0 / 25.4;

/// What classify_press_motion() decides from.
struct PressMotionInput {
    /// Pointer travel from the press-down point to now, in px.
    int travel_dx = 0;
    int travel_dy = 0;
    /// Time from the press-down to now, in ms.
    uint32_t elapsed_ms = 0;
    /// Pointer travel over the recent window (see kSwipeRecentWindowMs), in px,
    /// and the window's span in ms. A span of 0 means no recent window.
    int recent_dx = 0;
    int recent_dy = 0;
    uint32_t recent_ms = 0;
    /// Display density in logical px per mm: the pixels the pointer reports.
    double px_per_mm = kPressMotionFallbackPxPerMm;
};

/// Decide a press that just passed the drag threshold.
///
/// A swipe when the average speed since the press-down reaches
/// kSwipeMinSpeedMmPerS (the finger got here quickly), or the speed over the
/// recent window does (it is moving quickly now). Travel with no time elapsed
/// is arbitrarily fast and swipes. Otherwise a grab.
PressMotion classify_press_motion(const PressMotionInput& in);

/// Pointer samples of one press, enough to measure its speed since press-down
/// and over the recent window. Value-initialize it per press with reset().
class PressMotionTracker {
  public:
    /// Start a press at (@p x, @p y) at @p tick_ms.
    void reset(int x, int y, uint32_t tick_ms);

    /// Record the pointer at (@p x, @p y) at @p tick_ms.
    void add(int x, int y, uint32_t tick_ms);

    /// The classifier input for the latest sample, at @p px_per_mm. The recent
    /// window runs from the newest sample at least kSwipeRecentWindowMs older
    /// than the latest, or from the press-down when none is that old.
    PressMotionInput input(double px_per_mm) const;

    /// The samples held, oldest first, as "+ms:dx,dy" offsets from the
    /// press-down, for the classification log line.
    std::string samples_text() const;

    /// The press-down sample's tick.
    uint32_t origin_tick() const {
        return origin_.tick_ms;
    }

  private:
    struct Sample {
        int x = 0;
        int y = 0;
        uint32_t tick_ms = 0;
    };
    /// Enough history for the recent window at a 120 Hz read rate.
    static constexpr int kHistory = 8;

    Sample origin_{};
    std::array<Sample, kHistory> ring_{};
    int count_ = 0; ///< Samples in ring_, origin included, capped at kHistory
    int head_ = 0;  ///< Index of the latest sample in ring_
};

} // namespace helix
