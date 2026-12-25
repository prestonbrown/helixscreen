// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

/// @file gcode_raster.h
/// Software rasterizers for the G-code preview.
///
/// These bypass the LVGL draw API deliberately: the AD5M's draw pipeline cannot
/// render the segment counts a sliced model produces, and the ghost pass runs on
/// a background thread where LVGL APIs are off limits entirely. Both the solid
/// layer cache and the raw ghost buffer are plain ARGB8888 surfaces, so one unit
/// serves both — the caller supplies a RasterTarget describing whichever buffer
/// it owns.

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace helix::gcode {

/// A writable ARGB8888 surface. `stride` is bytes per row, which need not equal
/// `w * 4` (LVGL aligns its draw buffers). A default-constructed target has a
/// null `data` and every write against it is a no-op.
struct RasterTarget {
    uint8_t* data = nullptr;
    size_t stride = 0;
    int w = 0;
    int h = 0;
};

/// Whether a line is drawn aliased (Off) or antialiased (On). Each rasterizer
/// says how it antialiases.
enum class Aa { Off, On };

/// Byte order of the three colour channels in a RasterTarget.
///
/// Bgra is ARGB8888 as it sits in memory on little-endian, which is what every
/// LVGL draw buffer and the ghost buffer are. Rgba is what a `glReadPixels(...,
/// GL_RGBA, ...)` readback hands back, so the 3D path's surface has red and blue
/// the other way round.
///
/// Only stroke_selection_rim() and stroke_exclusion_hatch() take this. blend() and blend_coverage()
/// are ARGB8888-only: they are fed packed 0xAARRGGBB words by the line rasterizers and there is no
/// GL-side caller. Alpha is byte 3 in both layouts, which is why the selection tag itself needs no
/// such distinction.
enum class ChannelOrder { Bgra, Rgba };

/// Upper bound on the offsets a single aliased thick line can produce: its
/// fixed offset array. Antialiased strokes have no such limit.
inline constexpr int kMaxThickLineOffsets = 32;

/// Minimum segment length for which a perpendicular direction is meaningful.
/// Shorter than this and `dx/len` is noise, so the segment degenerates to a
/// single thin line.
///
/// Both the plain and AA thick-line paths use this one cutoff.
inline constexpr float kMinLineLength = 0.001f;

/// Perpendicular offsets, in pixels, for the parallel lines making up a thick
/// line of `width`. Writes the count into `out`, which must hold
/// kMaxThickLineOffsets entries, and returns it. The count is max(1, width) and
/// the offsets are symmetric about 0 (they sum to 0).
int thick_line_offsets(int width, float* out);

/// floor(v + 0.5f) — rounds halves toward +infinity.
///
/// Not std::round, which rounds halves AWAY from zero. An even width's offsets
/// are half-integers, and under std::round the -0.5 and +0.5 pair became -1 and
/// +1, skipping 0 entirely and drawing a hollow line.
inline int round_offset(float v) {
    return static_cast<int>(std::floor(v + 0.5f));
}

/// Alpha value reserved to mean "this pixel belongs to the selected object".
///
/// The render cache is ARGB8888 and the alpha channel is only ever asked whether
/// it is zero (apply_ssao's edge test) or handed to the blit, so one value out of
/// 256 is free to carry a tag. Tagging costs nothing: the selected object draws
/// exactly as it always did, one pass, same color, same width, with 254 in the
/// alpha byte instead of 255. A 0.4% opacity difference is not visible.
///
/// stroke_selection_rim() then derives the white silhouette from where those
/// pixels actually landed, rather than painting white in advance and hoping a
/// later pass covers the parts that should not show.
inline constexpr uint8_t kSelectedAlpha = 254;

/// Alpha value reserved to mean "this pixel belongs to an excluded object".
///
/// Same trick as kSelectedAlpha, one step down: the excluded object draws
/// opaque and aliased with 253 in the alpha byte, and stroke_exclusion_hatch()
/// later stripes exactly those pixels. When an object is both, kSelectedAlpha
/// wins: the rim needs the tag more than the stripes do.
inline constexpr uint8_t kExcludedAlpha = 253;

/// Alpha for a stroke that is NOT the selected object, with the reserved tag
/// rounded off.
///
/// Two things can land on a reserved tag by accident: a Wu edge pixel whose raw
/// coverage happens to be 254, and an accumulated src-over alpha that adds up to
/// it. Either way stroke_selection_rim() would find an isolated tagged pixel,
/// see no tagged neighbour in any of its four directions, and paint it white in
/// the middle of an unselected object; a stray kExcludedAlpha would pick up a
/// red stripe pixel the same way. 253, 254 and 255 are indistinguishable on
/// screen, so the collision is resolved upward.
///
/// The tag itself is written by blend(), which takes the alpha byte from the
/// caller's `argb` verbatim — a tagged stroke is always drawn aliased for
/// exactly that reason, so nothing that reaches here ever means to be tagged.
inline uint8_t untagged_alpha(uint8_t a) {
    return (a == kSelectedAlpha || a == kExcludedAlpha) ? 255 : a;
}

/// Overwrite one pixel. Not a composite despite the name, which is historical:
/// all four channels are written unconditionally from `argb`.
inline void blend(const RasterTarget& t, int x, int y, uint32_t argb) {
    if (t.data == nullptr || x < 0 || x >= t.w || y < 0 || y >= t.h) {
        return;
    }

    // ARGB8888 in memory is B, G, R, A on little-endian.
    uint8_t* pixel = t.data + static_cast<size_t>(y) * t.stride + static_cast<size_t>(x) * 4;
    pixel[0] = static_cast<uint8_t>(argb & 0xFF);         // B
    pixel[1] = static_cast<uint8_t>((argb >> 8) & 0xFF);  // G
    pixel[2] = static_cast<uint8_t>((argb >> 16) & 0xFF); // R
    pixel[3] = static_cast<uint8_t>((argb >> 24) & 0xFF); // A
}

/// ceil(2^24 / a) for a in 1..255 (entry 0 unused), so (x * table[a]) >> 24 is
/// exactly x / a for the 0..255*a numerators composite_coverage() divides, and the
/// product stays inside 32 bits.
inline constexpr struct CoverageReciprocalTable {
    uint32_t v[256];
    constexpr CoverageReciprocalTable() : v{} {
        for (uint32_t a = 1; a < 256; ++a) {
            v[a] = ((1u << 24) + a - 1) / a;
        }
    }
    constexpr uint32_t operator[](unsigned a) const {
        return v[a];
    }
} kCoverageReciprocal{};

/// floor(v / 255) of two 0..255*255 values at once, one in each half of `v`.
/// Exact over that range, and no lane carries into the other.
inline uint32_t div255_pair(uint32_t v) {
    return ((v + 0x00010001u + ((v >> 8) & 0x00FF00FFu)) >> 8) & 0x00FF00FFu;
}

/// Composite `rgb` (its top byte must be 0) onto the ARGB8888 pixel at `pixel`
/// at `coverage`, 1..255. The caller has checked the pixel is on its surface.
///
/// Alpha accumulates additively, saturating at opaque, rather than src-over.
/// Coverage here is the fraction of the pixel's area a stroke covers, and two
/// strokes of one object lying side by side cover disjoint parts of it: two
/// half-pixel infill lines through one pixel fill it, where src-over would stop
/// at 75% and leave a dense fill reading as a translucent, striped one. The
/// color mixes in proportion to what each write adds, so onto an opaque pixel
/// this is the ordinary coverage lerp.
inline void composite_coverage(uint8_t* pixel, uint32_t rgb, unsigned coverage) {
    // ARGB8888 is one little-endian word; red and blue share one multiply.
    uint32_t dst;
    std::memcpy(&dst, pixel, sizeof(dst));
    const unsigned dst_a = dst >> 24;
    uint32_t out;
    if (coverage == 255 || dst_a == 0) {
        // Full coverage or empty destination: just write
        out = (static_cast<uint32_t>(untagged_alpha(static_cast<uint8_t>(coverage))) << 24) | rgb;
    } else {
        // The new write's share of the result is coverage / new_a: all of an
        // opaque pixel's weight is coverage / 255, and a partly covered one
        // mixes by how much each write contributed.
        const unsigned new_a = std::min(255u, dst_a + coverage);
        const unsigned keep = new_a - coverage;
        const uint32_t rb = (rgb & 0x00FF00FFu) * coverage + (dst & 0x00FF00FFu) * keep;
        const uint32_t g = ((rgb >> 8) & 0xFFu) * coverage + ((dst >> 8) & 0xFFu) * keep;
        if (new_a == 255) {
            out = 0xFF000000u | div255_pair(rb) | (div255_pair(g) << 8);
        } else {
            // x / new_a as a multiply and shift: a hardware divide is tens of
            // cycles on the MIPS and ARM boards. Exact for every numerator a
            // channel can produce.
            const uint32_t recip = kCoverageReciprocal[new_a];
            const uint32_t r = ((rb >> 16) * recip) >> 24;
            const uint32_t b = ((rb & 0xFFFFu) * recip) >> 24;
            out = (static_cast<uint32_t>(untagged_alpha(static_cast<uint8_t>(new_a))) << 24) |
                  (r << 16) | (((g * recip) >> 24) << 8) | b;
        }
    }
    std::memcpy(pixel, &out, sizeof(out));
}

/// composite_coverage() at (x, y), a no-op off the surface or at zero coverage.
/// The alpha bits of `rgb` are ignored.
inline void blend_coverage(const RasterTarget& t, int x, int y, uint32_t rgb, uint8_t coverage) {
    if (t.data == nullptr || x < 0 || x >= t.w || y < 0 || y >= t.h || coverage == 0) {
        return;
    }
    composite_coverage(t.data + static_cast<size_t>(y) * t.stride + static_cast<size_t>(x) * 4,
                       rgb & 0x00FFFFFFu, coverage);
}

/// Draw a one-pixel line. Aa::Off is Bresenham writing through blend(); Aa::On
/// is Xiaolin Wu writing through blend_coverage(), which sets alpha per pixel
/// from coverage and so ignores the alpha bits of `argb`.
void line(const RasterTarget& t, int x0, int y0, int x1, int y1, uint32_t argb, Aa aa);

/// Draw a line `width` pixels thick, as `width` parallel lines offset along the
/// segment normal. AA and non-AA use the same offsets, so a given width is the
/// same thickness either way.
void thick_line(const RasterTarget& t, int x0, int y0, int x1, int y1, uint32_t argb, int width,
                Aa aa);

/// The whole-pixel width an aliased stroke of `width` pixels draws at: the
/// nearest integer, never below 1.
int whole_pixel_width(float width);

/**
 * @brief Draw a line `width` pixels thick between continuous points.
 *
 * Coordinates are continuous: pixel (x, y) covers [x, x+1) x [y, y+1), so a
 * point projected to 10.7 lies in pixel 10.
 *
 * With Aa::On every pixel is covered by the fraction of its area the stroke
 * overlaps, so a fractional width draws as itself: lines 1.3 px wide spaced
 * 1.3 px apart, or 0.5 px wide spaced 0.5 px apart, add up through
 * blend_coverage() into the solid fill they are, where whole-pixel strokes
 * would leave a gap or a double row every few lines and read as moire. A whole
 * width centered on a pixel boundary still covers exactly `width` full pixels.
 *
 * Aa::Off truncates the endpoints the way project() does and draws the integer
 * thick_line() at whole_pixel_width(width). A selection or exclusion tag needs
 * that: it rides in the alpha byte, which coverage would overwrite.
 */
void thick_line(const RasterTarget& t, float x0, float y0, float x1, float y1, uint32_t argb,
                float width, Aa aa);

namespace detail {
/// thick_line()'s Aa::On walk. Returns how many pixels it visited, on or off
/// the surface, so a test can hold the walk to the visible area.
size_t line_coverage(const RasterTarget& t, float x0, float y0, float x1, float y1, uint32_t argb,
                     float width);
} // namespace detail

/**
 * @brief Paint the white selection silhouette, in place, from the alpha tag.
 *
 * Rewrites the RGB of every kSelectedAlpha pixel lying within `rim_px` of the
 * edge of the tagged region, and leaves every other pixel alone. Alpha is never
 * touched, so the tag survives and the pass is idempotent on a given buffer.
 *
 * `gap_px` is how deep a run of untagged pixels has to be before it counts as
 * the outside. It exists because the tagged region is a stack of toolpaths, not
 * a filled polygon, and sparse infill leaves pinholes in the middle of it: with
 * gap_px = 1 every pinhole gets outlined and the interior fills with speckle.
 * Requiring the gap to be as deep as the rim is thick means a genuine hole is
 * still outlined while a one-pixel seam between two strokes is not.
 *
 * `order` says how `rgb` is unpacked into the surface. It has no default on
 * purpose: the 2D cache and ghost buffers are ARGB8888 and the 3D path's is a
 * GL_RGBA readback, and a silently-assumed order is what let a non-white outline
 * token render with red and blue swapped in 3D.
 *
 * O(w*h) with one comparison per pixel, then up to 4*(rim_px+gap_px) reads per
 * tagged pixel. Nothing is allocated.
 */
void stroke_selection_rim(const RasterTarget& t, int rim_px, int gap_px, uint32_t rgb,
                          ChannelOrder order);

/// Which way the rows of a RasterTarget run on screen. A glReadPixels readback
/// is bottom-up; every LVGL buffer is top-down.
enum class RowOrder { TopDown, BottomUp };

/**
 * @brief Stripe every kExcludedAlpha pixel with `rgb`, in place.
 *
 * Stripes run at 45 degrees, rising to the right on screen: a pixel is painted
 * when (x + screen_y) mod `period_px` is below `stripe_px`. They are anchored to
 * the surface rather than the object, so neighbouring excluded objects share
 * one continuous pattern. Alpha is never touched, which keeps the pass
 * idempotent and lets it re-run after the cache grows.
 *
 * O(w*h), one comparison per untagged pixel. Nothing is allocated. A period
 * below 2 or a stripe that is empty or covers the whole period is a no-op.
 */
void stroke_exclusion_hatch(const RasterTarget& t, int period_px, int stripe_px, uint32_t rgb,
                            ChannelOrder order, RowOrder rows);

} // namespace helix::gcode
