// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <cstdint>
#include <optional>

namespace helix {

/// The highest value seen in the last one to two windows, for a rate that swings with every move
/// of a print. Nothing until a whole window has been seen: the first samples can be a move
/// starting from rest. Times are lv_tick_get() milliseconds.
class RecentPeak {
  public:
    static constexpr uint32_t kWindowMs = 30000;

    void note(double value, uint32_t now_ms) {
        roll(now_ms);
        if (!current_ && !previous_) {
            first_ms_ = now_ms;
        }
        current_ = std::max(current_.value_or(value), value);
    }

    [[nodiscard]] std::optional<double> value(uint32_t now_ms) {
        roll(now_ms);
        if (now_ms - first_ms_ < kWindowMs) {
            return std::nullopt;
        }
        if (current_ && previous_) {
            return std::max(*current_, *previous_);
        }
        return current_ ? current_ : previous_;
    }

  private:
    void roll(uint32_t now_ms) {
        const uint32_t age = now_ms - window_start_ms_;
        if (age < kWindowMs) {
            return;
        }
        previous_ = age < 2 * kWindowMs ? current_ : std::nullopt;
        current_.reset();
        window_start_ms_ = now_ms;
    }

    std::optional<double> current_;
    std::optional<double> previous_;
    uint32_t window_start_ms_ = 0;
    uint32_t first_ms_ = 0; ///< the first sample since both windows were empty
};

} // namespace helix
