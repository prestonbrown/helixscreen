// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
//
// The decisions every filament dryer backend makes the same way: whether a drying
// request fits the unit's range, what a stop-and-restart adjustment restarts with,
// and how much of a cycle with a known end is left. Each backend reads its own state,
// asks here, and emits its own G-code.

#pragma once

#include "ams_drying_types.h"
#include "ams_error.h"

#include <cmath>
#include <ctime>
#include <utility>

namespace helix {

class IDryer;

/// Why a request was refused. None means it was accepted.
enum class DryerRefusal {
    None,
    Temperature, ///< Outside [min_temp_c, max_temp_c], or not a number
    Duration,    ///< Not in [1, max_duration_min]
};

/// The range a request is judged against.
struct DryerLimits {
    float min_temp_c = 0.0f;
    float max_temp_c = 0.0f;
    int max_duration_min = 0;

    [[nodiscard]] static DryerLimits of(const DryerInfo& dryer) {
        return {dryer.min_temp_c, dryer.max_temp_c, dryer.max_duration_min};
    }

    /// The ceiling a request is judged against: max_temp_c, or DryerInfo's default
    /// ceiling when the unit states none (0 or below). An unknown ceiling never means
    /// an unbounded heater.
    [[nodiscard]] float ceiling_c() const {
        return max_temp_c > 0.0f ? max_temp_c : DryerInfo{}.max_temp_c;
    }
};

/// The classification of one request. On acceptance @p temp_c and @p duration_min are
/// what to send; on refusal they are the request as given, for the refusal's detail.
struct DryerRequestVerdict {
    DryerRefusal refusal = DryerRefusal::None;
    float temp_c = 0.0f;
    int duration_min = 0;

    [[nodiscard]] bool accepted() const {
        return refusal == DryerRefusal::None;
    }
    /// Two NaN temperatures compare equal, so the refusal of a NaN request matches.
    bool operator==(const DryerRequestVerdict& o) const {
        return refusal == o.refusal && duration_min == o.duration_min &&
               (temp_c == o.temp_c || (std::isnan(temp_c) && std::isnan(o.temp_c)));
    }
};

/// Whether @p temp_c is a target @p limits allow: a finite temperature above 0, at or
/// above min_temp_c and at or below ceiling_c(). A floor of 0 or below is unset and
/// judges nothing; a missing ceiling falls back to the default one.
[[nodiscard]] bool dryer_temp_in_range(const DryerLimits& limits, float temp_c);

/**
 * @brief Classify a drying request against @p limits
 *
 * A request outside the unit's limits is refused before anything is sent: the
 * temperature must pass dryer_temp_in_range() (NaN and infinities never do),
 * then the duration must lie in [1, max_duration_min]. Temperature is judged first.
 * An accepted request is sent exactly as given.
 */
[[nodiscard]] DryerRequestVerdict classify_dryer_request(const DryerLimits& limits, float temp_c,
                                                         int duration_min);

/// The error a refusing backend returns for @p verdict, naming @p limits' range in the
/// display unit. A success when @p verdict was accepted.
[[nodiscard]] AmsError dryer_refusal_error(const DryerRequestVerdict& verdict,
                                           const DryerLimits& limits);

/// The (temperature, duration) a stop-and-restart adjustment of a running cycle starts
/// with: a negative @p temp_c keeps the cycle's target, a negative @p duration_min keeps
/// what is left of it (the session length when the dryer reports no remaining time).
[[nodiscard]] std::pair<float, int> restart_request(const DryerInfo& dryer, float temp_c,
                                                    int duration_min);

/// An adjustment by stop and restart: stops @p unit's cycle, then starts the
/// restart_request() of the state the dryer reports after the stop. The stop's error
/// is returned as is and nothing is started.
AmsError restart_drying(IDryer& dryer, float temp_c, int duration_min, int fan_pct, int unit);

/// What is left of a cycle due to end at @p end_epoch, seen at @p now.
struct DryerCountdown {
    int remaining_min = 0; ///< Whole minutes left, rounded down; 0 once the end has passed
    bool running = false;  ///< A whole minute or more is left
};

[[nodiscard]] DryerCountdown dryer_countdown(std::time_t end_epoch, std::time_t now);

} // namespace helix
