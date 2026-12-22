// SPDX-License-Identifier: GPL-3.0-or-later

#include "../../include/gcode_raster.h"
#include "../test_helpers/sample_checks.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <utility>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix::gcode;

namespace {

/// A surface with a guard band around it, to catch out-of-bounds writes.
struct Surface {
    static constexpr int kGuard = 4;
    int w, h;
    std::vector<uint8_t> mem;

    Surface(int width, int height) : w(width), h(height) {
        mem.assign(static_cast<size_t>((w + 2 * kGuard) * (h + 2 * kGuard) * 4), 0);
    }

    size_t stride() const {
        return static_cast<size_t>(w + 2 * kGuard) * 4;
    }

    RasterTarget target() {
        // Point the target at the inner region; the guard band surrounds it.
        uint8_t* origin = mem.data() + kGuard * stride() + static_cast<size_t>(kGuard) * 4;
        return RasterTarget{origin, stride(), w, h};
    }

    uint8_t channel(int x, int y, int c) const {
        return *(mem.data() + static_cast<size_t>(y + kGuard) * stride() +
                 static_cast<size_t>(x + kGuard) * 4 + c);
    }

    bool pixel_set(int x, int y) const {
        const uint8_t* p = mem.data() + static_cast<size_t>(y + kGuard) * stride() +
                           static_cast<size_t>(x + kGuard) * 4;
        return p[0] || p[1] || p[2] || p[3];
    }

    bool guard_band_clean() const {
        const int fw = w + 2 * kGuard;
        for (int y = 0; y < h + 2 * kGuard; ++y) {
            for (int x = 0; x < fw; ++x) {
                const bool inside =
                    (x >= kGuard && x < kGuard + w && y >= kGuard && y < kGuard + h);
                if (inside) {
                    continue;
                }
                const uint8_t* p =
                    mem.data() + static_cast<size_t>(y) * stride() + static_cast<size_t>(x) * 4;
                if (p[0] || p[1] || p[2] || p[3]) {
                    return false;
                }
            }
        }
        return true;
    }

    /// Rows touched in a given column, and whether they form one contiguous run.
    void column_coverage(int x, int& count, bool& contiguous) const {
        int first = -1, last = -1;
        count = 0;
        for (int y = 0; y < h; ++y) {
            if (pixel_set(x, y)) {
                ++count;
                if (first < 0) {
                    first = y;
                }
                last = y;
            }
        }
        contiguous = (count == 0) || (last - first + 1 == count);
    }
};

constexpr uint32_t kOpaqueWhite = 0xFFFFFFFFu;

} // namespace

// One width formula: width N is N contiguous rows, identical between AA and non-AA.

TEST_CASE("a thick line of width N is N touching lines, centered on the core", "[gcode_raster]") {
    // The float offsets carry the symmetry; round_offset's floor(x + 0.5) carries the
    // contiguity, since an even count cannot be both in integer pixels.
    for (int width = 1; width <= 12; ++width) {
        CAPTURE(width);
        float offs[kMaxThickLineOffsets];
        const int n = thick_line_offsets(width, offs);
        REQUIRE(n == width);
        float sum = 0.0f;
        std::vector<int> rounded;
        for (int i = 0; i < n; ++i) {
            sum += offs[i];
            rounded.push_back(round_offset(offs[i]));
        }
        CHECK(sum == Catch::Approx(0.0f).margin(1e-4));
        std::sort(rounded.begin(), rounded.end());
        for (size_t i = 1; i < rounded.size(); ++i) {
            REQUIRE(rounded[i] - rounded[i - 1] == 1);
        }
    }
    for (int width = 1; width <= 8; ++width) {
        Surface s(24, 24);
        auto t = s.target();
        thick_line(t, 12, 2, 12, 21, kOpaqueWhite, width, Aa::Off);
        int first = -1, last = -1, count = 0;
        for (int x = 0; x < 24; ++x) {
            if (s.pixel_set(x, 12)) {
                ++count;
                first = first < 0 ? x : first;
                last = x;
            }
        }
        CAPTURE(width, count);
        REQUIRE(count == width);
        REQUIRE(last - first + 1 == count);
    }
}

TEST_CASE("AA and non-AA agree on rasterized thickness", "[gcode_raster]") {
    // Turning SSAO on must not change how thick an extrusion draws.
    for (int width = 1; width <= 8; ++width) {
        Surface off(24, 24), on(24, 24);
        auto t_off = off.target();
        auto t_on = on.target();
        thick_line(t_off, 2, 12, 21, 12, kOpaqueWhite, width, Aa::Off);
        thick_line(t_on, 2, 12, 21, 12, kOpaqueWhite, width, Aa::On);

        int c_off = 0, c_on = 0;
        bool k_off = false, k_on = false;
        off.column_coverage(12, c_off, k_off);
        on.column_coverage(12, c_on, k_on);

        CAPTURE(width, c_off, c_on);
        REQUIRE(c_off == c_on);
        REQUIRE(k_off);
        REQUIRE(k_on);
    }
}

TEST_CASE("a degenerate zero-length line still marks its own pixel", "[gcode_raster]") {
    for (Aa aa : {Aa::Off, Aa::On}) {
        Surface s(16, 16);
        auto t = s.target();
        thick_line(t, 8, 8, 8, 8, kOpaqueWhite, 3, aa);
        REQUIRE(s.pixel_set(8, 8));
    }
}

TEST_CASE("clipping: a line running off-surface writes nothing outside it", "[gcode_raster]") {
    for (Aa aa : {Aa::Off, Aa::On}) {
        Surface s(16, 16);
        auto t = s.target();
        thick_line(t, -40, 8, 60, 9, kOpaqueWhite, 6, aa);
        REQUIRE(s.guard_band_clean());
    }
}

TEST_CASE("blend overwrites, blend_coverage composites by coverage", "[gcode_raster]") {
    // blend() writes all four channels whatever the alpha: it is not compositing.
    Surface o(8, 8);
    blend(o.target(), 4, 4, 0xFF112233u);
    CHECK(o.channel(4, 4, 0) == 0x33); // B
    CHECK(o.channel(4, 4, 1) == 0x22); // G
    CHECK(o.channel(4, 4, 2) == 0x11); // R
    CHECK(o.channel(4, 4, 3) == 0xFF);
    blend(o.target(), 4, 4, 0x00000000u);
    CHECK(o.channel(4, 4, 3) == 0x00);

    struct Row {
        const char* name;
        std::vector<std::pair<uint32_t, uint8_t>> writes; ///< color, coverage
        int b_lo, b_hi, r_lo, r_hi, a_lo, a_hi;
    };
    const Row rows[] = {
        {"zero coverage", {{0xFFFFFFu, 0}}, 0, 0, 0, 0, 0, 0},
        {"full coverage", {{0x112233u, 255}}, 0x33, 0x33, 0x11, 0x11, 255, 255},
        {"half white over black", {{0x000000u, 255}, {0xFFFFFFu, 128}}, 1, 254, 1, 254, 253, 255},
        {"quarter red, quarter blue",
         {{0xFF0000u, 64}, {0x0000FFu, 64}},
         126,
         128,
         126,
         128,
         128,
         128},
    };
    for (const auto& r : rows) {
        INFO(r.name);
        Surface s(8, 8);
        for (const auto& [color, coverage] : r.writes) {
            blend_coverage(s.target(), 4, 4, color, coverage);
        }
        const int b = s.channel(4, 4, 0), red = s.channel(4, 4, 2), a = s.channel(4, 4, 3);
        CHECK((b >= r.b_lo && b <= r.b_hi));
        CHECK((red >= r.r_lo && red <= r.r_hi));
        CHECK((a >= r.a_lo && a <= r.a_hi));
    }
}

TEST_CASE("both blends bounds-check every write", "[gcode_raster]") {
    Surface s(8, 8);
    auto t = s.target();
    for (auto xy : {std::pair<int, int>{-1, 4}, {8, 4}, {4, -1}, {4, 8}}) {
        blend(t, xy.first, xy.second, 0xFFFFFFFFu);
        blend_coverage(t, xy.first, xy.second, 0xFFFFFFu, 255);
    }
    REQUIRE(s.guard_band_clean());
}

TEST_CASE("an AA line entering from off-surface lands on the right side of row 0",
          "[gcode_raster]") {
    // Coordinates reach the rasterizer unclipped. Wu splits a column by the fraction above
    // floor(intery), so truncating toward zero would misplace the weight for (-1, 0). The
    // same line 4 px further in, on a larger surface, is the oracle.
    const uint32_t color = 0x00CC44;
    for (const bool steep : {false, true}) {
        CAPTURE(steep);
        Surface s(steep ? 8 : 24, steep ? 24 : 8);
        Surface ref(steep ? 12 : 24, steep ? 24 : 12);
        if (steep) {
            line(s.target(), -2, 0, 3, 20, color, Aa::On);
            line(ref.target(), 2, 0, 7, 20, color, Aa::On);
        } else {
            line(s.target(), 0, -2, 20, 3, color, Aa::On);
            line(ref.target(), 0, 2, 20, 7, color, Aa::On);
        }
        for (int y = 0; y < s.h; ++y) {
            for (int x = 0; x < s.w; ++x) {
                CAPTURE(x, y);
                REQUIRE(s.channel(x, y, 3) == ref.channel(steep ? x + 4 : x, steep ? y : y + 4, 3));
            }
        }
        CHECK(s.pixel_set(steep ? 0 : 6, steep ? 6 : 0));
        CHECK(s.guard_band_clean());
    }
}

// stroke_selection_rim(): the white silhouette, taken from the boundary of the alpha tag.

namespace {

/// Fill a rectangle with the tag, at an arbitrary opaque colour.
void fill_tagged(Surface& s, int x0, int y0, int x1, int y1) {
    for (int y = y0; y <= y1; ++y) {
        for (int x = x0; x <= x1; ++x) {
            blend(s.target(), x, y, (static_cast<uint32_t>(kSelectedAlpha) << 24) | 0x336699);
        }
    }
}

bool is_white(const Surface& s, int x, int y) {
    return s.channel(x, y, 0) == 0xFF && s.channel(x, y, 1) == 0xFF && s.channel(x, y, 2) == 0xFF;
}

constexpr uint32_t kWhite = 0xFFFFFF;

} // namespace

TEST_CASE("the rim traces the tagged boundary at the requested width", "[gcode_raster]") {
    Surface s(20, 20);
    fill_tagged(s, 5, 5, 14, 14);
    stroke_selection_rim(s.target(), 1, 1, kWhite, ChannelOrder::Bgra);
    CHECK(is_white(s, 5, 5));
    CHECK(is_white(s, 14, 14));
    CHECK(is_white(s, 5, 10));
    CHECK(is_white(s, 10, 14));
    CHECK_FALSE(is_white(s, 6, 6));
    CHECK_FALSE(is_white(s, 10, 10));
    CHECK_FALSE(s.pixel_set(4, 4));
    CHECK_FALSE(s.pixel_set(15, 15));
    CHECK(s.guard_band_clean());

    Surface wide(20, 20);
    fill_tagged(wide, 4, 4, 15, 15);
    stroke_selection_rim(wide.target(), 2, 1, kWhite, ChannelOrder::Bgra);
    CHECK(is_white(wide, 4, 9));
    CHECK(is_white(wide, 5, 9));
    CHECK_FALSE(is_white(wide, 6, 9));

    // Off-canvas counts as outside, so a partly scrolled object keeps its rim.
    Surface cut(16, 16);
    fill_tagged(cut, 0, 0, 7, 15);
    stroke_selection_rim(cut.target(), 1, 1, kWhite, ChannelOrder::Bgra);
    CHECK(is_white(cut, 0, 8));
    CHECK(is_white(cut, 7, 8));
    CHECK_FALSE(is_white(cut, 4, 8));
    CHECK(cut.guard_band_clean());
}

// A sloped wall is a stack of offset strokes; the rim must not fill its face.
TEST_CASE("a staircase edge gets a rim, not a flood", "[gcode_raster]") {
    Surface s(40, 40);
    // Each row shifted one pixel right of the row below: a 45-degree wall.
    for (int y = 0; y < 30; ++y) {
        fill_tagged(s, 5 + y / 2, 5 + y, 30, 5 + y);
    }
    stroke_selection_rim(s.target(), 1, 1, kWhite, ChannelOrder::Bgra);

    int white = 0, tagged_total = 0;
    for (int y = 0; y < 40; ++y) {
        for (int x = 0; x < 40; ++x) {
            if (s.channel(x, y, 3) == kSelectedAlpha) {
                ++tagged_total;
                if (is_white(s, x, y)) {
                    ++white;
                }
            }
        }
    }
    REQUIRE(tagged_total > 0);
    REQUIRE(white > 0);
    // A rim is a boundary, so a small minority of the area.
    CHECK(white * 2 < tagged_total);
}

TEST_CASE("a one-pixel seam inside the object is not outlined", "[gcode_raster]") {
    // Sparse infill leaves pinholes between strokes. With gap_px = 1 every one of
    // them reads as the outside and the interior fills with speckle.
    Surface s(20, 20);
    fill_tagged(s, 4, 4, 15, 15);
    // Punch a single untagged pixel in the middle.
    blend(s.target(), 10, 10, 0xFF000000u | 0x112233);

    stroke_selection_rim(s.target(), 2, 2, kWhite, ChannelOrder::Bgra);

    CHECK_FALSE(is_white(s, 9, 10));
    CHECK_FALSE(is_white(s, 11, 10));
    CHECK_FALSE(is_white(s, 10, 9));
    CHECK_FALSE(is_white(s, 10, 11));
    // The real boundary still gets its rim.
    CHECK(is_white(s, 4, 10));
}

TEST_CASE("a hole deeper than the gap threshold IS outlined", "[gcode_raster]") {
    // The counterpart to the seam case: a genuine hole through the object is a
    // real contour and Orca outlines it too. Suppressing every interior boundary
    // would be the wrong cure.
    Surface s(24, 24);
    fill_tagged(s, 4, 4, 19, 19);
    for (int y = 10; y <= 13; ++y) {
        for (int x = 10; x <= 13; ++x) {
            blend(s.target(), x, y, 0xFF000000u | 0x112233);
        }
    }
    stroke_selection_rim(s.target(), 2, 2, kWhite, ChannelOrder::Bgra);
    CHECK(is_white(s, 9, 11));
    CHECK(is_white(s, 14, 11));
}

TEST_CASE("untagged pixels are never recoloured", "[gcode_raster]") {
    Surface s(20, 20);
    // A fully opaque neighbour object butted right up against the tagged one.
    for (int y = 4; y <= 15; ++y) {
        for (int x = 4; x <= 9; ++x) {
            blend(s.target(), x, y, 0xFF000000u | 0x112233);
        }
    }
    fill_tagged(s, 10, 4, 15, 15);
    stroke_selection_rim(s.target(), 2, 2, kWhite, ChannelOrder::Bgra);

    for (int y = 4; y <= 15; ++y) {
        for (int x = 4; x <= 9; ++x) {
            CHECK(s.channel(x, y, 2) == 0x11);
            CHECK(s.channel(x, y, 1) == 0x22);
            CHECK(s.channel(x, y, 0) == 0x33);
        }
    }
    // And the tagged object still gets a rim along the shared border, because a
    // neighbour occluding it is exactly where its visible contour ends.
    CHECK(is_white(s, 10, 10));
}

// The rim writes RGB and leaves alpha alone. That is what lets the pass run more
// than once over the same buffer without the second run reading its own output
// as a boundary and eating inward a pixel at a time.
TEST_CASE("the rim pass is idempotent", "[gcode_raster]") {
    Surface a(20, 20);
    fill_tagged(a, 5, 5, 14, 14);
    stroke_selection_rim(a.target(), 2, 2, kWhite, ChannelOrder::Bgra);
    std::vector<uint8_t> once = a.mem;

    stroke_selection_rim(a.target(), 2, 2, kWhite, ChannelOrder::Bgra);
    CHECK(a.mem == once);
}

TEST_CASE("degenerate rim parameters are a no-op, not a crash", "[gcode_raster]") {
    Surface s(16, 16);
    fill_tagged(s, 4, 4, 11, 11);
    std::vector<uint8_t> before = s.mem;

    stroke_selection_rim(s.target(), 0, 2, kWhite, ChannelOrder::Bgra);
    CHECK(s.mem == before);
    stroke_selection_rim(s.target(), 2, 0, kWhite, ChannelOrder::Bgra);
    CHECK(s.mem == before);

    RasterTarget null_target{nullptr, 0, 16, 16};
    stroke_selection_rim(null_target, 2, 2, kWhite, ChannelOrder::Bgra); // must not dereference
}

// blend_coverage() accumulates alpha, so an antialiased edge on an UNSELECTED
// object can land on the tag value by chance and pick up a stray white pixel.
TEST_CASE("accumulated coverage never lands on the reserved tag value", "[gcode_raster]") {
    Surface s(4, 4);
    // Drive the accumulator across its whole range looking for the tag.
    helix::test::SampleChecks samples;
    for (int first = 1; first < 255; ++first) {
        for (int second = 1; second < 255; ++second) {
            Surface t(4, 4);
            blend_coverage(t.target(), 1, 1, 0x336699, static_cast<uint8_t>(first));
            blend_coverage(t.target(), 1, 1, 0x336699, static_cast<uint8_t>(second));
            SAMPLE_REQUIRE(samples, t.channel(1, 1, 3) != kSelectedAlpha, first * 255 + second);
            SAMPLE_REQUIRE(samples, t.channel(1, 1, 3) != kExcludedAlpha, first * 255 + second);
        }
    }
    samples.done(254 * 254 * 2);
}

// The first write into a transparent pixel takes its own path, without the accumulator.
TEST_CASE("a single coverage write never lands on the reserved tag value", "[gcode_raster]") {
    for (int coverage = 1; coverage < 256; ++coverage) {
        Surface t(4, 4);
        blend_coverage(t.target(), 1, 1, 0x336699, static_cast<uint8_t>(coverage));
        CAPTURE(coverage);
        // Painted at all, and not carrying the tag. Both halves matter: an alpha
        // of 0 would satisfy "not tagged" while erasing the stroke.
        REQUIRE(t.channel(1, 1, 3) != 0);
        REQUIRE(t.channel(1, 1, 3) != kSelectedAlpha);
        REQUIRE(t.channel(1, 1, 3) != kExcludedAlpha);
    }
}

namespace {
/// Deliberately not grey, and with three distinct channel values, so a swapped
/// or dropped channel cannot alias onto a correct answer.
constexpr uint32_t kOutlineToken = 0xFF6B35;
} // namespace

TEST_CASE("the rim color lands in the buffer's byte order", "[gcode_raster]") {
    // Bgra is ARGB8888 in memory (the 2D caches), Rgba a GL readback.
    for (const auto order : {ChannelOrder::Bgra, ChannelOrder::Rgba}) {
        const bool bgra = order == ChannelOrder::Bgra;
        CAPTURE(bgra);
        Surface s(20, 20);
        fill_tagged(s, 5, 5, 14, 14);
        stroke_selection_rim(s.target(), 1, 1, kOutlineToken, order);
        CHECK(s.channel(5, 5, bgra ? 2 : 0) == 0xFF); // R
        CHECK(s.channel(5, 5, 1) == 0x6B);            // G
        CHECK(s.channel(5, 5, bgra ? 0 : 2) == 0x35); // B
        CHECK(s.channel(5, 5, 3) == kSelectedAlpha);  // the tag survives
    }
}

// Exclusion hatch: red stripes over every kExcludedAlpha pixel, nowhere else.

namespace {
constexpr uint32_t kGreyBody = 0x808080;
constexpr uint32_t kHatch = 0xFF3B30;

/// Fill [x0, x1] x [y0, y1] with grey carrying `alpha`.
void fill_alpha(Surface& s, int x0, int y0, int x1, int y1, uint8_t alpha) {
    for (int y = y0; y <= y1; ++y) {
        for (int x = x0; x <= x1; ++x) {
            blend(s.target(), x, y, (static_cast<uint32_t>(alpha) << 24) | kGreyBody);
        }
    }
}
} // namespace

TEST_CASE("the hatch stripes exactly the excluded pixels on the stripe phase", "[gcode_raster]") {
    // A bottom-up readback is striped so it leans the same way once flipped.
    for (const bool bottom_up : {false, true}) {
        CAPTURE(bottom_up);
        const auto order = bottom_up ? ChannelOrder::Rgba : ChannelOrder::Bgra;
        const auto rows = bottom_up ? RowOrder::BottomUp : RowOrder::TopDown;
        const int red = bottom_up ? 0 : 2;
        Surface s(24, 24);
        fill_alpha(s, 0, 0, 11, 23, kExcludedAlpha); // left half excluded
        fill_alpha(s, 12, 0, 23, 23, 255);           // right half plain
        stroke_exclusion_hatch(s.target(), 6, 2, kHatch, order, rows);

        int striped = 0;
        helix::test::SampleChecks samples;
        for (int y = 0; y < 24; ++y) {
            for (int x = 0; x < 24; ++x) {
                const bool want = x < 12 && (x + (bottom_up ? 23 - y : y)) % 6 < 2;
                const bool hatched = s.channel(x, y, red) == 0xFF && s.channel(x, y, 1) == 0x3B &&
                                     s.channel(x, y, 2 - red) == 0x30;
                SAMPLE_REQUIRE(samples, hatched == want, y * 100 + x);
                striped += want;
                // Alpha is never written: the tag survives for the next pass.
                SAMPLE_REQUIRE(samples, s.channel(x, y, 3) == (x < 12 ? kExcludedAlpha : 255),
                               y * 100 + x);
            }
        }
        samples.done(2 * 24 * 24);
        REQUIRE(striped > 0);
        REQUIRE(s.guard_band_clean());

        // Idempotent, and degenerate parameters change nothing.
        const auto once = s.mem;
        stroke_exclusion_hatch(s.target(), 6, 2, kHatch, order, rows);
        stroke_exclusion_hatch(s.target(), 1, 1, kHatch, order, rows);
        stroke_exclusion_hatch(s.target(), 6, 0, kHatch, order, rows);
        stroke_exclusion_hatch(s.target(), 6, 6, kHatch, order, rows);
        stroke_exclusion_hatch(RasterTarget{}, 6, 2, kHatch, order, rows);
        REQUIRE(s.mem == once);
    }
}

// Fractional-width strokes.
//
// A small preview puts an extrusion near one pixel wide. Snapped to whole
// pixels, infill lines 1.3 px apart leave an empty row every few lines and a
// solid fill reads as a dotted moire. The float thick_line() covers each pixel
// by the share of its area the stroke overlaps, so these cases pin that rule.

namespace {

/// Sum of alpha over the whole surface, in pixels of full coverage.
double total_coverage(const Surface& s) {
    double sum = 0.0;
    for (int y = 0; y < s.h; ++y) {
        for (int x = 0; x < s.w; ++x) {
            sum += s.channel(x, y, 3) / 255.0;
        }
    }
    return sum;
}

} // namespace

TEST_CASE("a fractional-width line covers its own area at any angle", "[gcode_raster]") {
    struct Case {
        float x0, y0, x1, y1;
    };
    // Horizontal, 45 degrees, steep: a diagonal crosses each column sqrt(2)
    // thicker than its width, and the area must still come out as width x length.
    const Case cases[] = {
        {4.0f, 20.3f, 36.0f, 20.3f}, {4.0f, 4.0f, 36.0f, 36.0f}, {10.2f, 3.0f, 18.7f, 37.0f}};
    for (const float width : {0.3f, 0.5f, 1.3f}) {
        for (const Case& c : cases) {
            Surface s(40, 40);
            thick_line(s.target(), c.x0, c.y0, c.x1, c.y1, kOpaqueWhite, width, Aa::On);
            const double length = std::hypot(c.x1 - c.x0, c.y1 - c.y0);
            CAPTURE(width, c.x0, c.y0, c.x1, c.y1);
            REQUIRE(total_coverage(s) == Catch::Approx(width * length).epsilon(0.03));
            REQUIRE(s.guard_band_clean());
        }
    }
}

TEST_CASE("two half-pixel lines through one pixel row fill it", "[gcode_raster]") {
    // Each covers half of row 10. Composited src-over they would stop at 75%
    // and the fill would read as translucent stripes.
    Surface s(24, 24);
    thick_line(s.target(), 2.0f, 10.25f, 22.0f, 10.25f, 0x336699u, 0.5f, Aa::On);
    thick_line(s.target(), 2.0f, 10.75f, 22.0f, 10.75f, 0x336699u, 0.5f, Aa::On);
    for (int x = 3; x < 21; ++x) {
        CAPTURE(x);
        REQUIRE(s.channel(x, 10, 3) >= 254);
        REQUIRE(s.channel(x, 9, 3) == 0);
        REQUIRE(s.channel(x, 11, 3) == 0);
    }
}

TEST_CASE("lines as wide as their spacing fill solid, with no moire rows", "[gcode_raster]") {
    // The preview case: 1.3 px lines on a 1.3 px pitch, as dense infill draws
    // at about 3 px/mm. Whole-pixel strokes leave every fourth row or so empty.
    constexpr float kPitch = 1.3f;
    Surface s(40, 40);
    for (int i = 0; i < 26; ++i) {
        const float y = 3.0f + kPitch * static_cast<float>(i);
        thick_line(s.target(), 2.0f, y, 38.0f, y, kOpaqueWhite, kPitch, Aa::On);
    }
    for (int y = 4; y < 34; ++y) {
        for (int x = 3; x < 37; ++x) {
            CAPTURE(x, y);
            REQUIRE(s.channel(x, y, 3) >= 250);
        }
    }
}

TEST_CASE("an aliased fractional-width stroke keeps its tag exact", "[gcode_raster]") {
    // A selected object draws aliased so the tag survives in the alpha byte;
    // coverage would overwrite it. Below a pixel it is still a whole pixel wide.
    Surface s(24, 24);
    const uint32_t tagged = (static_cast<uint32_t>(kSelectedAlpha) << 24) | 0x336699u;
    thick_line(s.target(), 2.6f, 10.7f, 21.4f, 10.7f, tagged, 0.5f, Aa::Off);
    int painted = 0;
    for (int y = 0; y < 24; ++y) {
        for (int x = 0; x < 24; ++x) {
            const uint8_t a = s.channel(x, y, 3);
            if (a != 0) {
                ++painted;
                REQUIRE(a == kSelectedAlpha);
                REQUIRE(y == 10);
            }
        }
    }
    REQUIRE(painted == 20); // columns 2..21, one row
}

TEST_CASE("a stroke far wider than the surface covers all of it and nothing else",
          "[gcode_raster]") {
    // Antialiased strokes have no width cap; the walk is clipped to the surface
    // instead, and the clip must not lose the edge rows or columns. Each pixel
    // write is bounds-checked anyway, so only the count of pixels visited shows
    // whether the walk stayed on the surface: at most one pixel past each edge.
    constexpr size_t kMostVisited = (16 + 2) * (12 + 2);
    for (const bool steep : {false, true}) {
        Surface s(16, 12);
        size_t visited = 0;
        if (steep) {
            visited = detail::line_coverage(s.target(), 8.0f, -500.0f, 8.3f, 500.0f, kOpaqueWhite,
                                            300.0f);
        } else {
            visited = detail::line_coverage(s.target(), -500.0f, 6.0f, 500.0f, 6.3f, kOpaqueWhite,
                                            300.0f);
        }
        CAPTURE(steep, visited);
        REQUIRE(visited <= kMostVisited);
        for (int y = 0; y < 12; ++y) {
            for (int x = 0; x < 16; ++x) {
                CAPTURE(x, y);
                REQUIRE(s.channel(x, y, 3) == 255);
            }
        }
        REQUIRE(s.guard_band_clean());
    }
}

TEST_CASE("a stroke with huge or NaN coordinates draws nothing and stays in range",
          "[gcode_raster]") {
    // Past +-2^31 a float has no int to truncate to, so an unclamped cast is
    // undefined behavior; a NaN compares false and slips through std::max.
    const float nan = std::nanf("");
    const float inf = std::numeric_limits<float>::infinity();
    struct Case {
        float x0, y0, x1, y1, width;
    };
    const Case cases[] = {
        {1e30f, 1e30f, 3e30f, 2e30f, 2.0f},     // far off the high side
        {-3e30f, -1e30f, -1e30f, -2e30f, 2.0f}, // far off the low side
        {1e30f, 5.0f, 2e30f, 5.5f, 2.0f},       // high columns, rows on the surface
        {2.0f, 1e30f, 10.0f, 1e30f, 2.0f},      // columns on the surface, high rows
        {nan, 5.0f, 10.0f, 5.0f, 2.0f},         {2.0f, nan, 10.0f, 5.0f, 2.0f},
        {2.0f, 5.0f, 10.0f, nan, 2.0f},         {2.0f, 5.0f, inf, 5.0f, 2.0f},
        {2.0f, 5.0f, 10.0f, 6.0f, nan},
    };
    for (const Case& c : cases) {
        CAPTURE(c.x0, c.y0, c.x1, c.y1, c.width);
        Surface s(16, 12);
        const size_t visited =
            detail::line_coverage(s.target(), c.x0, c.y0, c.x1, c.y1, kOpaqueWhite, c.width);
        REQUIRE(visited <= (16 + 2) * (12 + 2));
        for (int y = 0; y < 12; ++y) {
            for (int x = 0; x < 16; ++x) {
                CAPTURE(x, y);
                REQUIRE(s.channel(x, y, 3) == 0);
            }
        }
        REQUIRE(s.guard_band_clean());
    }
}
