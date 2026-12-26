// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file core/breakpoint.h
 * @brief Responsive breakpoint definitions used across the UI
 *
 * Single source of truth for breakpoint enums and narrow-axis thresholds.
 * Included through ui_breakpoint.h by grid_layout.h, theme_manager.h, and
 * directly by any code that needs to reason about responsive breakpoints
 * without pulling in the full theme system.
 */

#pragma once

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <iterator>

// Screen size presets for CLI (-s flag) — named to match responsive breakpoints
#define UI_SCREEN_MICRO_W 480
#define UI_SCREEN_MICRO_H 272
#define UI_SCREEN_TINY_W 480
#define UI_SCREEN_TINY_H 320
#define UI_SCREEN_SMALL_W 480
#define UI_SCREEN_SMALL_H 400
#define UI_SCREEN_MEDIUM_W 800
#define UI_SCREEN_MEDIUM_H 480
#define UI_SCREEN_LARGE_W 1024
#define UI_SCREEN_LARGE_H 600
#define UI_SCREEN_XLARGE_W 1280
#define UI_SCREEN_XLARGE_H 720

namespace helix {

/// XML name of the int subject the theme publishes the display's tier on. It
/// holds a UiBreakpoint; services below the UI read it by this name.
constexpr const char* kBreakpointSubjectName = "ui_breakpoint";

/// Breakpoint tiers — used everywhere instead of magic integers.
/// Selected from the NARROW axis — min(width, height), what responsive_dimension()
/// returns — not from the height. On landscape the narrow axis is usually the
/// height; on portrait it is the width, so a 320x1480 panel classifies from 320.
/// Underlying integer values are stored in the ui_breakpoint LVGL subject
/// (kBreakpointSubjectName) and referenced from XML via bind_flag_if_eq
/// ref_value — do not renumber.
enum class UiBreakpoint : int32_t {
    Micro = 0,   // narrow axis ≤ 300  — 480x272, 532x300
    Tiny = 1,    // narrow axis ≤ 390  — 480x320
    Small = 2,   // narrow axis ≤ 460  — 480x400, 1920x440
    Medium = 3,  // narrow axis ≤ 550  — 800x480
    Large = 4,   // narrow axis ≤ 700  — 1024x600
    XLarge = 5,  // narrow axis ≤ 1000 — 1280x720, 1024x768
    XXLarge = 6, // narrow axis > 1000 — 1440p, 4K
};

/// Narrow-axis thresholds (max inclusive for each breakpoint)
#define UI_BREAKPOINT_MICRO_MAX 300  // ≤300 → MICRO (480x272, 532x300)
#define UI_BREAKPOINT_TINY_MAX 390   // 301-390 → TINY (480x320)
#define UI_BREAKPOINT_SMALL_MAX 460  // 391-460 → SMALL (480x400, 1920x440)
#define UI_BREAKPOINT_MEDIUM_MAX 550 // 461-550 → MEDIUM (800x480)
#define UI_BREAKPOINT_LARGE_MAX 700  // 551-700 → LARGE (1024x600)
#define UI_BREAKPOINT_XLARGE_MAX                                                                   \
    1000 // 701-1000 → XLARGE
         // >1000 → XXLARGE (1440p, 4K)

/// Convert a UiBreakpoint enum to its underlying integer index (for array access).
constexpr inline int32_t to_int(UiBreakpoint bp) {
    return static_cast<int32_t>(bp);
}

/// Classify a resolution (pixels on the axis the design must fit content into —
/// typically responsive_dimension(display), the cramped axis) into its tier.
/// This is the single canonical breakpoint ladder; callers that need a tier from
/// a resolution use this rather than hand-rolling `if (res <= UI_BREAKPOINT_X)`
/// chains. Distinct from as_breakpoint(), which clamps a stored enum index.
constexpr inline UiBreakpoint breakpoint_for(int32_t resolution) {
    if (resolution <= UI_BREAKPOINT_MICRO_MAX)
        return UiBreakpoint::Micro;
    if (resolution <= UI_BREAKPOINT_TINY_MAX)
        return UiBreakpoint::Tiny;
    if (resolution <= UI_BREAKPOINT_SMALL_MAX)
        return UiBreakpoint::Small;
    if (resolution <= UI_BREAKPOINT_MEDIUM_MAX)
        return UiBreakpoint::Medium;
    if (resolution <= UI_BREAKPOINT_LARGE_MAX)
        return UiBreakpoint::Large;
    if (resolution <= UI_BREAKPOINT_XLARGE_MAX)
        return UiBreakpoint::XLarge;
    return UiBreakpoint::XXLarge;
}

/// Select one value per breakpoint tier. Pass all seven values cramped→roomy
/// (micro…xxlarge); returns the one matching `bp`. Use it instead of hand-rolled
/// `if (res <= UI_BREAKPOINT_X) v = a; else if …` chains, so the tier boundaries
/// live in exactly one place (breakpoint_for). Works for
/// ints, strings (literals decay to const char*), or any copyable T.
template <typename T>
constexpr T responsive_pick(UiBreakpoint bp, T micro, T tiny, T small, T medium, T large, T xlarge,
                            T xxlarge) {
    switch (bp) {
    case UiBreakpoint::Micro:
        return micro;
    case UiBreakpoint::Tiny:
        return tiny;
    case UiBreakpoint::Small:
        return small;
    case UiBreakpoint::Medium:
        return medium;
    case UiBreakpoint::Large:
        return large;
    case UiBreakpoint::XLarge:
        return xlarge;
    case UiBreakpoint::XXLarge:
        return xxlarge;
    }
    return xxlarge;
}

/// Convert a raw integer to a UiBreakpoint (clamped to valid range [Micro, XXLarge]).
/// Safe for use with lv_subject_get_int() results from the ui_breakpoint subject.
inline UiBreakpoint as_breakpoint(int32_t raw) {
    constexpr int32_t min = to_int(UiBreakpoint::Micro);
    constexpr int32_t max = to_int(UiBreakpoint::XXLarge);

    raw = std::clamp(raw, min, max);
    return static_cast<UiBreakpoint>(raw);
}

/// Lowercase names of the breakpoints, indexed by their int value.
inline constexpr const char* kBreakpointNames[] = {"micro", "tiny",   "small",  "medium",
                                                   "large", "xlarge", "xxlarge"};
static_assert(std::size(kBreakpointNames) == to_int(UiBreakpoint::XXLarge) + 1);

/// Parse a lowercase breakpoint name ("micro" | "tiny" | "small" | "medium" |
/// "large" | "xlarge" | "xxlarge") into its UiBreakpoint int. Returns -1 for
/// nullptr, empty, or unrecognized input — callers use that as a "not set"
/// sentinel (e.g. XML props that default to ""). String-input helper for the
/// XML widget layer; the C++ enum is already sufficient for in-code use.
inline int breakpoint_from_name(const char* s) {
    if (!s || s[0] == '\0')
        return -1;
    for (size_t i = 0; i < std::size(kBreakpointNames); ++i) {
        if (std::strcmp(s, kBreakpointNames[i]) == 0)
            return static_cast<int>(i);
    }
    return -1;
}

/// The lowercase name breakpoint_from_name() parses back to @p bp.
constexpr const char* breakpoint_name(UiBreakpoint bp) {
    return kBreakpointNames[to_int(bp)];
}

} // namespace helix
