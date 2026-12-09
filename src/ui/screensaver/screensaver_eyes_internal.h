// SPDX-License-Identifier: GPL-3.0-or-later

// Private to the Eyes simulation: the constants and shape helpers its .cpp files share.

#pragma once

#include "screensaver_eyes_sim.h"

#include <algorithm>
#include <cmath>
#include <limits>

namespace helix::ui::eyes_detail {

constexpr Rgb kBackground{16, 20, 36};
constexpr Rgb kSclera{244, 242, 236};
constexpr Rgb kInk{14, 12, 20};
/// Brows and lashes stand on the dark background, so they are drawn light.
constexpr Rgb kHair{222, 216, 238};
constexpr Rgb kLid{214, 208, 226};
constexpr Rgb kGlossBody{22, 20, 32};
constexpr Rgb kGlossLid{74, 70, 98};
constexpr Rgb kHighlight{255, 255, 255};
constexpr Rgb kHeart{232, 52, 84};
constexpr Rgb kTear{124, 192, 255};

constexpr float kTwoPi = 6.28318530718f;
constexpr uint64_t kNever = std::numeric_limits<uint64_t>::max();

/// Room, in style units, the brows and the lashes take above the shape's top.
constexpr float kBrowRoom = 0.8f;
constexpr float kLashRoom = 0.4f;
/// Room, in style units, the outline takes around the shape in the scale's fit.
constexpr float kOutlineRoom = 0.08f;
/// Room, in style units, a teary eye keeps below its shape for the tear to roll down.
constexpr float kTearRoom = 0.65f;

/// Most behavior steps one frame runs; a longer stall drops the rest.
constexpr uint32_t kMaxStepsPerFrame = 200;
/// A glare's brows snap down this fast.
constexpr uint32_t kGlareEaseMs = 70;
/// A wink: the lid closes, stays shut, then opens.
constexpr uint32_t kWinkCloseMs = 90;
constexpr uint32_t kWinkShutMs = 160;
constexpr uint32_t kWinkOpenMs = 120;
/// A doze: the lids droop, snap open, droop again, then close fully and open.
constexpr uint32_t kDozeDroopMs = 1600;
constexpr uint32_t kDozeSnapMs = 90;
constexpr uint32_t kDozeDroop2Ms = 1500;
constexpr uint32_t kDozeBlinkMs = 260;
constexpr uint32_t kDozeMs = kDozeDroopMs + kDozeSnapMs + kDozeDroop2Ms + kDozeBlinkMs;
/// A tear takes this long to roll from the lower lid down the cheek.
constexpr uint32_t kTearMs = 1800;
/// A teary lower lid wobbles with this period and depth.
constexpr uint32_t kWobbleMs = 650;
constexpr float kWobbleDepth = 0.05f;
/// A spiral pupil turns once in this long.
constexpr uint32_t kSpiralTurnMs = 1400;
/// Most areas one frame repaints.
constexpr size_t kMaxDirtyAreas = 8;
/// Field distances are stored in eighths of a px.
constexpr float kFieldUnit = 8.0f;
/// A cross-eyed beat turns each eye this far toward the nose, in gaze units.
constexpr float kCrossReach = 0.85f;

/// Each expression's change to the style's own pose.
constexpr EyesPose kExpressionPoses[kEyesExpressionCount] = {
    {0.0f, 0.0f, 0.0f, 0.0f, 0.0f},    // NEUTRAL
    {0.25f, 0.3f, 0.0f, -0.3f, 0.3f},  // SQUINT
    {-1.0f, -1.0f, 0.0f, 1.0f, -0.2f}, // SURPRISE
    {0.15f, 0.0f, 0.4f, -0.3f, 1.0f},  // ANGRY
    {0.15f, 0.0f, -0.4f, 0.2f, -1.0f}, // SAD
    {0.45f, 0.05f, 0.0f, -0.2f, 0.0f}, // SLEEPY
    {0.0f, 0.5f, 0.0f, 0.3f, 0.0f},    // HAPPY
    {-1.0f, -1.0f, 0.0f, 0.4f, 0.0f},  // WIDEN
};

inline float len2(float x, float y) {
    return std::sqrt(x * x + y * y);
}

inline float lerpf(float a, float b, float t) {
    return a + (b - a) * t;
}

inline EyesPose lerp_pose(const EyesPose& a, const EyesPose& b, float t) {
    return {lerpf(a.upper, b.upper, t), lerpf(a.lower, b.lower, t), lerpf(a.slant, b.slant, t),
            lerpf(a.brow_raise, b.brow_raise, t), lerpf(a.brow_tilt, b.brow_tilt, t)};
}

/// Units the style's drawn pair takes above its shapes' tops.
inline float room_above(const EyesStyle& s) {
    return s.brows ? kBrowRoom : (s.lashes ? kLashRoom : 0.0f);
}

/// Units the style's drawn pair takes below its shapes' bottoms.
inline float room_below(const EyesStyle& s) {
    return s.teary ? kTearRoom : 0.0f;
}

/// Declared here, defined in screensaver_eyes_geom.cpp.
float segment_distance(float x, float y, float ax, float ay);
float arc_glyph_distance(float x, float y, float rx, float ry);
float cross_glyph_distance(float x, float y, float rx, float ry);
float heart_distance(float x, float y, float rad);
float spiral_distance(float x, float y, float rad, float turn);
float gaze_spread_px(const EyesStyle& s, float r);
float gaze_reach_px(const EyesStyle& s, float r);

/// The lid lines of one eye in its own coordinates: x from the center, positive toward the
/// nose when multiplied by `inner`. A blink brings both lids to a crease at `meet`: the upper
/// lid all the way down, the lower lid up from wherever it sits below the crease.
struct LidGeom {
    float a_u;   ///< the upper lid's height at the center before the blink pulls it down
    float s_u;   ///< its slope toward the nose
    float b;     ///< the blink, 0 open to 1 shut
    float yl0;   ///< the lower lid's height at the center before the blink
    float c_l;   ///< the lower lid's bow
    float meet;  ///< height of the crease the lids close on
    float inner; ///< +1 when +x points at the nose, -1 otherwise

    /// The lower lid's height and slope at `x`.
    float lower_y(float x, float* slope = nullptr) const {
        const float rest = yl0 + c_l * x * x;
        if (rest <= meet) {
            if (slope != nullptr) {
                *slope = 2.0f * c_l * x;
            }
            return rest;
        }
        if (slope != nullptr) {
            *slope = (1.0f - b) * 2.0f * c_l * x;
        }
        return rest + (meet - rest) * b;
    }
    /// The upper lid's height and slope at `x`, never below the lower lid.
    float upper_y(float x, float* slope = nullptr) const {
        float low_slope = 0.0f;
        const float low = lower_y(x, &low_slope);
        const float blended = (1.0f - b) * (a_u + s_u * inner * x) + b * low;
        if (blended >= low) {
            if (slope != nullptr) {
                *slope = low_slope;
            }
            return low;
        }
        if (slope != nullptr) {
            *slope = (1.0f - b) * s_u * inner + b * low_slope;
        }
        return blended;
    }
    /// Signed distance to the upper lid line, negative above it (inside the lid).
    float upper_d(float x, float y) const {
        float slope = 0.0f;
        const float yu = upper_y(x, &slope);
        return (y - yu) / std::sqrt(1.0f + slope * slope);
    }
    /// Signed distance to the lower lid line, negative below it (inside the lid).
    float lower_d(float x, float y) const {
        float slope = 0.0f;
        const float yl = lower_y(x, &slope);
        return (yl - y) / std::sqrt(1.0f + slope * slope);
    }
};

LidGeom lid_geom(const EyesStyle& s, float r, const EyesPose& pose, float blink, float inner);
DirtyRect box_round(float cx, float cy, float rx, float ry);
DirtyRect intersect(const DirtyRect& a, const DirtyRect& b);

} // namespace helix::ui::eyes_detail

namespace helix::ui {
using namespace eyes_detail;
} // namespace helix::ui
