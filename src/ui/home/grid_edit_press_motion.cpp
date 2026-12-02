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

PressMotion decide_press_motion(const PressMotionInput& in) {
    if (in.since_motion_ms >= kFlickLiftWindowMs) {
        return PressMotion::Grab;
    }
    if (!in.released) {
        return PressMotion::Pending;
    }
    if (in.moving_ms == 0) {
        return (in.moving_dx != 0 || in.moving_dy != 0) ? PressMotion::Swipe : PressMotion::Grab;
    }
    const double px_per_mm = (std::isfinite(in.px_per_mm) && in.px_per_mm > 0.0)
                                 ? in.px_per_mm
                                 : kPressMotionFallbackPxPerMm;
    return speed_mm_per_s(in.moving_dx, in.moving_dy, in.moving_ms, px_per_mm) >=
                   kFlickMinSpeedMmPerS
               ? PressMotion::Swipe
               : PressMotion::Grab;
}

void PressMotionTracker::reset(int x, int y, uint32_t tick_ms, double still_radius_px) {
    origin_ = {x, y, tick_ms};
    still_ = origin_;
    latest_ = origin_;
    moving_ = false;
    still_radius_sq_ = still_radius_px * still_radius_px;
    ring_[0] = origin_;
    head_ = 0;
    count_ = 1;
}

void PressMotionTracker::add(int x, int y, uint32_t tick_ms) {
    latest_ = {x, y, tick_ms};
    if (!moving_) {
        const double dx = x - origin_.x;
        const double dy = y - origin_.y;
        if (dx * dx + dy * dy > still_radius_sq_) {
            moving_ = true;
        } else {
            still_ = latest_;
        }
    }
    head_ = (head_ + 1) % kHistory;
    ring_[static_cast<size_t>(head_)] = latest_;
    if (count_ < kHistory) {
        ++count_;
    }
}

PressMotionInput PressMotionTracker::input(uint32_t now_ms, double px_per_mm, bool released) const {
    PressMotionInput in;
    in.px_per_mm = px_per_mm;
    in.released = released;
    in.moving_dx = latest_.x - still_.x;
    in.moving_dy = latest_.y - still_.y;
    in.moving_ms = latest_.tick_ms - still_.tick_ms;
    in.since_motion_ms = now_ms - still_.tick_ms;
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
