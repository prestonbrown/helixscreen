// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

/**
 * @file display_fade.h
 * @brief How the screen fades into sleep and back out on wake: the one place that decides
 *        the fade style per board, and the brightness curve both styles follow.
 *
 * Pure and LVGL-free, so the host suite and the ESP32 firmware share it.
 */

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace helix {

/// How a sleep or a wake changes the picture.
enum class SleepFadeMode {
    Instant,         ///< Switches straight between on and off.
    BacklightLevels, ///< The backlight steps through its own levels.
    Overlay,         ///< A full-screen black overlay changes opacity.
};

inline const char* sleep_fade_mode_name(SleepFadeMode m) {
    switch (m) {
    case SleepFadeMode::BacklightLevels:
        return "backlight levels";
    case SleepFadeMode::Overlay:
        return "overlay";
    case SleepFadeMode::Instant:
        break;
    }
    return "instant";
}

struct SleepFadeInputs {
    /// The fade is wired in at all (the owner opted in) and the user has animations on.
    bool animations_enabled = false;
    /// The sleep goes through the host OS (Android), which darkens the panel itself.
    bool host_owns_sleep = false;
    /// The backlight can be stepped through levels (BacklightBackend::supports_smooth_fade).
    bool backlight_has_levels = false;
    /// Sleep turns the backlight off. False keeps it lit and leaves only the overlay to fade.
    bool backlight_off_in_sleep = true;
    /// A full-screen redraw every frame is affordable (DisplayBackend::full_redraw_is_cheap).
    bool full_redraw_cheap = false;
};

/// Backlight levels where the backlight has them and sleep turns it off; the overlay where a
/// full redraw per frame is cheap; otherwise instant. Animations off is always instant.
inline SleepFadeMode select_sleep_fade(const SleepFadeInputs& in) {
    if (!in.animations_enabled || in.host_owns_sleep) {
        return SleepFadeMode::Instant;
    }
    if (in.backlight_has_levels && in.backlight_off_in_sleep) {
        return SleepFadeMode::BacklightLevels;
    }
    if (in.full_redraw_cheap) {
        return SleepFadeMode::Overlay;
    }
    return SleepFadeMode::Instant;
}

inline constexpr uint32_t kSleepFadeOutMs = 350;
inline constexpr uint32_t kSleepFadeInMs = 450;
/// A reversal never takes less than this, however small the distance left.
inline constexpr uint32_t kSleepFadeMinMs = 120;
/// Timer period of a running fade, about 40 steps over a full fade.
inline constexpr uint32_t kSleepFadeStepMs = 20;

/// Screen brightness as a percent of the user's level, 100 fully lit and 0 dark, moving
/// from one level to another over a duration. A new start() begins at wherever the last one
/// had got to, so a reversal never jumps.
class LevelFade {
  public:
    /// @param ease_out decelerating curve (wake); false is linear (sleep)
    void start(double from, double to, uint32_t duration_ms, bool ease_out, uint32_t now_ms) {
        m_from = from;
        m_to = to;
        m_start_ms = now_ms;
        m_duration_ms = std::max<uint32_t>(duration_ms, 1);
        m_ease_out = ease_out;
        m_active = true;
    }

    /// Restarts toward @p to from the level @p now_ms has reached, taking
    /// @p full_duration_ms for a move across @p range, so the speed matches a full fade and a
    /// short remaining distance finishes quickly.
    void retarget(double to, uint32_t full_duration_ms, bool ease_out, uint32_t now_ms,
                  double range = 100.0) {
        const double from = level(now_ms);
        const double span = std::fabs(to - from) / std::max(range, 1.0);
        const auto ms = static_cast<uint32_t>(std::lround(full_duration_ms * span));
        start(from, to, std::max(ms, kSleepFadeMinMs), ease_out, now_ms);
    }

    double level(uint32_t now_ms) const {
        if (!m_active) {
            return m_to;
        }
        const double t = std::min(1.0, static_cast<double>(now_ms - m_start_ms) /
                                           static_cast<double>(m_duration_ms));
        const double eased = m_ease_out ? 1.0 - (1.0 - t) * (1.0 - t) * (1.0 - t) : t;
        return m_from + (m_to - m_from) * eased;
    }

    bool finished(uint32_t now_ms) const {
        return !m_active || now_ms - m_start_ms >= m_duration_ms;
    }

    double target() const {
        return m_to;
    }
    void stop(double at) {
        m_to = at;
        m_active = false;
    }

  private:
    double m_from = 100;
    double m_to = 100;
    uint32_t m_start_ms = 0;
    uint32_t m_duration_ms = 1;
    bool m_ease_out = false;
    bool m_active = false;
};

} // namespace helix
