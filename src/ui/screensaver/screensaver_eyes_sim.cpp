// SPDX-License-Identifier: GPL-3.0-or-later

#include "screensaver_eyes_sim.h"

#include "screensaver_pixel_writer.h"

#include <algorithm>
#include <cmath>
#include <limits>

namespace helix::ui {

using screensaver::random_below;
using screensaver::random_between;
using screensaver::random_int;
using screensaver::smoothstep01;
using screensaver::unit_random;

namespace {

constexpr Rgb kBackground{16, 20, 36};
constexpr Rgb kSclera{244, 242, 236};
constexpr Rgb kInk{14, 12, 20};
/// Brows and lashes stand on the dark background, so they are drawn light.
constexpr Rgb kHair{222, 216, 238};
constexpr Rgb kLid{214, 208, 226};
constexpr Rgb kGlossBody{22, 20, 32};
constexpr Rgb kGlossLid{74, 70, 98};
constexpr Rgb kHighlight{255, 255, 255};
constexpr Rgb kSparkle{255, 196, 56};
constexpr Rgb kSparkleCore{255, 244, 200};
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
/// A star pupil twinkles, and a spiral turns once, in this long.
constexpr uint32_t kStarTwinkleMs = 900;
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

float len2(float x, float y) {
    return std::sqrt(x * x + y * y);
}

float lerpf(float a, float b, float t) {
    return a + (b - a) * t;
}

EyesPose lerp_pose(const EyesPose& a, const EyesPose& b, float t) {
    return {lerpf(a.upper, b.upper, t), lerpf(a.lower, b.lower, t), lerpf(a.slant, b.slant, t),
            lerpf(a.brow_raise, b.brow_raise, t), lerpf(a.brow_tilt, b.brow_tilt, t)};
}

/// Units the style's drawn pair takes above its shapes' tops.
float room_above(const EyesStyle& s) {
    return s.brows ? kBrowRoom : (s.lashes ? kLashRoom : 0.0f);
}

/// Units the style's drawn pair takes below its shapes' bottoms.
float room_below(const EyesStyle& s) {
    return s.teary ? kTearRoom : 0.0f;
}

/// Distance from (x, y) to the segment from -(ax, ay) to (ax, ay).
float segment_distance(float x, float y, float ax, float ay) {
    const float l2 = ax * ax + ay * ay;
    const float t = std::clamp((x * ax + y * ay) / l2, -1.0f, 1.0f);
    return len2(x - t * ax, y - t * ay);
}

/// A closed, smiling eye: a stroke `t` wide along an arc from (+-ax, ye) up to (0, apex).
float arc_glyph_distance(float x, float y, float rx, float ry) {
    const float t = 0.36f * ry;
    const float ax = 0.92f * rx - 0.5f * t;
    const float ye = 0.4f * ry;
    const float apex = -0.45f * ry;
    const float h = ye - apex;
    const float rad = (ax * ax + h * h) / (2.0f * h);
    const float cy = apex + rad;
    const float l = len2(x, y - cy);
    float d = 0.0f;
    if (l > 1e-4f && cy + rad * (y - cy) / l <= ye) {
        d = std::fabs(l - rad);
    } else {
        d = std::min(len2(x - ax, y - ye), len2(x + ax, y - ye));
    }
    return d - 0.5f * t;
}

/// An X: two strokes crossing at the center, reaching `a` along each axis.
float cross_glyph_distance(float x, float y, float rx, float ry) {
    const float m = std::min(rx, ry);
    const float a = 0.72f * m;
    const float t = 0.34f * m;
    return std::min(segment_distance(x, y, a, a), segment_distance(x, y, a, -a)) - 0.5f * t;
}

/// A heart about `rad` px from its middle to its edge, point down.
float heart_distance(float x, float y, float rad) {
    // The lobes reach 0.674 of the unit heart from its middle at (0, 0.55).
    const float sc = rad / 0.68f;
    const float px = std::fabs(x) / sc;
    const float py = 0.55f - y / sc;
    float d = 0.0f;
    if (px + py > 1.0f) {
        d = len2(px - 0.25f, py - 0.75f) - 0.35355339f;
    } else {
        const float m = 0.5f * std::max(px + py, 0.0f);
        const float a = (px * px) + (py - 1.0f) * (py - 1.0f);
        const float b = (px - m) * (px - m) + (py - m) * (py - m);
        d = std::sqrt(std::min(a, b)) * (px - py > 0.0f ? 1.0f : -1.0f);
    }
    return d * sc;
}

/// A spiral stroke inside a disc of `rad` px, turned by `turn` radians.
float spiral_distance(float x, float y, float rad, float turn) {
    const float gap = rad / 2.3f;
    const float rho = len2(x, y);
    float phi = std::atan2(y, x) - turn;
    phi -= std::floor(phi / 6.28318530718f) * 6.28318530718f;
    const float u = rho / gap - phi / 6.28318530718f;
    const float frac = u - std::floor(u);
    const float line = std::min(frac, 1.0f - frac) * gap - 0.17f * gap;
    return std::max(line, rho - rad);
}

/// Radius of what the gaze carries: the iris or pupil, or a glossy eye's highlight spread.
float gaze_spread_px(const EyesStyle& s, float r) {
    return s.glossy ? 0.55f * s.rx * r : std::max(s.iris_r, s.pupil_r) * r;
}

/// Reach, in px, of the gaze-carried drawing around the pupil center.
float gaze_reach_px(const EyesStyle& s, float r) {
    const float spread = gaze_spread_px(s, r);
    return s.glossy ? 0.45f * spread + s.highlight_r * r : spread;
}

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

LidGeom lid_geom(const EyesStyle& s, float r, const EyesPose& pose, float blink, float inner) {
    const float rx = s.rx * r;
    const float ry = s.ry * r;
    const float ow = eyes_outline_px(r);
    LidGeom g{};
    g.b = blink;
    g.inner = inner;
    g.yl0 = (ry + ow) * (1.0f - pose.lower);
    g.c_l = pose.lower * 0.35f * ry / (rx * rx);
    g.meet = 0.4f * ry;
    g.a_u = lerpf(-ry - ow, g.yl0, pose.upper);
    g.s_u = pose.slant * ry / rx;
    return g;
}

/// The 4-point sparkle's distance: two diamonds crossed, arms `len` px long and `waist` of it
/// wide at the middle.
float sparkle_distance(float x, float y, float len, float waist = 0.22f) {
    const float w0 = waist * len;
    const float k = w0 / len;
    const float norm = std::sqrt(1.0f + k * k);
    const float ax = std::fabs(x);
    const float ay = std::fabs(y);
    return std::min(ay + k * ax - w0, ax + k * ay - w0) / norm;
}

DirtyRect box_round(float cx, float cy, float rx, float ry) {
    return {static_cast<int32_t>(std::floor(cx - rx)), static_cast<int32_t>(std::floor(cy - ry)),
            static_cast<int32_t>(std::ceil(cx + rx)), static_cast<int32_t>(std::ceil(cy + ry))};
}

DirtyRect intersect(const DirtyRect& a, const DirtyRect& b) {
    const DirtyRect c{std::max(a.x1, b.x1), std::max(a.y1, b.y1), std::min(a.x2, b.x2),
                      std::min(a.y2, b.y2)};
    return c.empty() ? DirtyRect{} : c;
}

} // namespace

float eyes_outline_px(float r) {
    return std::max(2.0f, 0.055f * r);
}

float eyes_scale(const EyesStyle& style, int32_t w, int32_t h) {
    const float width_units = style.sep + 2.0f * (style.rx + kOutlineRoom);
    const float height_units =
        2.0f * style.ry + room_above(style) + room_below(style) + kOutlineRoom;
    return std::max(1.0f, std::min(static_cast<float>(w) * kEyesWidthShare / width_units,
                                   static_cast<float>(h) * kEyesHeightShare / height_units));
}

float eye_shape_distance(const EyesStyle& style, float r, float x, float y) {
    const float rx = style.rx * r;
    const float ry = style.ry * r;
    switch (style.shape) {
    case EyeShape::PILL: {
        const float qx = std::max(std::fabs(x) - std::max(rx - ry, 0.0f), 0.0f);
        return len2(qx, y) - ry;
    }
    case EyeShape::ALMOND: {
        // Two circles through both points (+-rx, 0), one reaching up to -ry, one down to ry.
        const float k = (rx * rx - ry * ry) / (2.0f * ry);
        const float rad = k + ry;
        return std::max(len2(x, y - k) - rad, len2(x, y + k) - rad);
    }
    case EyeShape::CUP:
        // A deep oval reaching down to ry, cut flat at -ry.
        return std::max(ellipse_distance(x, y + 0.6f * ry, rx, 1.6f * ry), -ry - y);
    case EyeShape::ARC:
        return arc_glyph_distance(x, y, rx, ry);
    case EyeShape::CROSS:
        return cross_glyph_distance(x, y, rx, ry);
    case EyeShape::ELLIPSE:
    default:
        return ellipse_distance(x, y, rx, ry);
    }
}

float eyes_pupil_distance(const EyesStyle& style, float r, float x, float y, uint64_t t_ms) {
    const float rad = style.pupil_r * r;
    switch (style.pupil_kind) {
    case EyesPupil::HEART:
        return heart_distance(x, y, rad);
    case EyesPupil::STAR: {
        const float phase = static_cast<float>(t_ms % kStarTwinkleMs) / kStarTwinkleMs;
        const float twinkle = 0.5f + 0.5f * std::sin(6.28318530718f * phase);
        return sparkle_distance(x, y, rad * (0.8f + 0.2f * twinkle), 0.36f);
    }
    case EyesPupil::SPIRAL: {
        const float turn =
            6.28318530718f * static_cast<float>(t_ms % kSpiralTurnMs) / kSpiralTurnMs;
        return spiral_distance(x, y, rad, turn);
    }
    case EyesPupil::DISC:
    default:
        return len2(x, y) - rad;
    }
}

size_t eyes_next_style(std::minstd_rand& rng, size_t current, EyesMood mood) {
    // The `k`th style (from 0) that `ok` accepts, and how many it accepts.
    auto nth = [current](auto ok, int k) {
        for (size_t i = 0; i < kEyesStyleCount; i++) {
            if (i != current && ok(kEyesStyles[i]) && k-- == 0) {
                return i;
            }
        }
        return kEyesStyleCount;
    };
    auto count = [current](auto ok) {
        int n = 0;
        for (size_t i = 0; i < kEyesStyleCount; i++) {
            n += (i != current && ok(kEyesStyles[i])) ? 1 : 0;
        }
        return n;
    };
    auto pick = [&](auto ok) {
        const int n = count(ok);
        return n > 0 ? nth(ok, random_below(rng, n)) : kEyesStyleCount;
    };
    if (mood != EyesMood::CALM && random_below(rng, 100) < kEyesMoodBiasPct) {
        const size_t i = pick([mood](const EyesStyle& st) { return st.mood == mood; });
        if (i < kEyesStyleCount) {
            return i;
        }
    }
    size_t i = pick([](const EyesStyle&) { return true; });
    if (kEyesStyles[i].rare && random_below(rng, kEyesRareKeepOneIn) != 0) {
        i = pick([](const EyesStyle& st) { return !st.rare; });
    }
    return i;
}

float eyes_pupil_keep_px(const EyesStyle& style, float r) {
    const float core =
        style.glossy ? gaze_reach_px(style, r) : std::max(style.pupil_r, 0.7f * style.iris_r) * r;
    return core + eyes_outline_px(r) * 0.5f + 1.0f;
}

APt eyes_pupil_offset(const EyesStyle& style, float r, float gx, float gy) {
    const float m = len2(gx, gy);
    if (m < 1e-6f) {
        return {};
    }
    const float dx = gx / m;
    const float dy = gy / m;
    const float keep = eyes_pupil_keep_px(style, r);
    if (eye_shape_distance(style, r, 0.0f, 0.0f) > -keep) {
        return {};
    }
    float lo = 0.0f;
    float hi = std::max(style.rx, style.ry) * r;
    for (int i = 0; i < 16; i++) {
        const float mid = 0.5f * (lo + hi);
        if (eye_shape_distance(style, r, dx * mid, dy * mid) <= -keep) {
            lo = mid;
        } else {
            hi = mid;
        }
    }
    const float t = lo * std::min(m, 1.0f);
    return {dx * t, dy * t};
}

DirtyRect eyes_clock_box(int32_t w, int32_t h, EyesCorner corner) {
    const auto margin = static_cast<int32_t>(
        std::lround(kEyesClockMarginShare * static_cast<float>(std::min(w, h))));
    const auto bw = static_cast<int32_t>(std::lround(kEyesClockWidthShare * static_cast<float>(w)));
    const auto bh =
        static_cast<int32_t>(std::lround(kEyesClockHeightShare * static_cast<float>(h)));
    const bool bottom = corner == EyesCorner::BOTTOM_LEFT || corner == EyesCorner::BOTTOM_RIGHT;
    const int32_t x1 = eyes_corner_right(corner) ? w - margin - bw : margin;
    const int32_t y1 = bottom ? h - margin - bh : margin;
    return {x1, y1, x1 + bw - 1, y1 + bh - 1};
}

// ---------------------------------------------------------------------------------------------
// Setup

void EyesSim::init(const FrameTarget& frame, std::minstd_rand& rng, size_t level) {
    w_ = static_cast<int32_t>(frame.w);
    h_ = static_cast<int32_t>(frame.h);
    level_ = std::min(level, kEyesLevelCount - 1);
    pending_level_ = level_;
    now_ms_ = 0;
    steps_.reset();
    full_ = true;
    swaps_ = 0;

    // One field holds every style's shape, so a swap allocates nothing.
    size_t most = 0;
    for (const EyesStyle& s : kEyesStyles) {
        const float r = eyes_scale(s, w_, h_);
        const float ow = eyes_outline_px(r);
        const auto fw = static_cast<size_t>(std::ceil(s.rx * r + ow * 0.5f + 2.0f));
        const auto fh = static_cast<size_t>(std::ceil(s.ry * r + ow * 0.5f + 2.0f));
        most = std::max(most, 4 * fw * fh);
    }
    field_.reserve(most);

    corner_ = static_cast<EyesCorner>(random_below(rng, static_cast<int>(kEyesCornerCount)));
    apply_style(eyes_next_style(rng, kEyesStyleCount, mood_));
    side_ = random_below(rng, 2) == 0 ? 1.0f : -1.0f;
    place_pair(rng);
    swap_due_ms_ = static_cast<uint64_t>(random_int(rng, kEyesSwapMinMs, kEyesSwapMaxMs));

    blinking_ = false;
    swap_blink_ = false;
    swapped_ = false;
    double_pending_ = false;
    second_blink_ = false;
    next_blink_ms_ = static_cast<uint64_t>(random_int(rng, 800, 3000));
    next_group_ms_ = next_blink_ms_;

    expr_from_ = {};
    expr_to_ = EyesExpression::NEUTRAL;
    expr_start_ms_ = 0;
    expr_end_ms_ = kNever;
    expr_ease_ms_ = kExpressionEaseDefaultMs;
    queued_expr_ms_ = 0;
    next_expr_ms_ = static_cast<uint64_t>(random_int(rng, 3000, 7000));
    winking_ = false;
    dozing_ = false;
    beats_ = 0;
    last_beat_ = EyesBeat::NONE;
    tear_start_ms_ = kNever;
    next_tear_ms_ = static_cast<uint64_t>(random_int(rng, 800, 2500));

    move_count_ = 0;
    move_ = {style_bias_x(), kEyesStyles[style_].gaze_y, 0.0f, 0, 400, MoveKind::SACCADE, 1.0f};
    from_x_ = move_.x;
    from_y_ = move_.y;
    from_cross_ = 0.0f;
    move_start_ms_ = 0;

    for (Sparkle& s : sparkles_) {
        place_sparkle(s, rng);
    }
    drawn_ = Drawn{};
}

void EyesSim::apply_style(size_t style) {
    style_ = style;
    const EyesStyle& s = kEyesStyles[style_];
    r_ = eyes_scale(s, w_, h_);
    const float ow = eyes_outline_px(r_);
    fw_ = static_cast<int32_t>(std::ceil(s.rx * r_ + ow * 0.5f + 2.0f));
    fh_ = static_cast<int32_t>(std::ceil(s.ry * r_ + ow * 0.5f + 2.0f));
    ex_ = fw_;
    et_ = static_cast<int32_t>(std::ceil((s.ry + room_above(s)) * r_ + ow * 0.5f + 2.0f));
    eb_ = fh_ + static_cast<int32_t>(std::ceil(room_below(s) * r_));
    half_sep_ = static_cast<int32_t>(std::lround(s.sep * r_ * 0.5f));
    min_x_ = static_cast<float>(half_sep_ + ex_);
    max_x_ = static_cast<float>(w_ - half_sep_ - ex_);
    min_y_ = static_cast<float>(et_);
    max_y_ = static_cast<float>(h_ - eb_);
    if (min_x_ > max_x_) {
        min_x_ = max_x_ = static_cast<float>(w_ / 2);
    }
    // The pair keeps out of the clock's band, top or bottom; a frame too short for both gives
    // up the far edge rather than the clock.
    const DirtyRect clock = clock_box();
    const float gap = kEyesClockGapShare * static_cast<float>(std::min(w_, h_));
    const bool clock_top =
        clock_corner() == EyesCorner::TOP_LEFT || clock_corner() == EyesCorner::TOP_RIGHT;
    if (clock_top) {
        min_y_ = std::max(min_y_, static_cast<float>(clock.y2 + 1 + et_) + gap);
        max_y_ = std::max(max_y_, min_y_);
    } else {
        max_y_ = std::min(max_y_, static_cast<float>(clock.y1 - eb_) - gap);
        min_y_ = std::min(min_y_, max_y_);
    }

    // Where the shape's top edge is under each lash, found down the column from above.
    for (int i = 0; i < 3; i++) {
        const float x = static_cast<float>(i - 1) * 0.5f * s.rx * r_;
        float lo = -2.0f * s.ry * r_ - 2.0f;
        float hi = 0.0f;
        for (int k = 0; k < 16; k++) {
            const float mid = 0.5f * (lo + hi);
            if (eye_shape_distance(s, r_, x, mid) > 0.0f) {
                lo = mid;
            } else {
                hi = mid;
            }
        }
        lash_top_[static_cast<size_t>(i)] = hi;
    }
    build_field();
}

void EyesSim::build_field() {
    const EyesStyle& s = kEyesStyles[style_];
    const int32_t fw2 = 2 * fw_;
    const int32_t fh2 = 2 * fh_;
    field_.assign(static_cast<size_t>(fw2) * static_cast<size_t>(fh2), 0);
    for (int32_t j = 0; j < fh2; j++) {
        const float y = static_cast<float>(j - fh_) + 0.5f;
        for (int32_t i = 0; i < fw2; i++) {
            const float x = static_cast<float>(i - fw_) + 0.5f;
            const float d = eye_shape_distance(s, r_, x, y) * kFieldUnit;
            field_[static_cast<size_t>(j) * static_cast<size_t>(fw2) + static_cast<size_t>(i)] =
                static_cast<int8_t>(std::clamp(std::lround(d), -127L, 127L));
        }
    }
}

void EyesSim::place_pair(std::minstd_rand& rng) {
    pos_x_ = random_between(rng, min_x_, max_x_);
    pos_y_ = random_between(rng, min_y_, max_y_);
    rest_x_ = pos_x_;
    rest_y_ = pos_y_;
    const float heading = random_between(rng, 0.0f, kTwoPi);
    const float speed = kEyesDriftPerS * r_;
    vel_x_ = speed * std::cos(heading);
    vel_y_ = speed * std::sin(heading);
}

void EyesSim::place_sparkle(Sparkle& s, std::minstd_rand& rng) {
    s.start_ms = now_ms_ + static_cast<uint64_t>(random_int(rng, 200, 1500));
    s.life_ms = static_cast<uint32_t>(random_int(rng, 1200, 2400));
    s.size = random_between(rng, 0.14f, 0.26f) * r_;
    const float reach_x = static_cast<float>(half_sep_ + ex_) + 0.7f * r_;
    const float top = static_cast<float>(et_) + 0.5f * r_;
    const float bottom = static_cast<float>(eb_) + 0.5f * r_;
    s.placed = false;
    for (int tries = 0; tries < 6; tries++) {
        const float dx = random_between(rng, -reach_x, reach_x);
        const float dy = random_between(rng, -top, bottom);
        bool clear = true;
        for (const float cx : {static_cast<float>(-half_sep_), static_cast<float>(half_sep_)}) {
            const float m = s.size;
            if (dx > cx - static_cast<float>(ex_) - m && dx < cx + static_cast<float>(ex_) + m &&
                dy > -static_cast<float>(et_) - m && dy < static_cast<float>(eb_) + m) {
                clear = false;
            }
        }
        if (clear) {
            s.dx = dx;
            s.dy = dy;
            s.placed = true;
            return;
        }
    }
}

void EyesSim::request_level(size_t level) {
    pending_level_ = std::min(level, kEyesLevelCount - 1);
}

size_t EyesSim::heap_bytes() const {
    return field_.capacity() * sizeof(int8_t);
}

void EyesSim::clear() {
    *this = EyesSim{};
}

// ---------------------------------------------------------------------------------------------
// Behavior

float EyesSim::style_bias_x() const {
    return kEyesStyles[style_].gaze_x * side_;
}

void EyesSim::push_move(const GazeMove& m) {
    if (move_count_ < kMaxMoves) {
        moves_[move_count_++] = m;
    }
}

void EyesSim::begin_next_move() {
    const APt g = gaze_at();
    from_cross_ = cross_at();
    from_x_ = g.x;
    from_y_ = g.y;
    move_ = moves_[0];
    std::copy(moves_.begin() + 1, moves_.begin() + static_cast<std::ptrdiff_t>(move_count_),
              moves_.begin());
    move_count_--;
    if (move_.kind == MoveKind::CIRCLE) {
        move_.x = from_x_;
        move_.y = from_y_;
    }
    move_start_ms_ = now_ms_;
}

void EyesSim::start_expression(EyesExpression e, uint32_t hold_ms, uint32_t ease_ms) {
    expr_from_ = expression_delta();
    expr_to_ = e;
    expr_start_ms_ = now_ms_;
    expr_ease_ms_ = ease_ms;
    expr_end_ms_ = e == EyesExpression::NEUTRAL ? kNever : now_ms_ + ease_ms + hold_ms;
}

void EyesSim::queue_expression(EyesExpression e, uint32_t after_ms, uint32_t hold_ms) {
    queued_expr_ = e;
    queued_expr_ms_ = now_ms_ + after_ms;
    queued_hold_ms_ = hold_ms;
}

void EyesSim::start_beat(EyesBeat beat, std::minstd_rand& rng) {
    const float side = random_below(rng, 2) == 0 ? 1.0f : -1.0f;
    uint32_t length = 0;
    switch (beat) {
    case EyesBeat::WINK: {
        winking_ = true;
        wink_eye_ = static_cast<size_t>(random_below(rng, 2));
        wink_start_ms_ = now_ms_;
        push_move({0.25f * side, 0.0f, 0.0f, 80, 900, MoveKind::SACCADE, 1.0f});
        length = 1000;
        break;
    }
    case EyesBeat::ROLL:
        push_move({0.85f * side, -0.45f, 0.0f, 200, 0, MoveKind::SMOOTH, 1.0f});
        push_move({0.0f, -0.95f, 0.0f, 180, 0, MoveKind::SMOOTH, 1.0f});
        push_move({-0.85f * side, -0.45f, 0.0f, 180, 0, MoveKind::SMOOTH, 1.0f});
        push_move({-0.4f * side, 0.15f, 0.0f, 260, 1500, MoveKind::SMOOTH, 1.0f});
        queue_expression(EyesExpression::SLEEPY, 820, 1100);
        length = 2400;
        break;
    case EyesBeat::DOZE:
        dozing_ = true;
        doze_start_ms_ = now_ms_;
        push_move({0.0f, 0.2f, 0.0f, 300, kDozeMs, MoveKind::SMOOTH, 1.0f});
        length = kDozeMs + 300;
        break;
    case EyesBeat::GLARE:
        push_move({0.0f, 0.0f, 0.0f, 60, 1100, MoveKind::SACCADE, 1.0f});
        start_expression(EyesExpression::ANGRY, 1000, kGlareEaseMs);
        length = 1200;
        break;
    case EyesBeat::LOOK_AT_YOU:
        push_move({-0.9f, 0.0f, 0.0f, 90, 350, MoveKind::SACCADE, 1.0f});
        push_move({0.9f, 0.0f, 0.0f, 100, 350, MoveKind::SACCADE, 1.0f});
        push_move({0.0f, 0.0f, 0.0f, 90, 1400, MoveKind::SACCADE, 1.0f});
        queue_expression(EyesExpression::WIDEN, 980, 1000);
        length = 2400;
        break;
    case EyesBeat::NONE:
        return;
    }
    last_beat_ = beat;
    beats_++;
    // No random expression lands on top of a beat.
    next_expr_ms_ = std::max(next_expr_ms_, now_ms_ + length + 500);
}

void EyesSim::plan_behavior(std::minstd_rand& rng) {
    const float bx = style_bias_x();
    const float by = kEyesStyles[style_].gaze_y;
    // A random point of the gaze disc, pulled toward the style's bias.
    auto target = [&](float spread) {
        const float a = random_between(rng, 0.0f, kTwoPi);
        const float m = std::sqrt(unit_random(rng)) * spread;
        return APt{std::clamp(bx + m * std::cos(a) * (1.0f - 0.6f * std::fabs(bx)), -1.0f, 1.0f),
                   std::clamp(by + m * std::sin(a) * (1.0f - 0.6f * std::fabs(by)), -1.0f, 1.0f)};
    };
    auto saccade_ms = [&](APt to) {
        const APt from = moves_last_target();
        return static_cast<uint32_t>(30.0f + 40.0f * len2(to.x - from.x, to.y - from.y));
    };
    const float side = random_below(rng, 2) == 0 ? 1.0f : -1.0f;
    const int roll = random_below(rng, 100);
    if (roll >= 75) {
        // A beat: a wink, an eye roll, a doze, a glare or a look at the viewer.
        static constexpr EyesBeat kBeats[] = {
            EyesBeat::WINK,        EyesBeat::WINK,       EyesBeat::ROLL,  EyesBeat::ROLL,
            EyesBeat::DOZE,        EyesBeat::GLARE,      EyesBeat::GLARE, EyesBeat::LOOK_AT_YOU,
            EyesBeat::LOOK_AT_YOU, EyesBeat::LOOK_AT_YOU};
        start_beat(kBeats[random_below(rng, static_cast<int>(std::size(kBeats)))], rng);
    } else if (roll < 42) {
        // Look somewhere, and hold with a microsaccade or two.
        const APt t = target(0.95f);
        const uint32_t hold = static_cast<uint32_t>(random_int(rng, 500, 1800));
        const int micro = random_int(rng, 0, 2);
        const uint32_t part = hold / static_cast<uint32_t>(micro + 1);
        push_move({t.x, t.y, 0.0f, saccade_ms(t), part, MoveKind::SACCADE, 1.0f});
        for (int i = 0; i < micro; i++) {
            const float jx = random_between(rng, -0.06f, 0.06f);
            const float jy = random_between(rng, -0.06f, 0.06f);
            push_move({std::clamp(t.x + jx, -1.0f, 1.0f), std::clamp(t.y + jy, -1.0f, 1.0f), 0.0f,
                       25, part, MoveKind::SACCADE, 1.0f});
        }
    } else if (roll < 50) {
        // Rest near the middle.
        const APt t = target(0.25f);
        push_move({t.x, t.y, 0.0f, saccade_ms(t),
                   static_cast<uint32_t>(random_int(rng, 1000, 2500)), MoveKind::SACCADE, 1.0f});
    } else if (roll < 58) {
        // A slow, suspicious side-eye.
        const float y = random_between(rng, -0.15f, 0.2f);
        const auto slide = static_cast<uint32_t>(random_int(rng, 700, 1100));
        const auto hold = static_cast<uint32_t>(random_int(rng, 1200, 2000));
        push_move({side, y, 0.0f, slide, hold, MoveKind::SMOOTH, 1.0f});
        const APt back = target(0.3f);
        push_move({back.x, back.y, 0.0f, 60, 400, MoveKind::SACCADE, 1.0f});
        start_expression(EyesExpression::SQUINT, slide + hold - kExpressionEaseDefaultMs);
    } else if (roll < 65) {
        // A double-take: glance, back, glance again and stare.
        const APt a{0.95f * side, random_between(rng, -0.2f, 0.2f)};
        push_move({a.x, a.y, 0.0f, saccade_ms(a), 220, MoveKind::SACCADE, 1.0f});
        push_move({bx, by, 0.0f, 70, 320, MoveKind::SACCADE, 1.0f});
        push_move({a.x, a.y, 0.0f, 70, 1100, MoveKind::SACCADE, 1.0f});
        start_expression(EyesExpression::SURPRISE, 1500);
    } else if (roll < 73) {
        // Look around in a circle, from wherever it starts.
        const float a0 = random_between(rng, 0.0f, kTwoPi);
        const APt start{0.9f * std::cos(a0), 0.9f * std::sin(a0)};
        push_move({start.x, start.y, 0.0f, saccade_ms(start), 120, MoveKind::SACCADE, 1.0f});
        push_move({0.0f, 0.0f, 0.0f, static_cast<uint32_t>(random_int(rng, 1400, 2000)), 300,
                   MoveKind::CIRCLE, side});
    } else {
        // Cross-eyed for a beat.
        push_move({0.0f, 0.15f, 1.0f, 120, 900, MoveKind::SACCADE, 1.0f});
        const APt t = target(0.5f);
        push_move({t.x, t.y, 0.0f, 120, 600, MoveKind::SACCADE, 1.0f});
    }
}

APt EyesSim::moves_last_target() const {
    if (move_count_ > 0) {
        return {moves_[move_count_ - 1].x, moves_[move_count_ - 1].y};
    }
    return {move_.x, move_.y};
}

void EyesSim::swap_style(std::minstd_rand& rng) {
    const size_t next = eyes_next_style(rng, style_, mood_);
    // The clock moves to one of the other three corners.
    corner_ = static_cast<EyesCorner>((static_cast<int>(corner_) + 1 +
                                       random_below(rng, static_cast<int>(kEyesCornerCount) - 1)) %
                                      static_cast<int>(kEyesCornerCount));
    apply_style(next);
    side_ = random_below(rng, 2) == 0 ? 1.0f : -1.0f;
    place_pair(rng);
    swap_due_ms_ = now_ms_ + static_cast<uint64_t>(random_int(rng, kEyesSwapMinMs, kEyesSwapMaxMs));
    if (kEyesStyles[style_].rare) {
        // A rare style shows for a beat: the next blink group, as early as the rhythm allows,
        // swaps it out.
        next_group_ms_ = blink_start_ms_ +
                         static_cast<uint64_t>(random_int(rng, kEyesRareMinMs, kEyesRareMaxMs));
        swap_due_ms_ = next_group_ms_;
    }
    swaps_++;
    winking_ = false;
    dozing_ = false;
    queued_expr_ms_ = 0;
    tear_start_ms_ = kNever;
    next_tear_ms_ = now_ms_ + static_cast<uint64_t>(random_int(rng, 800, 2500));

    // The new eyes open neutral, looking along their own bias.
    expr_from_ = {};
    expr_to_ = EyesExpression::NEUTRAL;
    expr_end_ms_ = kNever;
    move_count_ = 0;
    move_ = {style_bias_x(), kEyesStyles[style_].gaze_y, 0.0f, 0, 300, MoveKind::SACCADE, 1.0f};
    from_x_ = move_.x;
    from_y_ = move_.y;
    from_cross_ = 0.0f;
    move_start_ms_ = now_ms_;
    for (Sparkle& s : sparkles_) {
        place_sparkle(s, rng);
    }
}

void EyesSim::advance_one(std::minstd_rand& rng) {
    now_ms_ += kEyesStepMs;

    // Blinks: a group of one or two, the next group 2 to 6 s after this one started. The swap
    // rides the first group due after swap_due_ms_, in the middle of its longer shut.
    if (blinking_) {
        const uint64_t t = now_ms_ - blink_start_ms_;
        const uint32_t shut = swap_blink_ ? kEyesSwapShutMs : kEyesBlinkShutMs;
        if (swap_blink_ && !swapped_ && t >= kEyesBlinkCloseMs + shut / 2) {
            swap_style(rng);
            swapped_ = true;
        }
        if (t >= kEyesBlinkCloseMs + shut + kEyesBlinkOpenMs) {
            blinking_ = false;
            if (double_pending_) {
                double_pending_ = false;
                second_blink_ = true;
                next_blink_ms_ = now_ms_ + kEyesDoubleBlinkGapMs;
            } else {
                next_blink_ms_ = next_group_ms_;
            }
        }
    }
    if (!blinking_ && now_ms_ >= next_blink_ms_) {
        blinking_ = true;
        blink_start_ms_ = now_ms_;
        swapped_ = false;
        if (second_blink_) {
            second_blink_ = false;
            swap_blink_ = false;
        } else {
            next_group_ms_ =
                now_ms_ + static_cast<uint64_t>(random_int(rng, kEyesBlinkMinMs, kEyesBlinkMaxMs));
            swap_blink_ = now_ms_ >= swap_due_ms_;
            double_pending_ = !swap_blink_ && random_below(rng, kEyesDoubleBlinkOneIn) == 0;
        }
    }

    // Beats that run on the clock end, and a teary eye sheds a tear now and then.
    if (winking_ && now_ms_ >= wink_start_ms_ + kWinkCloseMs + kWinkShutMs + kWinkOpenMs) {
        winking_ = false;
    }
    if (dozing_ && now_ms_ >= doze_start_ms_ + kDozeMs) {
        dozing_ = false;
    }
    if (kEyesStyles[style_].teary && now_ms_ >= next_tear_ms_) {
        tear_eye_ = static_cast<size_t>(random_below(rng, 2));
        tear_start_ms_ = now_ms_;
        next_tear_ms_ = now_ms_ + kTearMs + static_cast<uint64_t>(random_int(rng, 2500, 6000));
    }

    // Expressions: a beat every few seconds, then back to the style's own pose.
    if (queued_expr_ms_ != 0 && now_ms_ >= queued_expr_ms_) {
        queued_expr_ms_ = 0;
        start_expression(queued_expr_, queued_hold_ms_);
    }
    if (now_ms_ >= expr_end_ms_) {
        start_expression(EyesExpression::NEUTRAL, 0);
    }
    if (now_ms_ >= next_expr_ms_) {
        const auto e = static_cast<EyesExpression>(
            random_int(rng, 1, static_cast<int>(kEyesRandomExpressionCount) - 1));
        const auto hold = static_cast<uint32_t>(random_int(rng, 1500, 3000));
        start_expression(e, hold);
        next_expr_ms_ = now_ms_ + hold + static_cast<uint64_t>(random_int(rng, 3000, 8000));
    }

    // Gaze: the next move once this one has held.
    if (now_ms_ >= move_start_ms_ + move_.move_ms + move_.hold_ms) {
        if (move_count_ == 0) {
            plan_behavior(rng);
        }
        if (move_count_ > 0) {
            begin_next_move();
        }
    }

    // Drift, bouncing inside the range that keeps the pair on screen.
    pos_x_ += vel_x_ * (static_cast<float>(kEyesStepMs) / 1000.0f);
    pos_y_ += vel_y_ * (static_cast<float>(kEyesStepMs) / 1000.0f);
    if (pos_x_ < min_x_ || pos_x_ > max_x_) {
        vel_x_ = -vel_x_;
        pos_x_ = std::clamp(pos_x_, min_x_, max_x_);
    }
    if (pos_y_ < min_y_ || pos_y_ > max_y_) {
        vel_y_ = -vel_y_;
        pos_y_ = std::clamp(pos_y_, min_y_, max_y_);
    }

    for (Sparkle& s : sparkles_) {
        if (now_ms_ >= s.start_ms + s.life_ms) {
            place_sparkle(s, rng);
        }
    }
}

// ---------------------------------------------------------------------------------------------
// Reading the state

float EyesSim::blink_closure() const {
    if (!blinking_) {
        return 0.0f;
    }
    const auto t = static_cast<float>(now_ms_ - blink_start_ms_);
    const auto close = static_cast<float>(kEyesBlinkCloseMs);
    const auto shut = static_cast<float>(swap_blink_ ? kEyesSwapShutMs : kEyesBlinkShutMs);
    const auto open = static_cast<float>(kEyesBlinkOpenMs);
    if (t < close) {
        return smoothstep01(t / close);
    }
    if (t <= close + shut) {
        return 1.0f;
    }
    return 1.0f - smoothstep01(std::min((t - close - shut) / open, 1.0f));
}

float EyesSim::blink_closure(size_t eye) const {
    float c = blink_closure();
    if (winking_ && eye == wink_eye_) {
        const auto t = static_cast<float>(now_ms_ - wink_start_ms_);
        const auto close = static_cast<float>(kWinkCloseMs);
        const auto shut = static_cast<float>(kWinkShutMs);
        float w = 0.0f;
        if (t < close) {
            w = smoothstep01(t / close);
        } else if (t <= close + shut) {
            w = 1.0f;
        } else {
            w = 1.0f - smoothstep01(std::min((t - close - shut) / kWinkOpenMs, 1.0f));
        }
        c = std::max(c, w);
    }
    if (dozing_) {
        // The doze ends on a full blink.
        const uint64_t blink_at = doze_start_ms_ + kDozeMs - kDozeBlinkMs;
        if (now_ms_ >= blink_at) {
            const float p = static_cast<float>(now_ms_ - blink_at) / kDozeBlinkMs;
            c = std::max(c, 1.0f - std::fabs(2.0f * p - 1.0f));
        }
    }
    return c;
}

float EyesSim::doze_at() const {
    if (!dozing_) {
        return 0.0f;
    }
    const auto t = static_cast<float>(now_ms_ - doze_start_ms_);
    const auto droop = static_cast<float>(kDozeDroopMs);
    const auto snap = static_cast<float>(kDozeSnapMs);
    const auto droop2 = static_cast<float>(kDozeDroop2Ms);
    if (t < droop) {
        return 0.75f * smoothstep01(t / droop);
    }
    if (t < droop + snap) {
        return 0.75f * (1.0f - (t - droop) / snap);
    }
    if (t < droop + snap + droop2) {
        return 0.7f * smoothstep01((t - droop - snap) / droop2);
    }
    return 0.7f;
}

float EyesSim::tear_at(size_t eye) const {
    if (!kEyesStyles[style_].teary || eye != tear_eye_ || now_ms_ < tear_start_ms_ ||
        now_ms_ >= tear_start_ms_ + kTearMs) {
        return 0.0f;
    }
    // Never exactly 0 while it rolls: 0 means no tear.
    return std::max(static_cast<float>(now_ms_ - tear_start_ms_) / kTearMs, 0.001f);
}

float EyesSim::wobble_at() const {
    if (!kEyesStyles[style_].teary) {
        return 0.0f;
    }
    const float p = static_cast<float>(now_ms_ % kWobbleMs) / kWobbleMs;
    return kWobbleDepth * (0.5f + 0.5f * std::sin(kTwoPi * p));
}

APt EyesSim::gaze_at() const {
    const auto t = static_cast<float>(now_ms_ - move_start_ms_);
    if (move_.move_ms == 0 || t >= static_cast<float>(move_.move_ms)) {
        return {move_.x, move_.y};
    }
    const float p = t / static_cast<float>(move_.move_ms);
    switch (move_.kind) {
    case MoveKind::CIRCLE: {
        const float rad = len2(from_x_, from_y_);
        const float a = std::atan2(from_y_, from_x_) + move_.turn * kTwoPi * smoothstep01(p);
        return {rad * std::cos(a), rad * std::sin(a)};
    }
    case MoveKind::SMOOTH: {
        const float e = smoothstep01(p);
        return {lerpf(from_x_, move_.x, e), lerpf(from_y_, move_.y, e)};
    }
    case MoveKind::SACCADE:
    default: {
        const float q = 1.0f - p;
        const float e = 1.0f - q * q * q;
        return {lerpf(from_x_, move_.x, e), lerpf(from_y_, move_.y, e)};
    }
    }
}

float EyesSim::cross_at() const {
    const auto t = static_cast<float>(now_ms_ - move_start_ms_);
    if (move_.move_ms == 0 || t >= static_cast<float>(move_.move_ms)) {
        return move_.cross;
    }
    return lerpf(from_cross_, move_.cross, smoothstep01(t / static_cast<float>(move_.move_ms)));
}

EyesPose EyesSim::expression_delta() const {
    const float t = std::min(
        static_cast<float>(now_ms_ - expr_start_ms_) / static_cast<float>(expr_ease_ms_), 1.0f);
    return lerp_pose(expr_from_, kExpressionPoses[static_cast<size_t>(expr_to_)], smoothstep01(t));
}

EyesPose EyesSim::pose_of(size_t eye) const {
    const EyesStyle& s = kEyesStyles[style_];
    const EyesPose d = expression_delta();
    EyesPose p = s.pose;
    if (eye == 1) {
        p.upper += s.right_upper;
        p.brow_raise += s.right_brow;
    }
    const bool moving = kEyesLevels[level_].moving;
    return {std::min(std::clamp(p.upper + d.upper, 0.0f, 0.85f) + doze_at(), 0.92f),
            std::clamp(p.lower + d.lower + (moving ? wobble_at() : 0.0f), 0.0f, 0.7f),
            std::clamp(p.slant + d.slant, -0.6f, 0.6f),
            std::clamp(p.brow_raise + d.brow_raise, -0.5f, 1.0f),
            std::clamp(p.brow_tilt + d.brow_tilt, -1.2f, 1.2f)};
}

float EyesSim::sparkle_scale(const Sparkle& s) const {
    if (!s.placed || now_ms_ < s.start_ms) {
        return 0.0f;
    }
    const float p = static_cast<float>(now_ms_ - s.start_ms) / static_cast<float>(s.life_ms);
    if (p >= 1.0f) {
        return 0.0f;
    }
    const float v = std::sin(0.5f * kTwoPi * p);
    return v * v;
}

EyesSim::Drawn EyesSim::drawn_now() const {
    const EyesLevel& lv = kEyesLevels[level_];
    const EyesStyle& s = kEyesStyles[style_];
    Drawn d;
    d.style = style_;
    d.px = static_cast<int32_t>(std::lround(lv.moving ? pos_x_ : rest_x_));
    d.py = static_cast<int32_t>(std::lround(lv.moving ? pos_y_ : rest_y_));
    const APt g = lv.moving ? gaze_at() : APt{style_bias_x(), s.gaze_y};
    const float cross = lv.moving ? cross_at() : 0.0f;
    const float reach = gaze_reach_px(s, r_) + 2.0f;
    const bool shaped = s.pupil_kind == EyesPupil::STAR || s.pupil_kind == EyesPupil::SPIRAL;
    d.pupil_ms = shaped && lv.moving ? now_ms_ : 0;
    for (size_t e = 0; e < 2; e++) {
        const float inward = e == 0 ? 1.0f : -1.0f;
        const APt off = eyes_pupil_offset(s, r_, g.x + inward * cross * kCrossReach, g.y);
        const APt c = center_of(d, e);
        d.eyes[e].pupil = {c.x + off.x, c.y + off.y};
        d.eyes[e].pose = pose_of(e);
        d.eyes[e].blink = blink_closure(e);
        d.eyes[e].tear = tear_at(e);
        d.eye_box[e] = {static_cast<int32_t>(c.x) - ex_, static_cast<int32_t>(c.y) - et_,
                        static_cast<int32_t>(c.x) + ex_ - 1, static_cast<int32_t>(c.y) + eb_ - 1};
        d.iris_box[e] =
            intersect(box_round(d.eyes[e].pupil.x, d.eyes[e].pupil.y, reach, reach), d.eye_box[e]);
    }
    d.clock = clock_box();
    for (size_t i = 0; i < kEyesSparkles; i++) {
        const Sparkle& sp = sparkles_[i];
        const float len = lv.sparkles ? sp.size * sparkle_scale(sp) : 0.0f;
        if (len < 1.0f) {
            continue;
        }
        const float cx = static_cast<float>(d.px) + sp.dx;
        const float cy = static_cast<float>(d.py) + sp.dy;
        const DirtyRect box = box_round(cx, cy, len + 2.0f, len + 2.0f);
        if (box.x1 < 0 || box.y1 < 0 || box.x2 >= w_ || box.y2 >= h_ || box.intersects(d.clock)) {
            continue;
        }
        d.sparkle_len[i] = len;
        d.sparkle_box[i] = box;
    }
    return d;
}

APt EyesSim::center_of(const Drawn& d, size_t eye) const {
    const int32_t cx = eye == 0 ? d.px - half_sep_ : d.px + half_sep_;
    return {static_cast<float>(cx), static_cast<float>(d.py)};
}

DirtyRect EyesSim::eye_box(size_t eye) const {
    return drawn_now().eye_box[eye];
}

DirtyRect EyesSim::pair_box() const {
    const Drawn d = drawn_now();
    DirtyRect box = d.eye_box[0];
    box.add(d.eye_box[1]);
    return box;
}

APt EyesSim::eye_center(size_t eye) const {
    return center_of(drawn_now(), eye);
}

APt EyesSim::pupil_center(size_t eye) const {
    return drawn_now().eyes[eye].pupil;
}

DirtyRect EyesSim::sparkle_box(size_t i) const {
    return drawn_now().sparkle_box[i];
}

size_t EyesSim::sparkles_drawn() const {
    const Drawn d = drawn_now();
    return static_cast<size_t>(std::count_if(d.sparkle_len.begin(), d.sparkle_len.end(),
                                             [](float len) { return len > 0.0f; }));
}

// ---------------------------------------------------------------------------------------------
// Drawing

void EyesSim::step(uint32_t dt_ms, FrameTarget& frame, std::minstd_rand& rng,
                   std::vector<DirtyRect>& dirty) {
    dirty.clear();
    if (field_.empty()) {
        return;
    }
    if (pending_level_ != level_) {
        level_ = pending_level_;
        full_ = true;
    }
    advance(dt_ms, rng);

    const Drawn now = drawn_now();
    if (full_) {
        full_ = false;
        dirty.push_back(DirtyRect::whole(w_, h_));
    } else if (now.style != drawn_.style || now.px != drawn_.px || now.py != drawn_.py) {
        for (size_t e = 0; e < 2; e++) {
            dirty.push_back(drawn_.eye_box[e]);
            dirty.push_back(now.eye_box[e]);
        }
        for (size_t i = 0; i < kEyesSparkles; i++) {
            dirty.push_back(drawn_.sparkle_box[i]);
            dirty.push_back(now.sparkle_box[i]);
        }
        if (!(now.clock == drawn_.clock)) {
            dirty.push_back(drawn_.clock);
            dirty.push_back(now.clock);
        }
    } else {
        for (size_t e = 0; e < 2; e++) {
            const EyeLook& a = drawn_.eyes[e];
            const EyeLook& b = now.eyes[e];
            if (!(a.pose == b.pose) || a.blink != b.blink) {
                dirty.push_back(now.eye_box[e]);
            } else if (!(a.tear == b.tear)) {
                dirty.push_back(drawn_.eye_box[e]);
            } else if (a.pupil.x != b.pupil.x || a.pupil.y != b.pupil.y ||
                       now.pupil_ms != drawn_.pupil_ms) {
                DirtyRect box = drawn_.iris_box[e];
                box.add(now.iris_box[e]);
                dirty.push_back(box);
            }
        }
        for (size_t i = 0; i < kEyesSparkles; i++) {
            if (now.sparkle_len[i] != drawn_.sparkle_len[i] ||
                !(now.sparkle_box[i] == drawn_.sparkle_box[i])) {
                dirty.push_back(drawn_.sparkle_box[i]);
                dirty.push_back(now.sparkle_box[i]);
            }
        }
    }
    dirty.erase(
        std::remove_if(dirty.begin(), dirty.end(), [](const DirtyRect& r) { return r.empty(); }),
        dirty.end());
    merge_dirty_areas(dirty, kMaxDirtyAreas);
    for (DirtyRect& box : dirty) {
        box = box.clipped(w_, h_);
        paint(frame, box, now);
    }
    dirty.erase(
        std::remove_if(dirty.begin(), dirty.end(), [](const DirtyRect& r) { return r.empty(); }),
        dirty.end());
    drawn_ = now;
}

void EyesSim::restore(FrameTarget& frame, const DirtyRect& box,
                      std::vector<DirtyRect>& dirty) const {
    const DirtyRect clip = box.clipped(w_, h_);
    if (clip.empty() || field_.empty()) {
        return;
    }
    paint(frame, clip, drawn_);
    dirty.push_back(clip);
}

void EyesSim::advance(uint32_t dt_ms, std::minstd_rand& rng) {
    const uint32_t steps = steps_.steps_due(dt_ms, kEyesStepMs, kMaxStepsPerFrame);
    for (uint32_t i = 0; i < steps; i++) {
        advance_one(rng);
    }
}

float EyesSim::field_at(APt c, float px, float py) const {
    const int32_t i = static_cast<int32_t>(std::floor(px)) - (static_cast<int32_t>(c.x) - fw_);
    const int32_t j = static_cast<int32_t>(std::floor(py)) - (static_cast<int32_t>(c.y) - fh_);
    if (i < 0 || j < 0 || i >= 2 * fw_ || j >= 2 * fh_) {
        return 16.0f;
    }
    return static_cast<float>(field_[static_cast<size_t>(j) * static_cast<size_t>(2 * fw_) +
                                     static_cast<size_t>(i)]) /
           kFieldUnit;
}

void EyesSim::paint(FrameTarget& frame, const DirtyRect& clip, const Drawn& d) const {
    if (clip.empty()) {
        return;
    }
    PixelWriter(frame).fill_rect(clip, kBackground);
    APainter p(frame, clip);
    for (size_t i = 0; i < kEyesSparkles; i++) {
        const float len = d.sparkle_len[i];
        if (len <= 0.0f || !clip.intersects(d.sparkle_box[i])) {
            continue;
        }
        const float cx = static_cast<float>(d.px) + sparkles_[i].dx;
        const float cy = static_cast<float>(d.py) + sparkles_[i].dy;
        p.field(cx - len, cy - len, cx + len, cy + len, kSparkle,
                [&](float x, float y) { return sparkle_distance(x - cx, y - cy, len); });
        p.disc({cx, cy}, 0.12f * len, kSparkleCore);
    }
    for (size_t e = 0; e < 2; e++) {
        if (clip.intersects(d.eye_box[e])) {
            paint_eye(p, d, e);
        }
    }
}

void EyesSim::paint_eye(APainter& p, const Drawn& d, size_t eye) const {
    const EyesStyle& s = kEyesStyles[style_];
    const float r = r_;
    const APt c = center_of(d, eye);
    const EyeLook& look = d.eyes[eye];
    const float ow = eyes_outline_px(r);
    const float rx = s.rx * r;
    const float ry = s.ry * r;
    const auto f = [&](float x, float y) { return field_at(c, x, y); };
    const float sx1 = c.x - static_cast<float>(fw_);
    const float sx2 = c.x + static_cast<float>(fw_) - 1.0f;
    const float sy1 = c.y - static_cast<float>(fh_);
    const float sy2 = c.y + static_cast<float>(fh_) - 1.0f;

    p.field(sx1, sy1, sx2, sy2, s.glossy ? kGlossBody : kSclera, f);
    if (eye_shape_is_glyph(s.shape)) {
        // A glyph is its shape alone, outlined.
        p.field(sx1, sy1, sx2, sy2, kInk,
                [&](float x, float y) { return std::fabs(f(x, y)) - ow * 0.5f; });
        return;
    }

    // Iris, pupil and highlights, clipped to the shape.
    const APt pc = look.pupil;
    const auto disc_in_eye = [&](APt at, float rad, Rgb color) {
        p.field(at.x - rad, at.y - rad, at.x + rad, at.y + rad, color, [&](float x, float y) {
            return std::max(len2(x - at.x, y - at.y) - rad, f(x, y));
        });
    };
    if (s.iris_r > 0.0f) {
        const float ir = s.iris_r * r;
        const float rim = std::max(1.5f, 0.12f * ir);
        disc_in_eye(pc, ir, s.iris);
        p.field(pc.x - ir, pc.y - ir, pc.x + ir, pc.y + ir, scale_rgb_by(s.iris, 0.62f),
                [&](float x, float y) {
                    const float dist = len2(x - pc.x, y - pc.y);
                    return std::max(std::fabs(dist - (ir - rim * 0.5f)) - rim * 0.5f, f(x, y));
                });
    }
    if (s.pupil_r > 0.0f) {
        const float pr = s.pupil_r * r;
        const auto pupil = [&](float x, float y) {
            return eyes_pupil_distance(s, r, x - pc.x, y - pc.y, d.pupil_ms);
        };
        switch (s.pupil_kind) {
        case EyesPupil::HEART:
        case EyesPupil::STAR: {
            // A colored shape with an ink rim.
            const float rim = std::max(1.2f, 0.07f * pr);
            p.field(pc.x - pr, pc.y - pr, pc.x + pr, pc.y + pr,
                    s.pupil_kind == EyesPupil::HEART ? kHeart : kSparkle,
                    [&](float x, float y) { return std::max(pupil(x, y), f(x, y)); });
            p.field(pc.x - pr, pc.y - pr, pc.x + pr, pc.y + pr, kInk, [&](float x, float y) {
                return std::max(std::fabs(pupil(x, y)) - rim * 0.5f, f(x, y));
            });
            break;
        }
        case EyesPupil::SPIRAL:
        case EyesPupil::DISC:
        default:
            p.field(pc.x - pr, pc.y - pr, pc.x + pr, pc.y + pr, kInk,
                    [&](float x, float y) { return std::max(pupil(x, y), f(x, y)); });
            break;
        }
    }
    const float spread = gaze_spread_px(s, r);
    const float hl = s.highlight_r * r;
    if (hl > 0.0f) {
        disc_in_eye({pc.x + 0.30f * spread, pc.y - 0.34f * spread}, hl, kHighlight);
        disc_in_eye({pc.x - 0.28f * spread, pc.y + 0.30f * spread}, 0.45f * hl, kHighlight);
        if (s.teary) {
            // A wet eye catches a third light.
            disc_in_eye({pc.x - 0.36f * spread, pc.y - 0.2f * spread}, 0.3f * hl, kHighlight);
        }
    }

    // Lids: the upper comes down over the eye and the lower rises, each edged with a line.
    const float inner = eye == 0 ? 1.0f : -1.0f;
    const LidGeom lid = lid_geom(s, r, look.pose, look.blink, inner);
    const Rgb lid_color = s.glossy ? kGlossLid : kLid;
    const float lw = ow * 0.75f;
    const float half_w = static_cast<float>(fw_);
    const float u_lo = std::min({lid.upper_y(-half_w), lid.upper_y(0.0f), lid.upper_y(half_w)});
    const float u_hi = std::max({lid.upper_y(-half_w), lid.upper_y(0.0f), lid.upper_y(half_w)});
    const auto du = [&](float x, float y) { return lid.upper_d(x - c.x, y - c.y); };
    const auto dl = [&](float x, float y) { return lid.lower_d(x - c.x, y - c.y); };
    if (c.y + u_hi + lw > sy1) {
        p.field(sx1, sy1, sx2, c.y + u_hi + 1.0f, lid_color,
                [&](float x, float y) { return std::max(f(x, y), du(x, y)); });
        p.field(sx1, c.y + u_lo - lw, sx2, c.y + u_hi + lw, kInk, [&](float x, float y) {
            return std::max(std::fabs(du(x, y)) - lw * 0.5f, f(x, y));
        });
    }
    const float l_lo = lid.lower_y(0.0f);
    if (c.y + l_lo - lw < sy2) {
        p.field(sx1, c.y + l_lo - 1.0f, sx2, sy2, lid_color,
                [&](float x, float y) { return std::max(f(x, y), dl(x, y)); });
        p.field(sx1, c.y + l_lo - lw, sx2, sy2, kInk, [&](float x, float y) {
            return std::max(std::fabs(dl(x, y)) - lw * 0.5f, f(x, y));
        });
    }

    // The outline over everything inside it.
    const float rim_w = s.glossy ? ow * 0.8f : ow;
    p.field(sx1, sy1, sx2, sy2, s.glossy ? kSclera : kInk,
            [&](float x, float y) { return std::fabs(f(x, y)) - rim_w * 0.5f; });

    if (look.tear > 0.0f) {
        // A drop from the lower lid's outer end down the cheek, its top drawn out to a point.
        const float rd = 0.12f * r;
        const APt t{c.x - inner * 0.45f * rx, c.y + 0.7f * ry + look.tear * (0.3f * ry + 0.5f * r)};
        p.field(t.x - rd, t.y - rd / 0.5f, t.x + rd, t.y + rd, kTear, [&](float x, float y) {
            const float dy = y - t.y;
            return len2(x - t.x, dy < 0.0f ? dy * 0.5f : dy) - rd;
        });
        p.disc({t.x - 0.35f * rd, t.y - 0.1f * rd}, 0.28f * rd, kHighlight);
    }

    if (s.lashes) {
        for (int i = 0; i < 3; i++) {
            const float x = static_cast<float>(i - 1) * 0.5f * rx;
            const float root_y =
                std::max(lid.upper_y(x), lash_top_[static_cast<size_t>(i)]) - ow * 0.5f - 0.06f * r;
            const float lean = static_cast<float>(i - 1) * 0.45f;
            const float n = len2(lean, 1.0f);
            const APt root{c.x + x, c.y + root_y};
            const APt tip{root.x + lean / n * 0.24f * r, root.y - 0.24f * r / n};
            p.segment(root, tip, 0.075f * r, kHair, true);
        }
    }

    if (s.brows) {
        const EyesPose& pose = look.pose;
        const float base = c.y - ry - 0.3f * r - pose.brow_raise * 0.16f * r;
        const float half = 0.72f * rx;
        const APt outer{c.x - inner * half, base - pose.brow_tilt * 0.14f * r};
        const APt in{c.x + inner * half, base + pose.brow_tilt * 0.14f * r};
        const APt ctl{c.x, base - 0.14f * r};
        APt prev = outer;
        for (int k = 1; k <= 4; k++) {
            const float t = static_cast<float>(k) / 4.0f;
            const float a = (1.0f - t) * (1.0f - t);
            const float b = 2.0f * (1.0f - t) * t;
            const float cc = t * t;
            const APt pt{a * outer.x + b * ctl.x + cc * in.x, a * outer.y + b * ctl.y + cc * in.y};
            p.segment(prev, pt, 0.1f * r, kHair, true);
            prev = pt;
        }
    }
}

} // namespace helix::ui
