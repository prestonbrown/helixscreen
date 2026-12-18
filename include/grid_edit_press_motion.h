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
 * on a tile, or the start of a drag (or resize) of that tile. Both rest on the
 * tile first and then cross the drag threshold in a single 30 Hz touch read,
 * so the crossing itself says nothing. What tells them apart is the lift: a
 * flick lets go right after it starts moving, a drag keeps the finger down.
 *
 * GridEditMode holds the page scroller off from the press on, samples the
 * pointer into a PressMotionTracker, and past the drag threshold asks
 * decide_press_motion() on every read, at the release, and at the deadline,
 * until it answers something other than Pending. Free of LVGL; speeds are in
 * millimeters so one rule fits every panel.
 */

namespace helix {

/// What a press that moved past the drag threshold is.
enum class PressMotion {
    Pending, ///< Not yet known: the finger is down and the lift window is open.
    Swipe,   ///< A page swipe: the page turns, the tile stays put.
    Grab,    ///< A drag or resize of the tile the press landed on.
};

/// How long after the finger starts moving a lift still makes the press a
/// swipe, in ms.
///
/// Measured flicks on a Fire HD 10 rest on the tile 30-70 ms, then cross the
/// threshold in one read and lift. 150 ms is four or five touch reads past
/// the start of motion; a finger still down then is dragging, and the grab
/// catches the tile up to it.
inline constexpr uint32_t kFlickLiftWindowMs = 150;

/// Slowest motion a lift inside the window still reads as a swipe, in mm/s.
///
/// The measured flicks ran 59-190 mm/s from their last still sample to their
/// last moving one. A finger that eases a tile just past the threshold and
/// lets go runs well under 20. 30 sits between with a factor of two each way.
inline constexpr double kFlickMinSpeedMmPerS = 30.0;

/// Radius around the resting point that still counts as resting, in mm.
///
/// Touch panels report a resting finger a pixel or so off its landing point;
/// half a millimeter (3 px at 160 DPI) absorbs that and no real motion. The
/// resting point slides to every sample inside the radius, so a lone jitter
/// sample past it is no start of motion once the finger is back.
inline constexpr double kPressStillRadiusMm = 0.5;

/// Pixel density the rule's millimeters are measured in: the 160 DPI the UI's
/// pixel constants are authored against, before the UI scale. These are
/// reference millimeters, a physical millimeter on a 160 DPI surface, and the
/// window, speed and radius were tuned in them on a Fire HD 10.
inline constexpr double kPressMotionFallbackPxPerMm = 160.0 / 25.4;

/// What decide_press_motion() decides from.
struct PressMotionInput {
    /// Pointer travel from the last still sample to the latest sample, in px,
    /// and the time between those two samples, in ms.
    int moving_dx = 0;
    int moving_dy = 0;
    uint32_t moving_ms = 0;
    /// Time from the last still sample to now, in ms: the lift window's clock.
    uint32_t since_motion_ms = 0;
    /// Time since the press passed the drag threshold, in ms. It bounds the
    /// window for a finger that creeps, whose resting point slides along.
    uint32_t since_threshold_ms = 0;
    /// The finger has lifted.
    bool released = false;
    /// Pointer pixels per reference millimeter (kPressMotionFallbackPxPerMm).
    double px_per_mm = kPressMotionFallbackPxPerMm;
};

/// Decide a press that has passed the drag threshold.
///
/// A lift inside kFlickLiftWindowMs is a swipe when the motion ran at least
/// kFlickMinSpeedMmPerS (travel with no time between samples is arbitrarily
/// fast), and a grab when it crept. A finger still down when the window
/// closes, from the start of motion or from the threshold, is a grab.
/// Otherwise Pending.
PressMotion decide_press_motion(const PressMotionInput& in);

/// Pointer samples of one press: where it rested, when it started moving, and
/// the latest point. Value-initialize it per press with reset().
class PressMotionTracker {
  public:
    /// Start a press at (@p x, @p y) at @p tick_ms. A sample within
    /// @p still_radius_px of the resting point is resting, and becomes it.
    void reset(int x, int y, uint32_t tick_ms, double still_radius_px);

    /// Record the pointer at (@p x, @p y) at @p tick_ms.
    void add(int x, int y, uint32_t tick_ms);

    /// The rule's input at @p now_ms, at @p px_per_mm, with @p released.
    PressMotionInput input(uint32_t now_ms, double px_per_mm, bool released) const;

    /// The tick the lift window opens at: the last still sample's.
    uint32_t motion_start_tick() const {
        return still_.tick_ms;
    }

    /// The latest sample's point.
    int latest_x() const {
        return latest_.x;
    }
    int latest_y() const {
        return latest_.y;
    }

    /// The samples held, oldest first, as "+ms:dx,dy" offsets from the
    /// press-down, for the decision log line.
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
    /// The log's history: a press decides within a few reads of its threshold.
    static constexpr int kHistory = 12;

    Sample origin_{};
    Sample still_{}; ///< The latest sample within the radius of the one before it
    Sample latest_{};
    double still_radius_sq_ = 0.0;
    std::array<Sample, kHistory> ring_{};
    int count_ = 0; ///< Samples in ring_, origin included, capped at kHistory
    int head_ = 0;  ///< Index of the latest sample in ring_
};

} // namespace helix
