// SPDX-License-Identifier: GPL-3.0-or-later

#if HELIX_ENABLE_SCREENSAVER

#include "screensaver_stroke_digits.h"

#include "screensaver_blur.h"
#include "screensaver_buffer.h"
#include "screensaver_fast_math.h"
#include "screensaver_pixel_writer.h"

#include <algorithm>
#include <cmath>

namespace helix::ui {

namespace {

// Digits are strokes along lines and circular arcs, in a box one unit wide and
// kStrokeDigitPathH tall (y down). Angles are degrees, 0 pointing right and growing
// clockwise on screen, so -90 is the top of a circle.

struct Stroke {
    bool arc;
    float a, b, c, d, e; ///< line: x0 y0 x1 y1; arc: cx cy r start sweep
};

constexpr Stroke line(float x0, float y0, float x1, float y1) {
    return {false, x0, y0, x1, y1, 0.0f};
}
constexpr Stroke arc(float cx, float cy, float r, float start, float sweep) {
    return {true, cx, cy, r, start, sweep};
}

constexpr size_t kMaxStrokes = 8;

struct GlyphDef {
    size_t count;
    Stroke strokes[kMaxStrokes];
};

constexpr GlyphDef kSix = {3,
                           {arc(0.5f, 1.1f, 0.5f, 0.0f, 360.0f), line(0.0f, 1.1f, 0.0f, 0.5f),
                            arc(0.5f, 0.5f, 0.5f, 180.0f, 125.0f)}};

constexpr GlyphDef kGlyphs[10] = {
    {4,
     {arc(0.5f, 0.5f, 0.5f, 180.0f, 180.0f), arc(0.5f, 1.1f, 0.5f, 0.0f, 180.0f),
      line(0.0f, 0.5f, 0.0f, 1.1f), line(1.0f, 0.5f, 1.0f, 1.1f)}},
    {2, {line(0.55f, 0.0f, 0.55f, 1.6f), line(0.55f, 0.0f, 0.2f, 0.3f)}},
    {3,
     {arc(0.5f, 0.5f, 0.5f, 180.0f, 215.0f), line(0.91f, 0.787f, 0.0f, 1.6f),
      line(0.0f, 1.6f, 1.0f, 1.6f)}},
    {2, {arc(0.5f, 0.38f, 0.38f, 200.0f, 250.0f), arc(0.5f, 1.18f, 0.42f, 270.0f, 250.0f)}},
    {3,
     {line(0.72f, 0.0f, 0.72f, 1.6f), line(0.72f, 0.0f, 0.0f, 1.08f),
      line(0.0f, 1.08f, 1.0f, 1.08f)}},
    {3,
     {line(0.92f, 0.0f, 0.12f, 0.0f), line(0.12f, 0.0f, 0.09f, 0.813f),
      arc(0.5f, 1.1f, 0.5f, 215.0f, 280.0f)}},
    kSix,
    {2, {line(0.0f, 0.0f, 1.0f, 0.0f), line(1.0f, 0.0f, 0.32f, 1.6f)}},
    {2, {arc(0.5f, 0.38f, 0.38f, 0.0f, 360.0f), arc(0.5f, 1.18f, 0.42f, 0.0f, 360.0f)}},
    {0, {}}, // a six turned upside down
};

/// The capitals and percent sign, in the digits' box and stroke model.
struct LetterDef {
    char c;
    GlyphDef def;
};

constexpr LetterDef kLetters[] = {
    {'%',
     {3,
      {arc(0.22f, 0.3f, 0.2f, 0.0f, 360.0f), arc(0.78f, 1.3f, 0.2f, 0.0f, 360.0f),
       line(0.92f, 0.04f, 0.08f, 1.56f)}}},
    {'A',
     {3,
      {line(0.0f, 1.6f, 0.5f, 0.0f), line(0.5f, 0.0f, 1.0f, 1.6f), line(0.2f, 1.0f, 0.8f, 1.0f)}}},
    {'C',
     {3,
      {arc(0.5f, 0.5f, 0.5f, 180.0f, 145.0f), line(0.0f, 0.5f, 0.0f, 1.1f),
       arc(0.5f, 1.1f, 0.5f, 35.0f, 145.0f)}}},
    {'D',
     {6,
      {line(0.0f, 0.0f, 0.0f, 1.6f), line(0.0f, 0.0f, 0.4f, 0.0f), line(0.0f, 1.6f, 0.4f, 1.6f),
       arc(0.4f, 0.6f, 0.6f, 270.0f, 90.0f), line(1.0f, 0.6f, 1.0f, 1.0f),
       arc(0.4f, 1.0f, 0.6f, 0.0f, 90.0f)}}},
    {'E',
     {4,
      {line(0.0f, 0.0f, 0.0f, 1.6f), line(0.0f, 0.0f, 1.0f, 0.0f), line(0.0f, 0.8f, 0.8f, 0.8f),
       line(0.0f, 1.6f, 1.0f, 1.6f)}}},
    {'F',
     {3,
      {line(0.0f, 0.0f, 0.0f, 1.6f), line(0.0f, 0.0f, 1.0f, 0.0f), line(0.0f, 0.8f, 0.8f, 0.8f)}}},
    {'I',
     {3,
      {line(0.5f, 0.0f, 0.5f, 1.6f), line(0.2f, 0.0f, 0.8f, 0.0f), line(0.2f, 1.6f, 0.8f, 1.6f)}}},
    {'L', {2, {line(0.0f, 0.0f, 0.0f, 1.6f), line(0.0f, 1.6f, 1.0f, 1.6f)}}},
    {'N',
     {3,
      {line(0.0f, 1.6f, 0.0f, 0.0f), line(0.0f, 0.0f, 1.0f, 1.6f), line(1.0f, 1.6f, 1.0f, 0.0f)}}},
    {'O',
     {4,
      {arc(0.5f, 0.6f, 0.5f, 180.0f, 180.0f), arc(0.5f, 1.0f, 0.5f, 0.0f, 180.0f),
       line(0.0f, 0.6f, 0.0f, 1.0f), line(1.0f, 0.6f, 1.0f, 1.0f)}}},
    {'P',
     {4,
      {line(0.0f, 0.0f, 0.0f, 1.6f), line(0.0f, 0.0f, 0.55f, 0.0f),
       arc(0.55f, 0.42f, 0.42f, 270.0f, 180.0f), line(0.0f, 0.84f, 0.55f, 0.84f)}}},
    {'S', {2, {arc(0.5f, 0.4f, 0.4f, 90.0f, 240.0f), arc(0.5f, 1.2f, 0.4f, 270.0f, 240.0f)}}},
    {'T', {2, {line(0.0f, 0.0f, 1.0f, 0.0f), line(0.5f, 0.0f, 0.5f, 1.6f)}}},
    {'U',
     {3,
      {line(0.0f, 0.0f, 0.0f, 1.1f), arc(0.5f, 1.1f, 0.5f, 0.0f, 180.0f),
       line(1.0f, 0.0f, 1.0f, 1.1f)}}},
    // The symbols are centred on (0.5, 0.8) and bolder than the letters: each check and cross
    // stroke is its centre line and one 0.06 to either side, each bar is two lines
    // with flat ends, and the square's inside is filled with lines closer than a stroke's width.
    {kGlyphCheck,
     {6,
      {line(0.0357f, 0.8905f, 0.3557f, 1.2405f), line(0.1243f, 0.8095f, 0.4443f, 1.1595f),
       line(0.4503f, 1.2327f, 0.9703f, 0.4327f), line(0.3497f, 1.1673f, 0.8697f, 0.3673f),
       line(0.08f, 0.85f, 0.4f, 1.2f), line(0.4f, 1.2f, 0.92f, 0.4f)}}},
    {kGlyphCross,
     {6,
      {line(0.0765f, 0.4413f, 0.8365f, 1.2413f), line(0.1635f, 0.3587f, 0.9235f, 1.1587f),
       line(0.8365f, 0.3587f, 0.0765f, 1.1587f), line(0.9235f, 0.4413f, 0.1635f, 1.2413f),
       line(0.12f, 0.4f, 0.88f, 1.2f), line(0.88f, 0.4f, 0.12f, 1.2f)}}},
    {kGlyphSquare,
     {7,
      {line(0.15f, 0.45f, 0.85f, 0.45f), line(0.85f, 0.45f, 0.85f, 1.15f),
       line(0.85f, 1.15f, 0.15f, 1.15f), line(0.15f, 1.15f, 0.15f, 0.45f),
       line(0.15f, 0.625f, 0.85f, 0.625f), line(0.15f, 0.8f, 0.85f, 0.8f),
       line(0.15f, 0.975f, 0.85f, 0.975f)}}},
    {kGlyphPause,
     {8,
      {line(0.18f, 0.4f, 0.18f, 1.2f), line(0.3f, 0.4f, 0.3f, 1.2f), line(0.18f, 0.4f, 0.3f, 0.4f),
       line(0.18f, 1.2f, 0.3f, 1.2f), line(0.7f, 0.4f, 0.7f, 1.2f), line(0.82f, 0.4f, 0.82f, 1.2f),
       line(0.7f, 0.4f, 0.82f, 0.4f), line(0.7f, 1.2f, 0.82f, 1.2f)}}},
};

float dist_to_line(const Stroke& s, float px, float py) {
    const float vx = s.c - s.a;
    const float vy = s.d - s.b;
    const float len2 = vx * vx + vy * vy;
    float t = len2 > 0.0f ? ((px - s.a) * vx + (py - s.b) * vy) / len2 : 0.0f;
    t = std::clamp(t, 0.0f, 1.0f);
    return std::hypot(px - (s.a + t * vx), py - (s.b + t * vy));
}

float dist_to_arc(const Stroke& s, float px, float py) {
    const float dx = px - s.a;
    const float dy = py - s.b;
    const float dist = std::hypot(dx, dy);
    if (s.e >= 360.0f) {
        return std::fabs(dist - s.c);
    }
    const float angle = std::atan2(dy, dx) * 180.0f / kSaverPi;
    const float rel = std::fmod(angle - s.d + 720.0f, 360.0f);
    if (rel <= s.e) {
        return std::fabs(dist - s.c);
    }
    const float a0 = s.d * kSaverPi / 180.0f;
    const float a1 = (s.d + s.e) * kSaverPi / 180.0f;
    return std::min(std::hypot(px - (s.a + s.c * std::cos(a0)), py - (s.b + s.c * std::sin(a0))),
                    std::hypot(px - (s.a + s.c * std::cos(a1)), py - (s.b + s.c * std::sin(a1))));
}

} // namespace

float stroke_digit_distance(int digit, float px, float py) {
    // Nine is six turned half a turn about the path box's centre.
    if (digit == 9) {
        return stroke_digit_distance(6, 1.0f - px, kStrokeDigitPathH - py);
    }
    if (digit < 0 || digit > 9) {
        return 1e9f;
    }
    const GlyphDef& def = kGlyphs[digit];
    float best = 1e9f;
    for (size_t i = 0; i < def.count; i++) {
        const Stroke& s = def.strokes[i];
        best = std::min(best, s.arc ? dist_to_arc(s, px, py) : dist_to_line(s, px, py));
    }
    return best;
}

float stroke_glyph_distance(char c, float px, float py) {
    if (c >= '0' && c <= '9') {
        return stroke_digit_distance(c - '0', px, py);
    }
    for (const LetterDef& l : kLetters) {
        if (l.c != c) {
            continue;
        }
        float best = 1e9f;
        for (size_t i = 0; i < l.def.count; i++) {
            const Stroke& s = l.def.strokes[i];
            best = std::min(best, s.arc ? dist_to_arc(s, px, py) : dist_to_line(s, px, py));
        }
        return best;
    }
    return 1e9f;
}

int stroke_glyph_index(char c) {
    for (int i = 0; kStrokeGlyphChars[i] != '\0'; i++) {
        if (kStrokeGlyphChars[i] == c) {
            return i;
        }
    }
    return -1;
}

void StrokeGlyphSet::init(int32_t unit, float stroke) {
    clear();
    unit_ = std::max<int32_t>(1, unit);
    stroke_ = stroke;
    const auto u = static_cast<float>(unit_);
    w = static_cast<int32_t>(std::lround((1.0f + stroke) * u));
    h = static_cast<int32_t>(std::lround((kStrokeDigitPathH + stroke) * u));
}

void StrokeGlyphSet::ensure(char c) {
    const int i = stroke_glyph_index(c);
    if (i < 0 || w <= 0 || !glyphs_[static_cast<size_t>(i)].empty()) {
        return;
    }
    std::vector<uint8_t>& cov = glyphs_[static_cast<size_t>(i)];
    cov.assign(static_cast<size_t>(w) * h, 0);
    const auto u = static_cast<float>(unit_);
    const float half = stroke_ / 2.0f;
    for (int32_t y = 0; y < h; y++) {
        const float py = (static_cast<float>(y) + 0.5f) / u - half;
        for (int32_t x = 0; x < w; x++) {
            const float px = (static_cast<float>(x) + 0.5f) / u - half;
            const float edge = edge_coverage((half - stroke_glyph_distance(c, px, py)) * u);
            cov[static_cast<size_t>(y) * w + x] = static_cast<uint8_t>(std::lround(edge * 255.0f));
        }
    }
}

const uint8_t* StrokeGlyphSet::coverage(char c) const {
    const int i = stroke_glyph_index(c);
    if (i < 0 || glyphs_[static_cast<size_t>(i)].empty()) {
        return nullptr;
    }
    return glyphs_[static_cast<size_t>(i)].data();
}

uint8_t StrokeGlyphSet::at(char c, int32_t gx, int32_t gy) const {
    const int i = stroke_glyph_index(c);
    if (i < 0 || gx < 0 || gy < 0 || gx >= w || gy >= h) {
        return 0;
    }
    const std::vector<uint8_t>& cov = glyphs_[static_cast<size_t>(i)];
    return cov.empty() ? 0 : cov[static_cast<size_t>(gy) * w + gx];
}

size_t StrokeGlyphSet::heap_bytes() const {
    size_t total = 0;
    for (const std::vector<uint8_t>& g : glyphs_) {
        total += buffer_bytes(g);
    }
    return total;
}

void StrokeGlyphSet::clear() {
    for (std::vector<uint8_t>& g : glyphs_) {
        release_buffer(g);
    }
}

uint8_t StrokeDigitSet::at(int digit, int32_t gx, int32_t gy) const {
    if (digit < 0 || digit > 9 || gx < 0 || gy < 0 || gx >= w || gy >= h) {
        return 0;
    }
    return coverage[(static_cast<size_t>(digit) * h + gy) * w + gx];
}

size_t StrokeDigitSet::heap_bytes() const {
    return buffer_bytes(coverage);
}

void StrokeDigitSet::clear() {
    release_buffer(coverage);
    w = 0;
    h = 0;
}

void build_stroke_digits(int32_t unit, float stroke, StrokeDigitSet& out) {
    const auto u = static_cast<float>(std::max<int32_t>(1, unit));
    out.w = static_cast<int32_t>(std::lround((1.0f + stroke) * u));
    out.h = static_cast<int32_t>(std::lround((kStrokeDigitPathH + stroke) * u));
    out.coverage.assign(static_cast<size_t>(out.w) * out.h * 10, 0);
    const float half = stroke / 2.0f;
    for (int digit = 0; digit < 10; digit++) {
        uint8_t* cov = &out.coverage[static_cast<size_t>(digit) * out.w * out.h];
        for (int32_t y = 0; y < out.h; y++) {
            const float py = (static_cast<float>(y) + 0.5f) / u - half;
            for (int32_t x = 0; x < out.w; x++) {
                const float px = (static_cast<float>(x) + 0.5f) / u - half;
                const float edge = edge_coverage((half - stroke_digit_distance(digit, px, py)) * u);
                cov[static_cast<size_t>(y) * out.w + x] =
                    static_cast<uint8_t>(std::lround(edge * 255.0f));
            }
        }
    }
}

void build_glyph_halo(const uint8_t* cov, int32_t w, int32_t h, int32_t radius,
                      std::vector<uint8_t>& out) {
    radius = std::max<int32_t>(1, radius);
    const int32_t ow = w + 2 * radius;
    const int32_t oh = h + 2 * radius;
    // The widening and the blur's three passes together reach under `radius` px, so the shade
    // has faded out before the edge of the box (from kStrokeHaloMinRadius up).
    const int32_t reach = radius - 1;
    const int32_t soften = std::max<int32_t>(1, (reach - radius / 3) / 3);
    const int32_t grow = std::clamp<int32_t>(radius / 3, 0, std::max(0, reach - 3 * soften));
    std::vector<float> grid(static_cast<size_t>(ow) * oh, 0.0f);
    std::vector<float> wide(grid.size());
    std::vector<float> tmp(grid.size());
    for (int32_t y = 0; y < h; y++) {
        for (int32_t x = 0; x < w; x++) {
            grid[static_cast<size_t>(y + radius) * ow + x + radius] =
                static_cast<float>(cov[static_cast<size_t>(y) * w + x]) / 255.0f;
        }
    }
    // Widen the strokes so the blur leaves a body of shade behind them, not a faint rim.
    for (int32_t y = 0; y < oh; y++) {
        for (int32_t x = 0; x < ow; x++) {
            float most = 0.0f;
            for (int32_t dy = -grow; dy <= grow; dy++) {
                const int32_t yy = std::clamp(y + dy, 0, oh - 1);
                for (int32_t dx = -grow; dx <= grow; dx++) {
                    const int32_t xx = std::clamp(x + dx, 0, ow - 1);
                    most = std::max(most, grid[static_cast<size_t>(yy) * ow + xx]);
                }
            }
            wide[static_cast<size_t>(y) * ow + x] = most;
        }
    }
    box_blur(wide.data(), ow, oh, soften, false, false, tmp.data(), 3);
    out.resize(wide.size());
    for (size_t i = 0; i < wide.size(); i++) {
        out[i] = static_cast<uint8_t>(std::lround(std::clamp(wide[i], 0.0f, 1.0f) * 255.0f));
    }
}

void build_stroke_halo(const StrokeDigitSet& digits, int32_t radius, StrokeDigitSet& out) {
    radius = std::max<int32_t>(1, radius);
    out.w = digits.w + 2 * radius;
    out.h = digits.h + 2 * radius;
    const size_t each = static_cast<size_t>(out.w) * out.h;
    out.coverage.assign(each * 10, 0);
    std::vector<uint8_t> halo;
    for (int digit = 0; digit < 10; digit++) {
        build_glyph_halo(&digits.coverage[static_cast<size_t>(digit) * digits.w * digits.h],
                         digits.w, digits.h, radius, halo);
        std::copy(halo.begin(), halo.end(),
                  out.coverage.begin() + static_cast<std::ptrdiff_t>(each) * digit);
    }
}

} // namespace helix::ui

#endif // HELIX_ENABLE_SCREENSAVER
