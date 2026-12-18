// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// A printed part described as boxes, for a generator that knows its part
// exactly (a calibration print) to hand to whatever draws it. Plain data, so
// generators that also build for ESP32 can describe their part.

#include <algorithm>
#include <vector>

namespace helix::shape {

/// An axis-aligned box in gcode space, mm. Min corner first.
struct Box {
    float x0 = 0.0f;
    float y0 = 0.0f;
    float z0 = 0.0f;
    float x1 = 0.0f;
    float y1 = 0.0f;
    float z1 = 0.0f;
};

/// The four walls of a hollow square centered on (cx, cy): outer half-width
/// @p outer_half, inner @p inner_half, from z0 to z1. The walls do not overlap;
/// an inner half of 0 or less gives one solid box.
inline void add_square_ring(std::vector<Box>& out, float cx, float cy, float outer_half,
                            float inner_half, float z0, float z1) {
    if (outer_half <= 0.0f || z1 <= z0) {
        return;
    }
    const float o = outer_half;
    if (inner_half <= 0.0f) {
        out.push_back({cx - o, cy - o, z0, cx + o, cy + o, z1});
        return;
    }
    const float i = std::min(inner_half, outer_half);
    // Front and back walls span the full width; the sides fit between them.
    out.push_back({cx - o, cy - o, z0, cx + o, cy - i, z1});
    out.push_back({cx - o, cy + i, z0, cx + o, cy + o, z1});
    out.push_back({cx - o, cy - i, z0, cx - i, cy + i, z1});
    out.push_back({cx + i, cy - i, z0, cx + o, cy + i, z1});
}

} // namespace helix::shape
