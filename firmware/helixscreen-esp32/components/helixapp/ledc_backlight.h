// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "backlight_backend.h"

#include <algorithm>
#include <cstdint>

namespace helix {

/// The board's backlight setter, 0-100 percent (main/board_display.c's LEDC PWM).
using BoardBacklightFn = void (*)(uint8_t percent);

/**
 * @brief The K-Touch's PWM backlight, behind the shared BacklightBackend
 *
 * DisplaySleepController drives it like any other backend: the dim level, 0 for
 * sleep, the user's brightness on wake. The board's setter is handed down from
 * main/, which owns the LEDC channel; a null setter means the channel failed to
 * come up and the panel stays at its power-on level.
 *
 * Every level is held to max_percent, the ceiling the supply-reset guard sets for
 * the session (supply_reset_guard.h), so no path (dim, wake, a fade, the brightness
 * setting) can light the panel past what the supply carries.
 *
 * Header-only and IDF-free, so the desktop suite runs it against the real
 * controller (tests/unit/test_esp32_ledc_backlight.cpp).
 */
class LedcBacklight : public BacklightBackend {
  public:
    explicit LedcBacklight(BoardBacklightFn set_percent, int max_percent = 100)
        : m_set_percent(set_percent), m_max_percent(std::clamp(max_percent, 0, 100)),
          m_percent(m_max_percent) {}

    bool set_brightness(int percent) override {
        if (!m_set_percent) {
            return false;
        }
        m_percent = std::clamp(percent, 0, m_max_percent);
        m_set_percent(static_cast<uint8_t>(m_percent));
        return true;
    }

    int get_brightness() const override {
        return m_set_percent ? m_percent : -1;
    }

    bool is_available() const override {
        return m_set_percent != nullptr;
    }

    const char* name() const override {
        return "LEDC";
    }

    /// Decreases and small rises reach the channel at once (backlight_ramp_set), so a fade's
    /// steps never start the board's surge ramp.
    bool supports_smooth_fade() const override {
        return true;
    }

    int max_brightness() const override {
        return m_max_percent;
    }

  private:
    BoardBacklightFn m_set_percent;
    int m_max_percent;
    // The level last handed to the board; the ceiling before the first set.
    int m_percent;
};

} // namespace helix
