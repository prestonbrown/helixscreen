// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

/**
 * @file touch_hold_gesture.h
 * @brief Timing of the hold-to-recalibrate gesture: a finger held still anywhere
 *        opens touch calibration
 *
 * Fed every touch reading, in the driver's points ahead of the calibration, so it
 * works however wrong the calibration is. No LVGL here.
 *
 * - A press starts the timer. A lift of up to kGapMs, from the last pressed
 *   reading to the next, does not end it: a loaded resistive panel reports a
 *   stray released reading. A longer lift ends the press.
 * - More than kStallMs between two readings ends the press: a stalled UI saw
 *   neither the finger leave nor come back.
 * - More than kMaxLifts lifts of kNoiseMs or more within one press are taps: the
 *   timer starts again.
 * - kMovedReadings pressed readings in a row outside the radius start the timer
 *   again from there, so a scroll or a drag is no hold and one stray sample is.
 * - The hold fires once, and is armed again only after kRearmMs with no touch, so
 *   a stuck or wet panel fires once.
 * - A press seen while blocked (a calibration is on screen) is spent the same way.
 *
 * Times are lv_tick_get() milliseconds; unsigned differences, so the tick may wrap.
 */

#include <cstdint>
#include <cstdlib>

namespace helix {

class TouchHoldGesture {
  public:
    static constexpr uint32_t kHoldMs = 10000;
    static constexpr uint32_t kGapMs = 200;
    static constexpr uint32_t kNoiseMs = 70;
    static constexpr int kMaxLifts = 3;
    static constexpr int kMovedReadings = 2;
    static constexpr int kRadiusPercent = 8; ///< Of the screen, per axis
    static constexpr uint32_t kRearmMs = 3000;
    static constexpr uint32_t kStallMs = 1000;

    void set_screen(int width, int height) {
        radius_x_ = width * kRadiusPercent / 100;
        radius_y_ = height * kRadiusPercent / 100;
    }

    /// One touch reading. True on the reading where the hold fires.
    bool feed(bool pressed, int x, int y, uint32_t now, bool blocked) {
        if (!pressed && down_) {
            release_seen_ = true;
        }
        if (down_ && release_seen_ && now - last_pressed_ > kGapMs) {
            down_ = false;
        }
        if (spent_ && !down_ && now - last_pressed_ >= kRearmMs) {
            spent_ = false;
        }

        const bool stalled = now - last_reading_ > kStallMs;
        last_reading_ = now;

        if (pressed) {
            if (stalled) {
                down_ = false;
            }
            if (down_ && release_seen_ && now - last_pressed_ >= kNoiseMs && ++lifts_ > kMaxLifts) {
                down_ = false;
            }
            if (down_) {
                track_movement(x, y, now);
            } else {
                start(x, y, now);
            }
            last_pressed_ = now;
            release_seen_ = false;
        }

        if (blocked && down_) {
            spent_ = true;
        }
        if (spent_ || blocked || !down_ || !pressed || now - down_since_ < kHoldMs) {
            return false;
        }
        spent_ = true;
        return true;
    }

  private:
    void start(int x, int y, uint32_t now) {
        down_ = true;
        down_since_ = now;
        x0_ = x;
        y0_ = y;
        lifts_ = 0;
        outside_ = 0;
    }

    void track_movement(int x, int y, uint32_t now) {
        if (std::abs(x - x0_) <= radius_x_ && std::abs(y - y0_) <= radius_y_) {
            outside_ = 0;
            return;
        }
        if (outside_++ == 0) {
            outside_since_ = now;
        }
        if (outside_ >= kMovedReadings) {
            const uint32_t since = outside_since_;
            start(x, y, now);
            down_since_ = since;
        }
    }

    int radius_x_ = 0;
    int radius_y_ = 0;
    bool down_ = false;
    bool release_seen_ = false;
    bool spent_ = false;
    uint32_t down_since_ = 0;
    uint32_t last_pressed_ = 0;
    uint32_t last_reading_ = 0;
    uint32_t outside_since_ = 0;
    int x0_ = 0;
    int y0_ = 0;
    int lifts_ = 0;
    int outside_ = 0;
};

} // namespace helix
