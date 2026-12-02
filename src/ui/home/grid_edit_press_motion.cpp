// SPDX-License-Identifier: GPL-3.0-or-later

#include "grid_edit_press_motion.h"

#include <spdlog/fmt/fmt.h>

#include <cmath>

namespace helix {

namespace {

/// Speed of (@p dx, @p dy) over @p ms, in mm/s.
double speed_mm_per_s(int dx, int dy, uint32_t ms, double px_per_mm) {
    const double px = std::hypot(static_cast<double>(dx), static_cast<double>(dy));
    return px / px_per_mm * 1000.0 / static_cast<double>(ms);
}

} // namespace

PressMotion classify_press_motion(const PressMotionInput& in) {
    const double px_per_mm = (std::isfinite(in.px_per_mm) && in.px_per_mm > 0.0)
                                 ? in.px_per_mm
                                 : kPressMotionFallbackPxPerMm;
    if (in.elapsed_ms == 0) {
        return (in.travel_dx != 0 || in.travel_dy != 0) ? PressMotion::Swipe : PressMotion::Grab;
    }
    if (speed_mm_per_s(in.travel_dx, in.travel_dy, in.elapsed_ms, px_per_mm) >=
        kSwipeMinSpeedMmPerS) {
        return PressMotion::Swipe;
    }
    if (in.recent_ms > 0 && speed_mm_per_s(in.recent_dx, in.recent_dy, in.recent_ms, px_per_mm) >=
                                kSwipeMinSpeedMmPerS) {
        return PressMotion::Swipe;
    }
    return PressMotion::Grab;
}

void PressMotionTracker::reset(int x, int y, uint32_t tick_ms) {
    origin_ = {x, y, tick_ms};
    ring_[0] = origin_;
    head_ = 0;
    count_ = 1;
}

void PressMotionTracker::add(int x, int y, uint32_t tick_ms) {
    head_ = (head_ + 1) % kHistory;
    ring_[static_cast<size_t>(head_)] = {x, y, tick_ms};
    if (count_ < kHistory) {
        ++count_;
    }
}

PressMotionInput PressMotionTracker::input(double px_per_mm) const {
    PressMotionInput in;
    in.px_per_mm = px_per_mm;
    if (count_ == 0) {
        return in;
    }
    const Sample& now = ring_[static_cast<size_t>(head_)];
    in.travel_dx = now.x - origin_.x;
    in.travel_dy = now.y - origin_.y;
    in.elapsed_ms = now.tick_ms - origin_.tick_ms;

    // Newest first: the first sample old enough bounds the window. A ring that
    // wrapped past every old-enough sample falls back to the press-down.
    Sample base = origin_;
    for (int i = 1; i < count_; ++i) {
        const Sample& s = ring_[static_cast<size_t>((head_ - i + kHistory) % kHistory)];
        if (now.tick_ms - s.tick_ms >= kSwipeRecentWindowMs) {
            base = s;
            break;
        }
    }
    in.recent_dx = now.x - base.x;
    in.recent_dy = now.y - base.y;
    in.recent_ms = now.tick_ms - base.tick_ms;
    return in;
}

std::string PressMotionTracker::samples_text() const {
    std::string out;
    for (int i = count_ - 1; i >= 0; --i) {
        const Sample& s = ring_[static_cast<size_t>((head_ - i + kHistory) % kHistory)];
        if (!out.empty()) {
            out += ' ';
        }
        out +=
            fmt::format("+{}:{},{}", s.tick_ms - origin_.tick_ms, s.x - origin_.x, s.y - origin_.y);
    }
    return out;
}

} // namespace helix
