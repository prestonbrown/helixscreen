// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "screensaver_analog_paint.h"
#include "screensaver_clock_reading.h"
#include "screensaver_frame.h"
#include "screensaver_motion.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <random>
#include <utility>
#include <vector>

/**
 * @file screensaver_eyes_sim.h
 * @brief A pair of cartoon eyes that dart about, blink and change style
 *
 * One pair of eyes on a dark background, about two thirds of the screen wide. The pupils make
 * quick saccades and hold, now and then slide into a side-eye, do a double-take, look around in
 * a circle or, rarely, cross. The lids blink every 2 to 6 s, sometimes twice, and lids and
 * brows pull into expressions (squint, surprise, anger, worry, sleepy, happy) for a beat. Every
 * few blinks the eyes change style during a blink: the lids close, the style swaps and the pair
 * moves, and the lids open on the new eyes. Between swaps the pair drifts slowly, against
 * burn-in.
 *
 * A corner of the screen is kept clear for a small clock, which the saver draws: the eyes stay
 * out of its box, and the box moves to another corner at each swap.
 *
 * Beats mixed into the gaze: a wink, an eye roll that ends with drooping lids, a doze, a glare
 * and a look left, right and back at the viewer. The print sets a mood (eyes_mood_for()) that
 * biases which style a swap picks: happy looks when a print is done, worried ones while it is
 * paused or failed.
 *
 * Styles are data (kEyesStyles): shape, iris, pupil, lids, brows, lashes and highlights. Every
 * shape is a signed distance, cached per pixel for the current style and shared by both eyes, since
 * every shape is symmetric left to right.
 *
 * No LVGL. The behavior advances in fixed kEyesStepMs steps and reads the random sequence only
 * inside one, so it is the same at every frame period and level; the level changes only what is
 * drawn. A frame repaints only what changed: the iris while the gaze moves or a pupil turns,
 * the rows a lid sweeps, a brow or a tear that moved, and both eyes at a swap; a drifting pair
 * moves its drawn pixels instead of painting them again.
 */

namespace helix::ui {

/// One rung of the eyes ladder.
struct EyesLevel {
    uint32_t period_ms; ///< frame period in ms
    /// The pupils follow the gaze and the pair drifts. Off, the pupils rest and the pair holds
    /// still between swaps, so only blinks, expressions and swaps repaint.
    bool moving;
};

/// The ladder, most expensive rung first. A requested level applies at the next frame.
inline constexpr EyesLevel kEyesLevels[] = {
    {kSaverFastPeriod, true},
    {33, true},
    {66, true},
    {100, false},
};

inline constexpr size_t kEyesLevelCount = std::size(kEyesLevels);

/// Fixed behavior step, ms.
inline constexpr uint32_t kEyesStepMs = 10;

/// A blink group (one blink, or a double blink) starts 2 to 6 s after the last one started.
inline constexpr uint32_t kEyesBlinkMinMs = 2000;
inline constexpr uint32_t kEyesBlinkMaxMs = 6000;
/// One blink: the lids close, stay shut, then open.
inline constexpr uint32_t kEyesBlinkCloseMs = 60;
inline constexpr uint32_t kEyesBlinkShutMs = 20;
inline constexpr uint32_t kEyesBlinkOpenMs = 70;
/// How long the lids stay shut on the blink that swaps the style; the swap is at its middle.
inline constexpr uint32_t kEyesSwapShutMs = 140;
/// One blink group in this many is a double blink, the second this long after the first ends.
inline constexpr int kEyesDoubleBlinkOneIn = 5;
inline constexpr uint32_t kEyesDoubleBlinkGapMs = 110;

/// The style swaps on the first blink this long after the last swap.
inline constexpr uint32_t kEyesSwapMinMs = 20000;
inline constexpr uint32_t kEyesSwapMaxMs = 40000;

/// Share of the frame's width and height the widest and tallest drawn pair may take.
inline constexpr float kEyesWidthShare = 0.66f;
inline constexpr float kEyesHeightShare = 0.62f;
/// Drift speed of the pair, in units of its scale (eyes_scale()) per second.
inline constexpr float kEyesDriftPerS = 0.02f;

/// The clock's box: this share of the frame's width and height, kEyesClockMarginShare of the
/// shorter side in from the two edges of its corner.
inline constexpr float kEyesClockWidthShare = 0.34f;
inline constexpr float kEyesClockHeightShare = 0.14f;
inline constexpr float kEyesClockMarginShare = 0.03f;
/// The pair keeps this share of the shorter side clear between itself and the clock's box.
inline constexpr float kEyesClockGapShare = 0.03f;

/// The corner the clock sits in.
enum class EyesCorner : uint8_t { TOP_LEFT, TOP_RIGHT, BOTTOM_LEFT, BOTTOM_RIGHT };
inline constexpr size_t kEyesCornerCount = 4;

/// True for the two right-hand corners.
constexpr bool eyes_corner_right(EyesCorner c) {
    return c == EyesCorner::TOP_RIGHT || c == EyesCorner::BOTTOM_RIGHT;
}

/// The clock's box in corner `corner` of a `w` by `h` frame.
DirtyRect eyes_clock_box(int32_t w, int32_t h, EyesCorner corner);

/// The outline of an eye's shape.
enum class EyeShape : uint8_t {
    ELLIPSE, ///< an oval with semi-axes rx and ry
    PILL,    ///< a horizontal capsule rx long and ry tall either side of the center
    ALMOND,  ///< two arcs meeting in points at the ends (rx > ry)
    CUP,     ///< a flat top and a round bottom
    ARC,     ///< a glyph: a closed, smiling eye, an arc bowed up like ^
    CROSS,   ///< a glyph: an X
};

/// True for the shapes that are a drawn glyph rather than an open eye: no pupil, no lids.
constexpr bool eye_shape_is_glyph(EyeShape s) {
    return s == EyeShape::ARC || s == EyeShape::CROSS;
}

/// What the gaze carries inside an open eye, pupil_r across.
enum class EyesPupil : uint8_t {
    DISC,   ///< a round pupil
    HEART,  ///< a red heart
    SPIRAL, ///< a spiral that turns
};

/// What a print makes the eyes feel, and the styles that feel it.
enum class EyesMood : uint8_t {
    CALM,    ///< no print, or one running
    HAPPY,   ///< the print is done
    WORRIED, ///< the print is paused or failed
};

/// The mood for a print in `mode`: done is happy, paused or failed worried, and the rest,
/// a cancel included, calm.
constexpr EyesMood eyes_mood_for(ClockMode mode) {
    switch (mode) {
    case ClockMode::DONE:
        return EyesMood::HAPPY;
    case ClockMode::PAUSED:
    case ClockMode::FAILED:
        return EyesMood::WORRIED;
    default:
        return EyesMood::CALM;
    }
}

/// Share, in percent, of the swaps under a HAPPY or WORRIED mood that pick a style of that
/// mood; the rest pick from every style, so the eyes stay varied.
inline constexpr int kEyesMoodBiasPct = 60;
/// A rare style that a swap lands on is kept one time in this many, and shows only briefly:
/// the blink group this long after the one that brought it in swaps it out.
inline constexpr int kEyesRareKeepOneIn = 3;
inline constexpr uint32_t kEyesRareMinMs = kEyesBlinkMinMs;
inline constexpr uint32_t kEyesRareMaxMs = 2600;

/**
 * @brief Lids and brows of one eye
 *
 * The upper lid comes down `upper` of the way to the lower lid (0 open, 1 shut) and tilts by
 * `slant` (positive lowers its inner end, toward the nose). The lower lid rises `lower` of the
 * way to the eye's middle and bows up, like a cheek. A brow lifts by `brow_raise` (-0.5 to 1)
 * and tilts by `brow_tilt` (positive lowers its inner end: anger; negative raises it: worry).
 */
struct EyesPose {
    float upper = 0.0f;
    float lower = 0.0f;
    float slant = 0.0f;
    float brow_raise = 0.0f;
    float brow_tilt = 0.0f;

    bool operator==(const EyesPose& o) const {
        return upper == o.upper && lower == o.lower && slant == o.slant &&
               brow_raise == o.brow_raise && brow_tilt == o.brow_tilt;
    }
};

/**
 * @brief One style of eyes. Lengths are in units of the style's scale (eyes_scale())
 *
 * An iris radius of 0 draws no iris and a pupil radius of 0 no pupil. A glossy eye is a dark
 * body with a light rim whose highlights follow the gaze. The gaze bias is added to every gaze
 * target; its x flips side at random each time the style comes up.
 */
struct EyesStyle {
    const char* name;
    EyeShape shape;
    float rx;
    float ry;
    float sep; ///< center to center
    Rgb iris;
    float iris_r;
    float pupil_r;
    float highlight_r; ///< the larger highlight; the smaller is 0.45 of it
    bool glossy;
    bool lashes; ///< three lashes on the upper lid
    bool brows;
    EyesPose pose;
    float gaze_x;
    float gaze_y;
    float right_upper; ///< added to the right eye's upper lid only
    float right_brow;  ///< added to the right brow's raise only
    EyesPupil pupil_kind = EyesPupil::DISC;
    /// A third highlight, a lower lid that wobbles and now and then a tear rolling down.
    bool teary = false;
    EyesMood mood = EyesMood::CALM; ///< the print mood that favors this style
    bool rare = false;              ///< see kEyesRareKeepOneIn
};

inline constexpr Rgb kEyesIrisOrange{240, 150, 40};
inline constexpr Rgb kEyesIrisGreen{84, 186, 104};
inline constexpr Rgb kEyesIrisBlue{84, 122, 232};

// clang-format off
inline constexpr EyesStyle kEyesStyles[] = {
    // name            shape              rx    ry    sep   iris             iris_r pupil  hl     glossy lashes brows  {upper lower slant raise tilt}       gx     gy    r_up   r_brow
    {"round",          EyeShape::ELLIPSE, 0.85f,0.95f,2.0f, {},              0.0f,  0.42f, 0.14f, false, false, false, {0.0f, 0.0f, 0.0f, 0.0f, 0.0f},     0.0f,  0.0f, 0.0f,  0.0f},
    {"lashes",         EyeShape::ELLIPSE, 0.62f,1.0f, 1.6f, kEyesIrisOrange, 0.48f, 0.26f, 0.12f, false, true,  false, {0.0f, 0.0f, 0.0f, 0.0f, 0.0f},     0.0f,  0.0f, 0.0f,  0.0f},
    {"green round",    EyeShape::ELLIPSE, 1.0f, 0.95f,2.25f,kEyesIrisGreen,  0.55f, 0.30f, 0.13f, false, false, false, {0.0f, 0.0f, 0.0f, 0.0f, 0.0f},     0.0f,  0.0f, 0.0f,  0.0f},
    {"sleepy",         EyeShape::ELLIPSE, 1.0f, 0.7f, 2.3f, {},              0.0f,  0.38f, 0.12f, false, false, false, {0.5f, 0.0f, 0.0f, 0.0f, 0.0f},     0.0f,  0.1f, 0.0f,  0.0f},
    {"skeptical",      EyeShape::ELLIPSE, 0.95f,0.75f,2.2f, {},              0.0f,  0.36f, 0.12f, false, false, true,  {0.38f,0.0f, 0.0f, 0.0f, 0.0f},     0.0f,  0.0f, -0.3f, 0.9f},
    {"side glance",    EyeShape::ELLIPSE, 1.05f,0.72f,2.3f, {},              0.0f,  0.34f, 0.11f, false, false, false, {0.0f, 0.0f, 0.0f, 0.0f, 0.0f},     0.75f, 0.0f, 0.0f,  0.0f},
    {"green brows",    EyeShape::ELLIPSE, 0.7f, 1.05f,1.7f, kEyesIrisGreen,  0.45f, 0.25f, 0.11f, false, false, true,  {0.0f, 0.0f, 0.0f, 0.3f, 0.0f},     0.0f,  0.0f, 0.0f,  0.0f},
    {"worried",        EyeShape::ELLIPSE, 0.9f, 0.85f,2.1f, {},              0.0f,  0.4f,  0.13f, false, false, true,  {0.3f, 0.0f, -0.45f,0.2f, -1.0f},   0.0f,  0.2f, 0.0f,  0.0f,  EyesPupil::DISC,   false, EyesMood::WORRIED},
    {"blue flat",      EyeShape::ELLIPSE, 0.85f,0.8f, 2.0f, kEyesIrisBlue,   0.5f,  0.28f, 0.12f, false, false, false, {0.35f,0.0f, 0.0f, 0.0f, 0.0f},     0.0f,  0.0f, 0.0f,  0.0f},
    {"glossy",         EyeShape::ELLIPSE, 0.6f, 0.95f,1.6f, {},              0.0f,  0.0f,  0.2f,  true,  false, false, {0.0f, 0.0f, 0.0f, 0.0f, 0.0f},     0.0f,  0.0f, 0.0f,  0.0f},
    {"squint",         EyeShape::ALMOND,  1.05f,0.62f,2.3f, kEyesIrisGreen,  0.4f,  0.22f, 0.1f,  false, false, false, {0.3f, 0.35f,0.0f, 0.0f, 0.0f},     0.0f,  0.0f, 0.0f,  0.0f},
    {"pill",           EyeShape::PILL,    1.1f, 0.42f,2.5f, {},              0.0f,  0.34f, 0.11f, false, false, false, {0.0f, 0.0f, 0.0f, 0.0f, 0.0f},     0.9f,  0.0f, 0.0f,  0.0f},
    {"angry",          EyeShape::ELLIPSE, 0.9f, 0.85f,2.1f, {},              0.0f,  0.4f,  0.13f, false, false, true,  {0.3f, 0.0f, 0.45f, -0.2f,1.0f},    0.0f,  0.0f, 0.0f,  0.0f},
    {"cup",            EyeShape::CUP,     0.8f, 0.75f,1.9f, {},              0.0f,  0.34f, 0.11f, false, false, false, {0.0f, 0.0f, 0.0f, 0.0f, 0.0f},     0.0f, -0.8f, 0.0f,  0.0f},
    {"side eye",       EyeShape::ELLIPSE, 1.0f, 0.85f,2.2f, {},              0.0f,  0.4f,  0.13f, false, false, false, {0.0f, 0.45f,0.0f, 0.0f, 0.0f},     0.8f,  0.0f, 0.0f,  0.0f},
    {"almond orange",  EyeShape::ALMOND,  1.1f, 0.7f, 2.4f, kEyesIrisOrange, 0.5f,  0.25f, 0.11f, false, true,  false, {0.1f, 0.0f, 0.0f, 0.0f, 0.0f},     0.0f,  0.0f, 0.0f,  0.0f},
    {"almond green",   EyeShape::ALMOND,  1.1f, 0.66f,2.4f, kEyesIrisGreen,  0.46f, 0.25f, 0.11f, false, false, true,  {0.1f, 0.0f, 0.0f, 0.1f, 0.0f},     0.0f,  0.0f, 0.0f,  0.0f},
    {"heart",          EyeShape::ELLIPSE, 0.85f,0.95f,2.0f, {},              0.0f,  0.5f,  0.0f,  false, false, false, {0.0f, 0.0f, 0.0f, 0.0f, 0.0f},     0.0f,  0.0f, 0.0f,  0.0f,  EyesPupil::HEART,  false, EyesMood::HAPPY},
    {"happy closed",   EyeShape::ARC,     0.85f,0.6f, 2.1f, {},              0.0f,  0.0f,  0.0f,  false, false, false, {0.0f, 0.0f, 0.0f, 0.0f, 0.0f},     0.0f,  0.0f, 0.0f,  0.0f,  EyesPupil::DISC,   false, EyesMood::HAPPY},
    {"surprised",      EyeShape::ELLIPSE, 0.85f,1.05f,2.0f, {},              0.0f,  0.17f, 0.07f, false, false, true,  {0.0f, 0.0f, 0.0f, 1.0f, -0.2f},    0.0f,  0.0f, 0.0f,  0.0f,  EyesPupil::DISC,   false, EyesMood::WORRIED},
    {"dizzy",          EyeShape::ELLIPSE, 0.9f, 0.9f, 2.1f, {},              0.0f,  0.55f, 0.0f,  false, false, false, {0.0f, 0.0f, 0.0f, 0.0f, 0.0f},     0.0f,  0.0f, 0.0f,  0.0f,  EyesPupil::SPIRAL},
    {"x eyes",         EyeShape::CROSS,   0.6f, 0.6f, 2.0f, {},              0.0f,  0.0f,  0.0f,  false, false, false, {0.0f, 0.0f, 0.0f, 0.0f, 0.0f},     0.0f,  0.0f, 0.0f,  0.0f,  EyesPupil::DISC,   false, EyesMood::CALM,    true},
    {"teary",          EyeShape::ELLIPSE, 0.85f,0.9f, 2.0f, {},              0.0f,  0.56f, 0.17f, false, false, true,  {0.15f,0.22f,-0.3f, 0.3f, -0.8f},   0.0f,  0.15f,0.0f,  0.0f,  EyesPupil::DISC,   true,  EyesMood::WORRIED},
    {"suspicious",     EyeShape::ELLIPSE, 1.0f, 0.8f, 2.2f, {},              0.0f,  0.36f, 0.12f, false, false, true,  {0.42f,0.38f,0.15f, -0.2f,0.4f},    0.85f, 0.0f, 0.0f,  0.0f},
};
// clang-format on

inline constexpr size_t kEyesStyleCount = std::size(kEyesStyles);

/// The scale, in px per style unit, at which `style`'s pair fits kEyesWidthShare of a `w`-wide
/// and kEyesHeightShare of an `h`-tall frame, brows, lashes and outline included.
float eyes_scale(const EyesStyle& style, int32_t w, int32_t h);

/// Outline width, in px, at scale `r`.
float eyes_outline_px(float r);

/**
 * @brief Signed distance, in px, from (x, y) to `style`'s eye shape at scale `r`
 *
 * (x, y) is relative to the eye's center; negative inside. Every shape is symmetric left to
 * right, so one field serves both eyes.
 */
float eye_shape_distance(const EyesStyle& style, float r, float x, float y);

/**
 * @brief Where the pupil sits, relative to the eye's center, for the gaze (gx, gy)
 *
 * The gaze is a direction with length up to 1 (longer reads as 1); 1 looks as far as the eye
 * allows, which keeps the pupil (most of the iris, or a glossy eye's highlights) and the
 * outline's inner edge inside the shape.
 */
APt eyes_pupil_offset(const EyesStyle& style, float r, float gx, float gy);

/// Radius, in px, kept inside the shape around the point eyes_pupil_offset() returns.
float eyes_pupil_keep_px(const EyesStyle& style, float r);

/// Expressions the lids and brows pull into for a beat, on top of the style's own pose.
enum class EyesExpression : uint8_t {
    NEUTRAL,
    SQUINT,
    SURPRISE,
    ANGRY,
    SAD,
    SLEEPY,
    HAPPY,
    WIDEN, ///< lids wide open and brows up a little, for a look straight at the viewer
};
inline constexpr size_t kEyesExpressionCount = 8;
/// Expressions the random beat may pick; WIDEN comes only with a look at the viewer.
inline constexpr size_t kEyesRandomExpressionCount = 7;

/// Beats mixed into the gaze besides looking about.
enum class EyesBeat : uint8_t {
    NONE,
    WINK,       ///< one eye closes and opens
    ROLL,       ///< the pupils sweep up and around, then the lids half drop
    DOZE,       ///< the lids droop, snap open, droop again, then a full blink
    GLARE,      ///< the brows snap down and the pupils lock center
    LOOK_AT_YOU ///< a dart left, right, then back to center, a little wide-eyed
};

/**
 * @brief The style a swap away from `current` picks under `mood`
 *
 * Never `current` (pass kEyesStyleCount when there is none). Under a HAPPY or WORRIED mood,
 * kEyesMoodBiasPct of the picks come from that mood's styles; the rest are uniform over every
 * other style. A rare style is kept one pick in kEyesRareKeepOneIn and otherwise picked again.
 */
size_t eyes_next_style(std::minstd_rand& rng, size_t current, EyesMood mood);

/// Signed distance, in px, from (x, y) to the pupil of `style` at scale `r` (relative to the
/// pupil's center, negative inside) at behavior time `t_ms`, which turns a spiral. Every
/// pupil keeps within pupil_r of its center.
float eyes_pupil_distance(const EyesStyle& style, float r, float x, float y, uint64_t t_ms);

namespace eyes_detail {
struct LidGeom;
} // namespace eyes_detail

class EyesSim {
  public:
    static constexpr const auto& kLevels = kEyesLevels;

    void init(const FrameTarget& frame, std::minstd_rand& rng, size_t level);

    /**
     * @brief Advances the eyes by `dt_ms` and repaints what changed
     *
     * The behavior moves in whole kEyesStepMs steps; the remainder carries to the next call.
     * `dirty` is replaced with the boxes repainted: the whole frame on the first step and after
     * a level change, otherwise the parts that changed.
     */
    void step(uint32_t dt_ms, FrameTarget& frame, std::minstd_rand& rng,
              std::vector<DirtyRect>& dirty);

    /// Advances the behavior by `dt_ms` without drawing: step() less the repaint. What step()
    /// would draw next follows from the state this leaves.
    void advance(uint32_t dt_ms, std::minstd_rand& rng);

    void request_level(size_t level);
    size_t level() const {
        return level_;
    }

    /// Index into kEyesStyles of the style shown.
    size_t style() const {
        return style_;
    }
    /// Swaps so far.
    uint32_t swaps() const {
        return swaps_;
    }
    /// How far the blink has closed the lids, 0 open to 1 shut.
    float blink_closure() const;
    /// How far eye `eye`'s lids are closed by a blink or a wink, 0 open to 1 shut.
    float blink_closure(size_t eye) const;
    /// The print mood the next swap is biased by.
    void set_mood(EyesMood mood) {
        mood_ = mood;
    }
    /// The beat started last, and how many beats have started.
    EyesBeat last_beat() const {
        return last_beat_;
    }
    uint32_t beats() const {
        return beats_;
    }
    /// Behavior time, ms.
    uint64_t elapsed_ms() const {
        return now_ms_;
    }
    /// Scale of the style shown, px per style unit.
    float scale() const {
        return r_;
    }
    /// The drawn box of eye `eye` (0 left, 1 right): shape, outline, lashes and brows.
    DirtyRect eye_box(size_t eye) const;
    /// Both eyes' boxes.
    DirtyRect pair_box() const;
    /// Center of eye `eye`, px.
    APt eye_center(size_t eye) const;
    /// Center of eye `eye`'s pupil, px, as drawn at the current level.
    APt pupil_center(size_t eye) const;
    /// The expression the lids and brows are moving to or holding.
    EyesExpression expression() const {
        return expr_to_;
    }
    /// The corner the clock sits in, and its box there, which nothing the sim draws enters.
    EyesCorner clock_corner() const {
        return corner_;
    }
    DirtyRect clock_box() const {
        return eyes_clock_box(w_, h_, corner_);
    }

    /// Paints the scene as last drawn back into `box`, clipped to the frame, and adds what it
    /// painted to `dirty`: the saver's way to take its text off.
    void restore(FrameTarget& frame, const DirtyRect& box, std::vector<DirtyRect>& dirty) const;

    size_t heap_bytes() const;
    void clear();

  private:
    enum class MoveKind : uint8_t { SACCADE, SMOOTH, CIRCLE };

    /// One leg of the gaze: move to (x, y), then hold. A circle sweeps once around from where it
    /// starts, `turn` +1 clockwise or -1, and ends where it began.
    struct GazeMove {
        float x = 0.0f;
        float y = 0.0f;
        float cross = 0.0f;
        uint32_t move_ms = 0;
        uint32_t hold_ms = 0;
        MoveKind kind = MoveKind::SACCADE;
        float turn = 1.0f;
    };

    /// What one eye looks like this frame, for deciding what to repaint.
    struct EyeLook {
        APt pupil;
        EyesPose pose;
        float blink = 0.0f;
        float tear = 0.0f; ///< a teary eye's tear, 0 none, then 0 to 1 down the cheek

        bool operator==(const EyeLook& o) const {
            return pupil.x == o.pupil.x && pupil.y == o.pupil.y && pose == o.pose &&
                   blink == o.blink && tear == o.tear;
        }
    };

    /// The drawn picture's state, kept to compare the next frame against.
    struct Drawn {
        size_t style = 0;
        int32_t px = 0; ///< the pair's center
        int32_t py = 0;
        std::array<EyeLook, 2> eyes{};
        std::array<DirtyRect, 2> eye_box{};
        std::array<DirtyRect, 2> iris_box{}; ///< what the gaze moves, inside the eye's box
        DirtyRect clock{};                   ///< the box kept clear for the clock
        uint64_t pupil_ms = 0;               ///< behavior time the shaped pupils are drawn at
    };

    // Behavior, one kEyesStepMs step.
    void advance_one(std::minstd_rand& rng);
    void plan_behavior(std::minstd_rand& rng);
    void push_move(const GazeMove& m);
    void begin_next_move();
    void start_expression(EyesExpression e, uint32_t hold_ms,
                          uint32_t ease_ms = kExpressionEaseDefaultMs);
    void queue_expression(EyesExpression e, uint32_t after_ms, uint32_t hold_ms);
    void start_beat(EyesBeat beat, std::minstd_rand& rng);
    void schedule_blink_group(std::minstd_rand& rng);
    void swap_style(std::minstd_rand& rng);
    void place_pair(std::minstd_rand& rng);
    void apply_style(size_t style);

    // Reading the state at now_ms_.
    float doze_at() const;
    float tear_at(size_t eye) const;
    float wobble_at() const;
    float style_bias_x() const;
    APt moves_last_target() const;
    APt gaze_at() const;
    float cross_at() const;
    EyesPose expression_delta() const;
    EyesPose pose_of(size_t eye) const;
    Drawn drawn_now() const;
    APt center_of(const Drawn& d, size_t eye) const;

    // Drawing.
    void build_field();
    void paint(FrameTarget& frame, const DirtyRect& clip, const Drawn& d) const;
    void paint_eye(APainter& p, const Drawn& d, size_t eye) const;
    /// Adds to `dirty` what eye `eye` repaints when only its look changed from `was` to `now`
    /// (same style and place): the rows its lids sweep, its lashes and brows where they
    /// moved, its tear, and its iris where the gaze moved.
    void add_look_dirty(const Drawn& was, const Drawn& now, size_t eye,
                        std::vector<DirtyRect>& dirty) const;
    /// Moves the pair's pixels from where `drawn_` has it to where `now` does, when the style
    /// is the same, the step is short and, on 16 bpp, keeps the dither's phase, filling what
    /// it leaves with the background. Sets
    /// `shifted` to the pixels that changed; false, with nothing moved, otherwise.
    bool shift_pair(FrameTarget& frame, const Drawn& now, DirtyRect& shifted) const;
    /// `d` moved `dx`, `dy` px: what shift_pair() leaves on the frame.
    static Drawn moved_by(const Drawn& d, int32_t dx, int32_t dy);
    /// Joins every pair of boxes in `dirty` that share a pixel, so none is painted twice.
    static void join_overlapping(std::vector<DirtyRect>& dirty);
    /// Root and tip of lash `i` (0 outer to 2) of an eye centered at `c` under lids `lid`.
    std::pair<APt, APt> lash_at(const eyes_detail::LidGeom& lid, APt c, int i) const;
    float field_at(APt c, float px, float py) const;

    size_t level_ = 0;
    size_t pending_level_ = 0;
    int32_t w_ = 0;
    int32_t h_ = 0;
    screensaver::StepAccumulator steps_{};
    uint64_t now_ms_ = 0;
    bool full_ = true;

    // Style.
    size_t style_ = 0;
    uint32_t swaps_ = 0;
    float r_ = 1.0f;
    float side_ = 1.0f; ///< which way the style's sideways gaze bias points
    EyesCorner corner_ = EyesCorner::TOP_LEFT;
    uint64_t swap_due_ms_ = 0;

    // Placement: the pair's center and drift, and where the last swap put it.
    float pos_x_ = 0.0f;
    float pos_y_ = 0.0f;
    float vel_x_ = 0.0f;
    float vel_y_ = 0.0f;
    float rest_x_ = 0.0f;
    float rest_y_ = 0.0f;
    // Range of the pair's center for the current style.
    float min_x_ = 0.0f;
    float max_x_ = 0.0f;
    float min_y_ = 0.0f;
    float max_y_ = 0.0f;
    // Extents of one eye's box around its center, px, and half the center-to-center distance.
    int32_t ex_ = 0;
    int32_t et_ = 0;
    int32_t eb_ = 0;
    int32_t half_sep_ = 0;
    /// Height of the shape's top edge under each lash, px from the center.
    std::array<float, 3> lash_top_{};

    static constexpr uint32_t kExpressionEaseDefaultMs = 250;
    /// Longest step, px on either axis, the drifting pair moves its pixels for; a longer one
    /// is painted again.
    static constexpr int32_t kMaxShiftPx = 4;

    EyesMood mood_ = EyesMood::CALM;

    // Beats.
    EyesBeat last_beat_ = EyesBeat::NONE;
    uint32_t beats_ = 0;
    size_t wink_eye_ = 0;
    uint64_t wink_start_ms_ = 0;
    bool winking_ = false;
    uint64_t doze_start_ms_ = 0;
    bool dozing_ = false;
    // A teary eye's tear: which eye, when it started, and when the next one is due.
    size_t tear_eye_ = 0;
    uint64_t tear_start_ms_ = 0;
    uint64_t next_tear_ms_ = 0;

    // Gaze: the move under way, from where it started, and the moves queued after it.
    static constexpr size_t kMaxMoves = 8;
    std::array<GazeMove, kMaxMoves> moves_{};
    size_t move_count_ = 0;
    GazeMove move_{};
    float from_x_ = 0.0f;
    float from_y_ = 0.0f;
    float from_cross_ = 0.0f;
    uint64_t move_start_ms_ = 0;

    // Blinks.
    uint64_t blink_start_ms_ = 0;
    bool blinking_ = false;
    bool swap_blink_ = false;
    bool swapped_ = false;
    bool double_pending_ = false;
    bool second_blink_ = false; ///< the next blink is a double blink's second
    uint64_t next_blink_ms_ = 0;
    uint64_t next_group_ms_ = 0;

    // Expression: easing from the change it had to the next one's, then holding until
    // expr_end_ms_.
    EyesPose expr_from_{};
    EyesExpression expr_to_ = EyesExpression::NEUTRAL;
    uint64_t expr_start_ms_ = 0;
    uint64_t expr_end_ms_ = 0;
    uint64_t next_expr_ms_ = 0;
    uint32_t expr_ease_ms_ = kExpressionEaseDefaultMs;
    // An expression a beat starts later: which, when, and for how long.
    EyesExpression queued_expr_ = EyesExpression::NEUTRAL;
    uint64_t queued_expr_ms_ = 0;
    uint32_t queued_hold_ms_ = 0;

    // The eye shape's signed distance per pixel, in eighths of a px, over a box 2 fw_ by 2 fh_
    // around the center.
    std::vector<int8_t> field_;
    int32_t fw_ = 0;
    int32_t fh_ = 0;

    /// The columns of one field row, as field indices, the outline can cover (out_lo to
    /// out_hi, beyond which the field is at least half the outline plus half a px) and the
    /// hollow inside it (in_lo to in_hi, empty when in_lo > in_hi) that it cannot.
    struct FieldRow {
        int32_t out_lo = 0;
        int32_t out_hi = -1;
        int32_t in_lo = 0;
        int32_t in_hi = -1;
    };
    /// One FieldRow per row of field_, sized at init for the tallest style.
    std::vector<FieldRow> field_rows_;

    /// One column of an eye's lid lines, px below the center, with the slope normalizer
    /// sqrt(1 + slope^2) that turns a height difference into a distance from the line.
    struct LidColumn {
        float upper = 0.0f;
        float upper_norm = 1.0f;
        float lower = 0.0f;
        float lower_norm = 1.0f;
    };
    /// paint_eye()'s lid lines across the shape, 2 fw_ columns, sized at init for the widest
    /// style.
    mutable std::vector<LidColumn> lid_cols_;

    Drawn drawn_{};
};

} // namespace helix::ui
