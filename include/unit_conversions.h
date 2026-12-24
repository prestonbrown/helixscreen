// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cmath>

namespace helix::units {

// Temperature Conversions (decidegrees = degrees × 10)

/**
 * @brief Convert Celsius to decidegrees (for UI display with 0.1° precision)
 * @param celsius Temperature in degrees Celsius
 * @return Temperature in decidegrees (1 decidegree = 0.1°C)
 *
 * Example: 25.5°C → 255 decidegrees
 */
inline int to_decidegrees(double celsius) {
    if (!std::isfinite(celsius))
        return 0;
    return static_cast<int>(celsius * 10.0);
}

/**
 * @brief Convert decidegrees back to Celsius
 * @param decidegrees Temperature in decidegrees
 * @return Temperature in degrees Celsius
 */
inline double from_decidegrees(int decidegrees) {
    return static_cast<double>(decidegrees) / 10.0;
}

// Percent Conversions (0.0-1.0 ratio → 0-100 integer)

/**
 * @brief Convert ratio (0.0-1.0) to percent integer (0-100)
 * @param ratio Value between 0.0 and 1.0
 * @return Percent as integer (0-100)
 *
 * Example: 0.75 → 75
 */
inline int to_percent(double ratio) {
    if (!std::isfinite(ratio))
        return 0;
    return static_cast<int>(std::round(ratio * 100.0));
}

// Length Conversions (centimillimeters = mm × 100)

/**
 * @brief Convert millimeters to centimillimeters (for 0.01mm precision)
 * @param mm Length in millimeters
 * @return Length in centimillimeters
 *
 * Example: 1.25mm → 125 centimillimeters
 */
inline int to_centimm(double mm) {
    if (!std::isfinite(mm))
        return 0;
    return static_cast<int>(mm * 100.0);
}

/**
 * @brief Convert centimillimeters back to millimeters
 * @param centimm Length in centimillimeters
 * @return Length in millimeters
 */
inline double from_centimm(int centimm) {
    return static_cast<double>(centimm) / 100.0;
}

} // namespace helix::units
