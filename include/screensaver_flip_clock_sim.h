// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "screensaver_clock_reading.h"
#include "screensaver_frame.h"
#include "screensaver_stroke_digits.h"

#include <array>
#include <climits>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <optional>
#include <vector>

/**
 * @file screensaver_flip_clock_sim.h
 * @brief A split-flap clock that counts a running print down, stepped one frame at a time
 *
 * No LVGL, no clock and no allocation per frame: the saver passes the frame time, the local
 * time of day and the print's state, so a run replays exactly and runs in tests without a
 * display. Text the cards cannot show (the caption line, AM/PM) is described here and drawn by
 * the saver, which owns fonts and translations.
 */

namespace helix::ui {

/// One level of the flip clock ladder.
struct FlipClockLevel {
    uint32_t period_ms; ///< frame period in ms
    bool animate;       ///< fold the top half down on a change, or swap the digits at once
};

/// The ladder, most expensive level first. Nothing is drawn between changes at any level.
inline constexpr FlipClockLevel kFlipClockLevels[] = {
    {kSaverFastPeriod, true},
    {33, true},
    {250, false},
};

inline constexpr size_t kFlipClockLevelCount = std::size(kFlipClockLevels);

/// How long one card takes to flip, and the last flip of a run.
inline constexpr uint32_t kFlipDurationMs = 300;
/// A run's quick flips through the values between: each at most this long, and the whole run
/// no longer than kFlipRunMaxMs.
inline constexpr uint32_t kFlipRunStepMs = 50;
inline constexpr uint32_t kFlipRunMaxMs = 1000;

/**
 * @brief The next value a card's drum shows on its way from `from` to `to`
 *
 * A digit card turns forward through 0 to 9 and wraps, a blank card first turning to 0, so
 * 2 to 9 passes 3 to 8 and 8 to 1 passes 9 and 0. A change of one step back (a countdown's
 * tick) flips straight to it, as does any change to or from a letter, a symbol or a blank.
 */
char flip_drum_next(char from, char to);

/// Flips `from` takes to reach `to` through flip_drum_next(), 0 when they are equal.
int flip_drum_steps(char from, char to);

/// How long the flip that starts with `steps` still to go lasts: kFlipDurationMs for the last,
/// a quick one before it.
uint32_t flip_step_ms(int steps);

/// One card: a single character, or blank.
struct FlipCard {
    char digit = '\0'; ///< one of kStrokeGlyphChars, or NUL for a blank card

    bool operator==(const FlipCard& o) const {
        return digit == o.digit;
    }
    bool operator!=(const FlipCard& o) const {
        return !(*this == o);
    }
};

/// Hours, minutes, seconds.
inline constexpr size_t kFlipMaxGroups = 3;
/// Three hour cards, two minute cards, two second cards.
inline constexpr size_t kFlipMaxCards = 7;
/// The small row under the cards: up to two hour, two minute and four percent cards.
inline constexpr size_t kFlipMaxSubCards = 8;
/// Size of a small card against a main one.
inline constexpr float kSubCardScale = 0.32f;

/// How the cards fall into groups (hours, minutes and seconds), one card per digit.
struct FlipShape {
    uint8_t group_count = 0;
    std::array<uint8_t, kFlipMaxGroups> groups{}; ///< cards in each group

    uint8_t card_count() const;
    bool operator==(const FlipShape& o) const {
        return group_count == o.group_count && groups == o.groups;
    }
    bool operator!=(const FlipShape& o) const {
        return !(*this == o);
    }
};

/// Everything the screen shows, without pixels.
struct FlipFace {
    FlipShape shape;
    std::array<FlipCard, kFlipMaxCards> cards{};  ///< shape.card_count() of them, left to right
    ClockMeridiem meridiem = ClockMeridiem::NONE; ///< the time of day only
    ClockMode mode = ClockMode::CLOCK;            ///< sets the ink: print_state_color()
    /// The small row under the cards, empty with no print.
    FlipShape sub_shape;
    std::array<FlipCard, kFlipMaxSubCards> sub{};
    /// The small row has a colon after its first `sub_colons` groups, a gap after the rest.
    uint8_t sub_colons = 0;
    /// The small row's AM/PM, after its time (the groups up to the last colon); NONE with no
    /// time of day on it, or in 24-hour mode.
    ClockMeridiem sub_meridiem = ClockMeridiem::NONE;

    bool has_sub() const {
        return sub_shape.group_count > 0;
    }
};

/// Two hour and two minute cards for `seconds_of_day`: 24-hour with a leading zero, or
/// 12-hour with the leading card blank below 10 and an AM/PM marker.
FlipFace clock_face(int32_t seconds_of_day, bool use_24h);

/// One card per digit of the hours (no leading zero, as many as needed), minutes and seconds
/// for `seconds`, clamped to 0 and kClockMaxCountdownS.
FlipFace countdown_face(int32_t seconds);

/**
 * @brief The cards for `reading`
 *
 * No print: the time of day. A print shows its state on the cards and its details on the small
 * row: before an estimate the percent over the time of day; counting down, the time left over
 * the finish time and percent; paused PAUSE over the time left and percent; ended DONE, FAIL
 * or STOP over the percent reached. Where the reading does not spell states, one card shows
 * the state's symbol instead of the word (kGlyphPause, kGlyphCheck, kGlyphCross, kGlyphSquare).
 */
FlipFace flip_face(const ClockReading& reading);

/// ClockState read as cards: every decision is ClockState's, the cards are flip_face()'s.
class FlipClockState {
  public:
    /// Advances by `dt_ms` with the outside state now `in`.
    void step(uint32_t dt_ms, const ClockInput& in);
    ClockMode mode() const {
        return state_.mode();
    }
    /// Seconds the countdown shows.
    int32_t countdown_s() const {
        return state_.countdown_s();
    }
    /// What the screen shows for the last step's input.
    FlipFace face() const {
        return face_;
    }
    /// The clock reading the cards show.
    const ClockReading& reading() const {
        return state_.reading();
    }
    void reset();

  private:
    ClockState state_;
    FlipFace face_;
};

/**
 * @brief A card's proportions, in glyph units
 *
 * The flip clock's cards and the nixie clock's tubes share one layout: a box around each
 * glyph, gaps between them, colons between groups and a smaller row under the main one. Only
 * the proportions differ.
 */
struct CardGeometry {
    float stroke = 0.2f;      ///< glyph stroke width; the glyph box is 1 + stroke wide
    float pad_x = 0.32f;      ///< glyph inset at each side
    float pad_top = 0.45f;    ///< glyph inset above
    float pad_bottom = 0.45f; ///< glyph inset below
    float card_gap = 0.12f;   ///< between the cards of one group
    float group_gap = 0.6f;   ///< between groups in a row, where the colon sits
    float row_gap = 0.3f;     ///< between rows when the groups stack
    float sub_gap = 0.25f;    ///< between the cards and the small row
    /// On the small row, between groups with no colon (the time and the percent): wide enough
    /// to read as two values, not one.
    float sub_spacer = 1.6f;
    float sub_scale = kSubCardScale; ///< size of a small card against a main one
    /// On the small row, the room after the time for its AM/PM marker, the gap before it
    /// included.
    float sub_marker = 2.4f;
    float sub_marker_h = 1.35f; ///< the small row's AM/PM line height, on the digits' baseline
};

/// The flip clock's cards.
inline constexpr CardGeometry kFlipCardGeometry{};

/// One row of cards' sizes.
struct FlipRowMetrics {
    int32_t unit = 0;         ///< glyph scale: pixels per glyph width unit
    int32_t pad_x = 0;        ///< glyph inset in a card
    int32_t pad_y = 0;        ///< glyph inset from the card's top
    int32_t split_top = 0;    ///< first row of the split line, relative to a card's top
    int32_t split_bottom = 0; ///< first row below the split line
    int32_t corner = 0;       ///< card corner radius
};

/// Where the cards and their text sit on a screen.
struct FlipLayout {
    int32_t unit = 0; ///< main cards' glyph scale
    FlipShape shape;
    FlipShape sub_shape;
    uint8_t sub_colons = 0;
    uint8_t card_count = 0; ///< main cards, first in `cards`
    uint8_t sub_count = 0;  ///< small cards, after the main ones in `cards`
    std::array<DirtyRect, kFlipMaxCards + kFlipMaxSubCards> cards{};
    uint8_t colon_count = 0;
    /// The colons between two groups in a row (a column of main groups has none), the main
    /// row's first.
    std::array<DirtyRect, kFlipMaxGroups + 1> colons{};
    uint8_t main_colon_count = 0; ///< colons[0 .. main_colon_count) belong to the main row
    DirtyRect meridiem;           ///< AM/PM, in the first card's top-left corner
    ClockMeridiem sub_meridiem = ClockMeridiem::NONE;
    DirtyRect sub_meridiem_box; ///< the small row's AM/PM, after its time; empty with none
    FlipRowMetrics main;
    FlipRowMetrics small;
    // The main row's metrics, as most callers read them.
    int32_t split_top = 0;
    int32_t split_bottom = 0;
    int32_t corner = 0;

    /// The metrics of card `i`'s row.
    const FlipRowMetrics& row(size_t i) const {
        return i < card_count ? main : small;
    }

    /// Box around every card and the caption.
    DirtyRect bounds() const;
};

/// Lays out the cards of `shape` as large as fit on a `w` x `h` screen: every group in one
/// row with a colon between groups, or, when that makes them larger (portrait), one group per
/// row; the small row of `sub_shape` centred under them (a colon after its first `sub_colons`
/// groups, and room for `sub_meridiem` after its time unless NONE); centred, then moved by
/// (`dx`, `dy`). Cards take `geometry`'s proportions.
FlipLayout layout_flip_cards(int32_t w, int32_t h, const FlipShape& shape,
                             const FlipShape& sub_shape, int32_t dx, int32_t dy,
                             uint8_t sub_colons = 1,
                             ClockMeridiem sub_meridiem = ClockMeridiem::NONE,
                             const CardGeometry& geometry = kFlipCardGeometry);

/// Width in px of one of `shape`'s cards with every group in one row on a `w` x `h` frame and no
/// small row, whichever arrangement layout_flip_cards() would pick: how wide a digit is with four
/// of them across.
int32_t flip_row_card_px(int32_t w, int32_t h, const FlipShape& shape,
                         const CardGeometry& geometry = kFlipCardGeometry);

/// Box round the layout of `shape` centred on a `w` x `h` screen, undrifted: what the clock's
/// drift range is measured from (ClockDrift::set_range()).
DirtyRect flip_centred_bounds(int32_t w, int32_t h, const FlipShape& shape,
                              const FlipShape& sub_shape, uint8_t sub_colons = 1,
                              ClockMeridiem sub_meridiem = ClockMeridiem::NONE,
                              const CardGeometry& geometry = kFlipCardGeometry);

/**
 * @brief Draws the clock into a frame, redrawing only the cards that change
 *
 * Each digit has its own card. A card whose digit changes folds its top half down at an
 * animating level, or swaps at once otherwise. A change of one step takes one flip of
 * kFlipDurationMs; a longer one runs through every value between with quick flips, like a
 * station board, and settles with a full one (flip_drum_next(), flip_step_ms()). A card whose
 * value changes again mid-run carries on forward to the new one. Cards that change together
 * flip together, and the rest are not touched. A changed shape or a drift step repaints the
 * whole layout. Between changes a frame writes nothing.
 */
class FlipClockSim {
  public:
    static constexpr const auto& kLevels = kFlipClockLevels;

    /// Lays out `face` for `frame`, paints the screen and draws the cards.
    void init(FrameTarget& frame, size_t level, const FlipFace& face);

    /**
     * @brief Advances by `dt_ms` towards showing `face` and draws into `frame`
     *
     * Replaces `dirty` with one box per card redrawn, or one box over the old and new layout
     * after a repaint.
     */
    void step(uint32_t dt_ms, FrameTarget& frame, const FlipFace& face,
              std::vector<DirtyRect>& dirty);

    /// Draws card `i` again as it stands and adds its box to `dirty`, for text drawn over it
    /// that has to go.
    void redraw_card(FrameTarget& frame, size_t i, std::vector<DirtyRect>& dirty) const;

    /// Turns every digit card back to blank and runs it up to its value, as a board spins up,
    /// when the level animates; adds the cards' boxes to `dirty`.
    void spin_up(FrameTarget& frame, std::vector<DirtyRect>& dirty);

    /// The value card `i` shows, or is flipping to.
    FlipCard shown(size_t i) const {
        return i < anims_.size() ? anims_[i].to : FlipCard{};
    }

    /// Runs at `level` (clamped) from now on; a flip in progress finishes at once when the new
    /// level does not animate.
    void request_level(size_t level);

    size_t level() const {
        return level_;
    }
    const FlipLayout& layout() const {
        return layout_;
    }
    /// True while any card is mid-flip.
    bool flipping() const;
    /// Share of the flip done for card `i`, 1 when it is still.
    float flip_progress(size_t i) const;

    /// Whether the clock drifts every kClockDriftStepMs against burn-in: on for the saver, off
    /// for a home tile, which holds still. Kept across clear().
    void set_drift(bool on) {
        drift_on_ = on;
    }

    /// What shows round the cards: black for the saver, the card's color in a home tile, so
    /// the cards sit on it. `seen_on` is the color the cards are seen against when that
    /// differs from `backdrop` (a key cleared to transparent over the card): on a dark gray
    /// other than black the cards take a lighter gray (kCardTopOnDark, kCardBottomOnDark) so
    /// their edges still show. The split and digits are the same either way. Kept across
    /// clear().
    void set_backdrop(Rgb backdrop, std::optional<Rgb> seen_on = std::nullopt);

    /// Frees the glyph cache.
    void clear();
    /// Bytes the glyph cache holds.
    size_t heap_bytes() const;

    /// Background, card, split-line and digit colours.
    static constexpr Rgb kBackground{0, 0, 0};
    static constexpr Rgb kCardTop{30, 30, 32};
    static constexpr Rgb kCardBottom{24, 24, 26};
    /// The cards on a dark gray backdrop, where the black-backdrop grays would vanish.
    static constexpr Rgb kCardTopOnDark{62, 62, 66};
    static constexpr Rgb kCardBottomOnDark{52, 52, 56};
    static constexpr Rgb kDigit{222, 222, 222};
    static constexpr Rgb kColon{130, 130, 130};
    /// The folding flap's edge band and its outermost row.
    static constexpr Rgb kFlapEdge{72, 72, 78};
    static constexpr Rgb kFlapRim{118, 118, 124};

  private:
    struct CardAnim {
        FlipCard from;
        FlipCard to;
        uint32_t elapsed_ms = kFlipDurationMs;
        /// The value the run ends on, and how long the flip under way lasts.
        FlipCard target;
        uint32_t duration_ms = kFlipDurationMs;
    };

    /// A card at rest showing `card`.
    static CardAnim still(const FlipCard& card) {
        return {card, card, kFlipDurationMs, card, kFlipDurationMs};
    }
    /// Moves card `i`'s flip on by `dt_ms` and starts the run's next flips as each one ends;
    /// true when the card moved.
    bool advance(size_t i, uint32_t dt_ms);

    void relayout(FrameTarget& frame, const FlipFace& face, std::vector<DirtyRect>& dirty);
    /// Sizes the glyph sets for the layout and builds every character `face` shows.
    void build_glyphs(const FlipFace& face);
    /// Draws card `i`'s rows `first` to `last` (card-local, inclusive; clipped to the card).
    void draw_card(FrameTarget& frame, size_t i, int32_t first = 0, int32_t last = INT32_MAX) const;
    /// The part of card `i` that differs from how `before` left it: one half while a flip stays
    /// on its own side of the middle, the whole card otherwise.
    DirtyRect changed_part(size_t i, const CardAnim& before) const;
    void draw_colons(FrameTarget& frame) const;
    /// Card face pixel at card-local (x, y) for `card`, before the corner mask.
    Rgb face_pixel(size_t i, const FlipCard& card, int32_t x, int32_t y) const;
    uint8_t corner_coverage(size_t i, int32_t x, int32_t y) const;

    size_t level_ = 0;
    int32_t frame_w_ = 0;
    int32_t frame_h_ = 0;
    bool drift_on_ = true;
    Rgb backdrop_ = kBackground;
    Rgb card_top_ = kCardTop;
    Rgb card_bottom_ = kCardBottom;
    ClockDrift drift_;
    /// The shape drift_'s range was set for.
    FlipShape drift_shape_;
    FlipShape drift_sub_shape_;
    ClockMeridiem drift_sub_meridiem_ = ClockMeridiem::NONE;
    /// The digits' colour for the face shown.
    Rgb ink_ = kDigit;
    FlipLayout layout_;
    /// One per card in layout order: the main row, then the small row.
    std::array<CardAnim, kFlipMaxCards + kFlipMaxSubCards> anims_{};
    /// Coverage of the characters shown, at the main and small rows' units.
    StrokeGlyphSet glyphs_;
    StrokeGlyphSet sub_glyphs_;
};

} // namespace helix::ui
