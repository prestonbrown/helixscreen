// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "screensaver_pixel_writer.h"

#include <array>
#include <cstdint>
#include <vector>

/**
 * @file screensaver_stroke_digits.h
 * @brief Digits drawn as strokes along lines and arcs, at any size and stroke weight
 *
 * A digit's centre line lives in a box one glyph unit wide and kStrokeDigitPathH tall (y
 * down). Coverage comes from the distance to that line, so one shape serves the flip clock's
 * bold cards and High Fly's thin numerals. No LVGL.
 */

namespace helix::ui {

/// Height of a digit's centre-line box, in glyph units; its width is 1.
inline constexpr float kStrokeDigitPathH = 1.6f;

/// Distance, in glyph units, from (px, py) to the nearest point of `digit`'s centre line
/// (0 to 9). Box-relative coordinates: (0, 0) is the path box's top left.
float stroke_digit_distance(int digit, float px, float py);

/// Symbols the flip clock shows for a print's state where it does not spell it: a check mark
/// (done), a cross (failed), a solid square (cancelled) and two bars (paused). Non-printing
/// characters, so they never collide with text.
inline constexpr char kGlyphCheck = '\x01';
inline constexpr char kGlyphCross = '\x02';
inline constexpr char kGlyphSquare = '\x03';
inline constexpr char kGlyphPause = '\x04';
/// The least stroke at which a symbol's parallel lines merge into one solid shape: the square's
/// fill lines are 0.175 apart. A thinner stroke draws them as separate lines.
inline constexpr float kStrokeSymbolMinStroke = 0.2f;
/// True for the print-state symbols (kGlyphCheck to kGlyphPause).
constexpr bool is_stroke_symbol(char c) {
    return c >= kGlyphCheck && c <= kGlyphPause;
}

/// Every character a stroke glyph exists for: the digits, the percent sign, the capitals the
/// clocks spell print states with and the print-state symbols.
inline constexpr char kStrokeGlyphChars[] = "0123456789%ACDEFILNOPSTU\x01\x02\x03\x04";
static_assert(kStrokeGlyphChars[24] == kGlyphCheck && kStrokeGlyphChars[25] == kGlyphCross &&
                  kStrokeGlyphChars[26] == kGlyphSquare && kStrokeGlyphChars[27] == kGlyphPause,
              "the symbols are stroke glyphs");
inline constexpr size_t kStrokeGlyphCount = sizeof(kStrokeGlyphChars) - 1;

/// Index of `c` in kStrokeGlyphChars, or -1 for a character with no glyph.
int stroke_glyph_index(char c);

/// Distance, in glyph units, from (px, py) to `c`'s centre line, in the digits' box; digits as
/// stroke_digit_distance, and very far for a character with no glyph.
float stroke_glyph_distance(char c, float px, float py);

/**
 * @brief Coverage of any of kStrokeGlyphChars at one size and stroke, rasterised per character
 * on first use
 *
 * A face shows a handful of characters, so only those are built. ensure() allocates; call it
 * when a face changes, never per frame.
 */
class StrokeGlyphSet {
  public:
    int32_t w = 0; ///< lround((1 + stroke) * unit)
    int32_t h = 0; ///< lround((kStrokeDigitPathH + stroke) * unit)

    /// Sets the size and frees every glyph built at another one.
    void init(int32_t unit, float stroke);
    /// Builds `c` once; a character with no glyph is ignored.
    void ensure(char c);
    /// Coverage of `c` at (gx, gy), 0 outside its box or for a glyph not built.
    uint8_t at(char c, int32_t gx, int32_t gy) const;
    /// `c`'s coverage, w x h row-major, or nullptr for a glyph not built.
    const uint8_t* coverage(char c) const;
    /// Bytes held, capacity included.
    size_t heap_bytes() const;
    /// Frees every glyph; the size stays.
    void clear();

  private:
    int32_t unit_ = 1;
    float stroke_ = 0.0f;
    std::array<std::vector<uint8_t>, kStrokeGlyphCount> glyphs_{};
};

/// Coverage of the ten digits at one size and stroke, each `w` x `h`, 0 to 255, back to back.
struct StrokeDigitSet {
    int32_t w = 0; ///< lround((1 + stroke) * unit)
    int32_t h = 0; ///< lround((kStrokeDigitPathH + stroke) * unit)
    std::vector<uint8_t> coverage;

    /// Coverage of `digit` at (gx, gy) inside its box, 0 outside it or for a digit past 0-9.
    uint8_t at(int digit, int32_t gx, int32_t gy) const;
    /// Bytes held, capacity included.
    size_t heap_bytes() const;
    /// Frees the coverage, capacity included.
    void clear();
};

/**
 * @brief Rasterises the ten digits at `unit` pixels per glyph unit with strokes `stroke` glyph
 * units wide
 *
 * Pixel (x, y) samples the distance at ((x + 0.5) / unit - stroke / 2, (y + 0.5) / unit -
 * stroke / 2) and covers (stroke / 2 - distance) * unit + 0.5, clamped to 0-1. The flip clock
 * calls it with stroke 0.2.
 */
void build_stroke_digits(int32_t unit, float stroke, StrokeDigitSet& out);

/// The least halo radius whose shade fades out inside its box: below it one blur step already
/// reaches past the edge.
inline constexpr int32_t kStrokeHaloMinRadius = 4;

/**
 * @brief A soft halo for each of `digits`: its coverage widened and blurred, in boxes `radius`
 * px larger on every side, the shade reaching no further than `radius` beyond the strokes
 * (from kStrokeHaloMinRadius up), so it fades out before the box ends
 *
 * Built once per glyph size; a clock draws it under the digits in a dark colour so pale
 * strokes stay readable over bright clouds.
 */
void build_stroke_halo(const StrokeDigitSet& digits, int32_t radius, StrokeDigitSet& out);

/// One glyph's halo as build_stroke_halo() makes each digit's: the `w` x `h` coverage `cov`
/// widened and blurred into `out`, (w + 2 radius) x (h + 2 radius) with radius at least 1.
void build_glyph_halo(const uint8_t* cov, int32_t w, int32_t h, int32_t radius,
                      std::vector<uint8_t>& out);

/// The tens and units digits of `value` (0 to 99), as a two-card clock shows them.
constexpr std::array<int, 2> two_digits(int32_t value) {
    return {value / 10 % 10, value % 10};
}

/// Blends the `w` x `h` coverage `cov` over the frame with its top left at (x, y), `colour` at
/// `opacity` times each pixel's coverage; pixels off the frame are skipped. `Writer` is a
/// PixelWriter, or anything with its contains() and blend_over().
template <typename Writer>
void blit_coverage(Writer& writer, const uint8_t* cov, int32_t w, int32_t h, int32_t x, int32_t y,
                   Rgb colour, float opacity) {
    for (int32_t gy = 0; gy < h; gy++) {
        for (int32_t gx = 0; gx < w; gx++) {
            const uint8_t c = cov[static_cast<size_t>(gy) * w + gx];
            if (c == 0 || !writer.contains(x + gx, y + gy)) {
                continue;
            }
            writer.blend_over(x + gx, y + gy, colour, opacity * static_cast<float>(c) / 255.0f);
        }
    }
}

/// Blends `digit` from `set` over the frame with its box's top left at (x, y), as
/// blit_coverage(); a digit past 0-9 draws nothing.
template <typename Writer>
void blit_stroke_digit(Writer& writer, const StrokeDigitSet& set, int digit, int32_t x, int32_t y,
                       Rgb colour, float opacity) {
    if (digit < 0 || digit > 9) {
        return;
    }
    blit_coverage(writer, &set.coverage[static_cast<size_t>(digit) * set.w * set.h], set.w, set.h,
                  x, y, colour, opacity);
}

} // namespace helix::ui
