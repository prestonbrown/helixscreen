// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "ui_breakpoint.h"

#include <algorithm>
#include <cmath>
#include <cstdint>

/**
 * @file ui_ams_slot_layout.h
 * @brief Shared slot grid sizing logic for AMS panels
 *
 * Extracted to avoid duplicating the slot width/overlap calculation
 * across AmsPanel, AmsOverviewPanel, and path canvas setup.
 */

/// Result of slot grid sizing calculation
struct AmsSlotLayout {
    int32_t slot_width = 0;       ///< Width of each slot widget (pixels)
    int32_t overlap = 0;          ///< Overlap between adjacent slots (pixels, 0 for ≤4 slots)
    int32_t centering_offset = 0; ///< Left padding to center slots within available width
    int label_rows = 0; ///< Rows of labels above a drawn unit; 0 keeps the slots' own labels
    /// The row's width when it is wider than the width it was laid out in, so it scrolls
    /// sideways; 0 when it fits.
    int32_t content_width = 0;
    /// Rows the spools stand in. A row of loose spools too long for one row at their full size
    /// takes two, staggered (ams_slot_back_row()); everything else takes one.
    int spool_rows = 1;
};

namespace helix::ui {
/// Whether lane @p slot_index stands in the back row of @p layout. Of two spool rows, even
/// lanes stand in front and odd lanes behind, each half a pitch along from the front lanes
/// either side of it, so its tube runs down between them.
inline bool ams_slot_back_row(const AmsSlotLayout& layout, int slot_index) {
    return layout.spool_rows > 1 && slot_index % 2 == 1;
}

/// The smallest spool any spool layout shows of a lane (px): a spool drawn whole, or the part
/// of an overlapped one its neighbour leaves in view. Below it a lane is not usable: the
/// spool, its number and its material stop reading, so the lanes scroll instead.
inline constexpr int kAmsUsableSpoolPx = 36;
} // namespace helix::ui

/**
 * @brief Calculate slot widths and overlap for a given container width
 *
 * For ≤4 slots: evenly distributed, no overlap.
 * For 5+ slots: 50% overlap ratio so spools visually overlap.
 *
 * Formula (5+ slots):
 *   slot_width = available_width / (count * 0.5 + 0.5)
 *   overlap = slot_width * 0.5
 *
 * @param available_width  Content width of the slot container (pixels)
 * @param slot_count       Number of slots to fit
 * @param max_slot_width   Caps the slot width for up to four slots (0 = no cap);
 *                         a capped row is centered in the width it leaves
 * @param min_pitch        The least distance between neighbouring slots (0 = none). A row
 *                         that would stand closer keeps this pitch and starts at the left,
 *                         wider than @p available_width: content_width is its width, and it
 *                         scrolls sideways
 * @return Computed layout with slot_width and overlap
 */
inline AmsSlotLayout calculate_ams_slot_layout(int32_t available_width, int slot_count,
                                               int32_t max_slot_width = 0, int32_t min_pitch = 0) {
    AmsSlotLayout layout;

    if (slot_count <= 0 || available_width <= 0)
        return layout;

    constexpr float kOverlapRatio = 0.5f;
    if (slot_count > 4) {
        layout.slot_width = static_cast<int32_t>(
            available_width / (slot_count * (1.0f - kOverlapRatio) + kOverlapRatio));
        layout.overlap = static_cast<int32_t>(layout.slot_width * kOverlapRatio);
    } else {
        layout.slot_width = available_width / slot_count;
        layout.overlap = 0;
        if (max_slot_width > 0 && layout.slot_width > max_slot_width)
            layout.slot_width = max_slot_width;
    }

    if (min_pitch > 0 && slot_count > 1 && layout.slot_width - layout.overlap < min_pitch) {
        // Too many to fit at a usable pitch: the row keeps it and runs past the width.
        if (slot_count > 4) {
            layout.slot_width = static_cast<int32_t>(min_pitch / (1.0f - kOverlapRatio));
            layout.overlap = layout.slot_width - min_pitch;
        } else {
            layout.slot_width = min_pitch;
            layout.overlap = 0;
        }
        layout.content_width = slot_count * layout.slot_width - (slot_count - 1) * layout.overlap;
        return layout;
    }

    // Center the row: the integer rounding remainder, or the room a capped row leaves
    int32_t rendered = slot_count * layout.slot_width - (slot_count - 1) * layout.overlap;
    layout.centering_offset = (available_width - rendered) / 2;

    return layout;
}

namespace helix::ui {

/// The sizes a row of loose spools (no drawn unit around them) is laid out from, in pixels.
struct AmsLooseSpoolSizes {
    int32_t full = 0;  ///< the spool at its full drawn size
    int32_t least = 0; ///< the smallest spool a staggered row draws before it scrolls instead
    int32_t slack = 0; ///< what a spool takes beside its ring in a row: its badge's slack and a gap
    /// The room a back lane's tube takes between two front spools: its width, halo included,
    /// and a gap each side. A spool's badge stands inside its spool's square.
    int32_t tube = 0;
    /// The least step between neighbouring heads in the head row below the lanes: a tool tag
    /// and a gap.
    int32_t head = 0;
};

/// A row of loose spools laid out in two staggered rows, and the spool size it draws.
struct AmsStaggeredSpoolRow {
    AmsSlotLayout layout; ///< spool_rows 1 when one row holds every spool at full size
    int32_t spool = 0;
};

/**
 * @brief Two staggered rows for @p slot_count loose spools that one row of @p available_width
 * cannot hold at full size (@p sizes.full and its slack apiece).
 *
 * Each slot is two pitches wide and overlaps each neighbour by one, so the lanes stand a pitch
 * apart along the row and each row's spools two pitches apart: a back lane's tube runs down
 * midway between two front spools, clear of both, their badges included. The spools grow to
 * full size as far as that room allows.
 *
 * One rule decides whether the rows fit: every spool at least @p sizes.least, and every lane's
 * head @p sizes.head from the next, the heads standing under their lanes or spread wider
 * across the row. Where either fails, the lanes stand far enough apart for both, and never
 * closer than a usable spool, so each head stands under its own lane; they start at the left
 * and run past @p available_width: content_width is their width, and they scroll sideways.
 *
 * Three or more spools that one row holds at full size, and fewer than three, keep one row:
 * the result's spool_rows is 1 and its layout is otherwise empty.
 */
inline AmsStaggeredSpoolRow calculate_ams_staggered_spool_row(int32_t available_width,
                                                              int slot_count,
                                                              const AmsLooseSpoolSizes& sizes) {
    AmsStaggeredSpoolRow row;
    if (slot_count < 3 || available_width <= 0 || sizes.full <= 0)
        return row;
    if ((int64_t)slot_count * (sizes.full + sizes.slack) <= available_width)
        return row;
    // Two pitches hold a front spool and a back lane's tube.
    const auto spool_at = [&](int32_t pitch) {
        return std::min(sizes.full, 2 * pitch - sizes.tube);
    };
    AmsSlotLayout& layout = row.layout;
    layout.spool_rows = 2;
    // n lanes a pitch apart, each slot two pitches wide: n + 1 pitches in all.
    int32_t pitch = available_width / (slot_count + 1);
    row.spool = spool_at(pitch);
    if (row.spool < sizes.least || (int64_t)slot_count * sizes.head > available_width) {
        // A row that scrolls cannot spread its heads: each stands under its own lane.
        pitch = std::max({sizes.least, (sizes.least + sizes.tube + 1) / 2, sizes.head});
        row.spool = spool_at(pitch);
        layout.content_width = (slot_count + 1) * pitch;
    } else {
        layout.centering_offset = (available_width - (slot_count + 1) * pitch) / 2;
    }
    layout.slot_width = 2 * pitch;
    layout.overlap = pitch;
    return row;
}

/// Pixels trimmed off each side of a slot's tap area. An inset of 0 leaves the slot's own edge.
struct AmsSlotHitBand {
    int32_t left_inset = 0;
    int32_t right_inset = 0;
    /// Pixels a trimmed edge leans right per pixel down, below the height its inset is measured
    /// at, for lanes drawn at a slant; above it the edge stands upright.
    float slant = 0;
    /// The slot-local heights at which the left and right insets are measured.
    int32_t left_y = 0;
    int32_t right_y = 0;
    /// A strip under the slot it takes too: a staggered back lane's tube where it runs down past
    /// the front row, @p tube_drop tall and @p tube_half either side of the slot's middle.
    int32_t tube_drop = 0;
    int32_t tube_half = 0;
};

/// Whether a tap at (@p x, @p y) falls in @p band of a slot whose left, top and right edges
/// are @p x1, @p y1 and @p x2.
inline bool ams_slot_hit_band_holds(const AmsSlotHitBand& band, int32_t x1, int32_t y1, int32_t x2,
                                    int32_t x, int32_t y) {
    auto lean = [&](int32_t at) { return band.slant * (float)std::max<int32_t>(0, y - y1 - at); };
    if (band.left_inset > 0 && (float)x < (float)(x1 + band.left_inset) + lean(band.left_y))
        return false;
    if (band.right_inset > 0 && (float)x > (float)(x2 - band.right_inset) + lean(band.right_y))
        return false;
    return true;
}

/// Whether a tap at (@p x, @p y) reaches a slot spanning @p x1..@p x2 and @p y1..@p y2 with
/// @p band: inside the slot and its band, or in the strip under it (AmsSlotHitBand::tube_drop).
/// The slot's tap area reaches past its edges only for that strip.
inline bool ams_slot_takes_tap(const AmsSlotHitBand& band, int32_t x1, int32_t y1, int32_t x2,
                               int32_t y2, int32_t x, int32_t y) {
    if (band.tube_drop <= 0)
        return ams_slot_hit_band_holds(band, x1, y1, x2, x, y);
    if (y > y2)
        return y <= y2 + band.tube_drop && std::abs(x - (x1 + x2) / 2) <= band.tube_half;
    return x >= x1 && x <= x2 && y >= y1 && ams_slot_hit_band_holds(band, x1, y1, x2, x, y);
}

/// A drawn lane in screen pixels: its spool's middle and its outlet below.
struct AmsLaneLine {
    int32_t x, y;
    int32_t out_x, out_y;
};

/**
 * @brief The band a slot owns over a drawing whose lanes lean.
 *
 * Each boundary stands midway between two neighbouring spools and, below their middles, leans
 * with the lanes toward their outlets, so a tap on a lane's spool, its outlet or anywhere
 * between opens that lane. @p lanes holds all @p n lanes;
 * the slot spans @p x1 to @p x2 from top @p y1.
 */
inline AmsSlotHitBand ams_slot_lane_hit_band(const AmsLaneLine* lanes, int i, int n, int32_t x1,
                                             int32_t y1, int32_t x2) {
    AmsSlotHitBand band;
    if (!lanes || i < 0 || i >= n)
        return band;
    const AmsLaneLine& lane = lanes[i];
    if (lane.out_y != lane.y)
        band.slant = (float)(lane.out_x - lane.x) / (float)(lane.out_y - lane.y);
    // Neighbours compute each shared boundary from the same integer midpoint, so they meet.
    if (i > 0) {
        const int32_t mx = (lanes[i - 1].x + lane.x) / 2, my = (lanes[i - 1].y + lane.y) / 2;
        band.left_inset = mx > x1 ? mx - x1 : 1;
        band.left_y = my - y1;
    }
    if (i < n - 1) {
        const int32_t mx = (lane.x + lanes[i + 1].x) / 2, my = (lane.y + lanes[i + 1].y) / 2;
        band.right_inset = x2 > mx ? x2 - mx : 1;
        band.right_y = my - y1;
    }
    return band;
}

/**
 * @brief The part of an overlapping slot that a tap belongs to.
 *
 * Adjacent slots share @p layout.overlap pixels. Each shared strip is split at
 * its middle, so every slot claims one pitch centered on its own spool and a tap
 * never lands on a neighbour. The end slots keep their outer edges. Staggered rows share no
 * strip: neighbours stand in different rows, so every slot keeps its whole width.
 */
inline AmsSlotHitBand ams_slot_hit_band(const AmsSlotLayout& layout, int slot_index,
                                        int slot_count) {
    AmsSlotHitBand band;
    if (layout.overlap <= 0 || layout.spool_rows > 1 || slot_index < 0 || slot_index >= slot_count)
        return band;
    if (slot_index > 0)
        band.left_inset = layout.overlap - layout.overlap / 2;
    if (slot_index < slot_count - 1)
        band.right_inset = layout.overlap / 2;
    return band;
}

/// The stagger row a slot's label stands in: @p rows rows, row 0 nearest the spools.
struct AmsLabelRow {
    int rows = 1;
    int row = 0;
};

/// Most rows the labels over a drawn unit stagger into.
inline constexpr int kAmsOverLaneMaxRows = 3;

/**
 * @brief A label row that cycles lane by lane over @p rows rows (1 to kAmsOverLaneMaxRows):
 * the first lane nearest the spools, each next one a row higher.
 */
inline AmsLabelRow ams_alternate_row(int slot_index, int rows) {
    AmsLabelRow r;
    r.rows = std::clamp(rows, 1, kAmsOverLaneMaxRows);
    r.row = slot_index % r.rows;
    return r;
}

/**
 * @brief Which row a slot's label stands in, so neighbouring labels never share one.
 *
 * Up to four slots all stand in one row. Below the medium breakpoint five or
 * more alternate between two rows: odd lanes nearest the spools, even lanes
 * above. From medium up seven or more take three rows and five or six two,
 * running high, mid, low, mid, high.
 */
inline AmsLabelRow ams_stagger_row(int slot_index, int total_count, UiBreakpoint bp) {
    AmsLabelRow r;
    if (total_count < 5)
        return r;
    if (bp < UiBreakpoint::Medium) {
        r.rows = 2;
        r.row = slot_index % 2;
        return r;
    }
    r.rows = total_count >= 7 ? 3 : 2;
    const int period = (r.rows - 1) * 2;
    const int pos = slot_index % period;
    r.row = pos < r.rows ? r.rows - 1 - pos : pos - r.rows + 1;
    return r;
}

/**
 * @brief Height of one row of staggered slot labels, for a label font of @p line_height.
 *
 * From the medium breakpoint up a row is 1.5 lines. Below it a row is one line,
 * and the height the label band gives up goes to the unit and the filament path.
 */
inline int32_t ams_stagger_row_height(int32_t line_height, UiBreakpoint bp) {
    if (bp >= UiBreakpoint::Medium)
        return line_height * 3 / 2;
    return line_height;
}

/// Where a label over a drawn unit stands about its lane: how far it reaches left and right of
/// the lane's center (its tick).
struct AmsLabelSpan {
    int32_t left = 0;
    int32_t right = 0;
    int32_t room_left = 0; ///< how far it could reach left, its neighbours and the row allowing
    int32_t room_right = 0;
};

/**
 * @brief Packs the labels in row @p r of ams_over_lane_label_spans() side by side, each its whole
 * @p need wide, twice @p gap apart (glyphs that sit flush, "PETG" before "TPU", read as one word
 * at a single gap), and twice @p gap clear of a higher row's tick, which a packed label slid
 * toward it would otherwise nearly touch: each label stays as near its own lane as the
 * row allows (the farthest any strays is as small as it can be), its tick under its text, and
 * clear of the ticks of higher rows and the row's ends @p lo and @p hi. Writes the row's spans
 * into @p out and returns true where that fits; false, @p out untouched, where it does not.
 */
inline bool ams_pack_over_lane_label_row(const float x[], const int row[], const int32_t need[],
                                         int n, int32_t gap, float lo, float hi, int r,
                                         AmsLabelSpan out[]) {
    constexpr int kMaxLabels = 64;
    gap *= 2;
    int member[kMaxLabels];
    float lower[kMaxLabels], upper[kMaxLabels]; // bounds on each label's left edge
    int c = 0;
    int32_t widest = 0;
    for (int k = 0; k < n && c < kMaxLabels; ++k) {
        if (row[k] == r) {
            member[c++] = k;
            widest = std::max(widest, need[k]);
        }
    }
    // Places the row with no label's middle more than @p stray from its lane; true if it fits.
    // Spans are whole pixels, so each left edge stands a whole number of pixels from its lane.
    // The backward pass bounds each left edge by the labels after it, so the forward pass can
    // keep each label as centered as its bounds allow.
    const auto place = [&](float stray, AmsLabelSpan* spans) {
        for (int i = c - 1; i >= 0; --i) {
            const int k = member[i];
            const float w = (float)need[k];
            float hi_k = hi;
            float lo_k = lo;
            for (int j = 0; j < n; ++j) {
                if (row[j] > r && x[j] > x[k])
                    hi_k = std::min(hi_k, x[j] - (float)gap);
                if (row[j] > r && x[j] < x[k])
                    lo_k = std::max(lo_k, x[j] + (float)gap);
            }
            float u = std::min({x[k] - w / 2 + stray, hi_k - w, x[k] - 1.0f});
            if (i + 1 < c)
                u = std::min(u, upper[i + 1] - (float)gap - w);
            upper[i] = x[k] - std::ceil(x[k] - u);
            lower[i] = std::max({lo_k, x[k] - w / 2 - stray, x[k] + 1.0f - w});
        }
        float prev_end = -1e9f;
        for (int i = 0; i < c; ++i) {
            const int k = member[i];
            const float low = std::max(lower[i], prev_end + (float)gap);
            const int32_t most = (int32_t)std::floor(x[k] - low);
            const int32_t least = (int32_t)std::lround(x[k] - upper[i]);
            if (least > most)
                return false;
            const int32_t left = std::clamp(need[k] / 2, least, most);
            const int32_t right = need[k] - left;
            prev_end = x[k] + (float)right;
            if (spans)
                spans[i] = {left, right, left, right};
        }
        return true;
    };
    if (c == 0 || !place((float)widest, nullptr))
        return false;
    int32_t fits = widest, fails = -1;
    while (fits - fails > 1) {
        const int32_t mid = (fits + fails) / 2;
        (place((float)mid, nullptr) ? fits : fails) = mid;
    }
    AmsLabelSpan spans[kMaxLabels];
    place((float)fits, spans);
    for (int i = 0; i < c; ++i)
        out[member[i]] = spans[i];
    return true;
}

/**
 * @brief Spans for labels over lanes at @p x (ascending), in rows @p row (0 nearest the unit),
 * each asking @p need wide. Centered on its lane where the room allows; where a neighbour
 * crowds one side, it slides toward the other, its own tick still under it. A label stops
 * @p gap short of halfway to a neighbour in its own row, and @p gap short of the tick of any
 * neighbour in a higher row, which rises past it; a neighbour in a lower row ticks down from
 * under it and takes nothing. No label reaches past @p lo or @p hi.
 *
 * With @p pack, a row where halfway leaves some label short is packed instead
 * (ams_pack_over_lane_label_row()) when that gives every label in it its room: a narrow label
 * leaves a wide neighbour the rest of the gap between them. Packed labels stand a narrow gap
 * apart, so only one-word labels pack: a gap that narrow reads as a word space.
 */
inline void ams_over_lane_label_spans(const float x[], const int row[], const int32_t need[], int n,
                                      int32_t gap, float lo, float hi, AmsLabelSpan out[],
                                      bool pack = false) {
    for (int k = 0; k < n; ++k) {
        float room[2] = {x[k] - lo, hi - x[k]}; // left, right
        for (int j = 0; j < n; ++j) {
            if (j == k)
                continue;
            const int side = x[j] > x[k] ? 1 : 0;
            const float d = side ? x[j] - x[k] : x[k] - x[j];
            if (row[j] == row[k])
                room[side] = std::min(room[side], d / 2 - (float)gap / 2);
            else if (row[j] > row[k])
                room[side] = std::min(room[side], d - (float)gap);
        }
        const int32_t want = need[k];
        const int32_t room_l = (int32_t)std::max(0.0f, std::min(room[0], (float)want));
        const int32_t room_r = (int32_t)std::max(0.0f, std::min(room[1], (float)want));
        // Centered where both sides allow; else as far as the tighter side lets it, the rest
        // on the other.
        int32_t left = std::min(room_l, want / 2);
        const int32_t right = std::min(room_r, want - left);
        left = std::min(room_l, want - right);
        out[k] = {left, right, (int32_t)std::max(0.0f, std::min(room[0], 1e6f)),
                  (int32_t)std::max(0.0f, std::min(room[1], 1e6f))};
    }
    for (int k = 0; k < n && pack; ++k) {
        if (out[k].left + out[k].right >= need[k])
            continue;
        bool first_short = true; // pack each short row once, from its first short label
        for (int j = 0; j < k; ++j)
            first_short =
                first_short && !(row[j] == row[k] && out[j].left + out[j].right < need[j]);
        if (first_short)
            ams_pack_over_lane_label_row(x, row, need, n, gap, lo, hi, row[k], out);
    }
}

/// Whether labels over lanes at @p x, each asking @p need wide, all get their room in
/// @p rows rows cycling label by label (k % rows), packed with @p pack
/// (ams_over_lane_label_spans()). No label reaches past @p lo or @p hi. Unpacked, a label
/// fits its row only centered within its half of the way to each neighbor in it: two
/// neighbors each slid off its lane, away from the other, stand a word space apart and read
/// as one name, so they take separate rows instead.
inline bool ams_over_lane_labels_fit(const float x[], const int32_t need[], int n, int32_t gap,
                                     float lo, float hi, int rows, bool pack = false) {
    int row[64];
    AmsLabelSpan span[64];
    n = std::min(n, 64);
    for (int k = 0; k < n; ++k)
        row[k] = k % rows;
    for (int k = 0; k < n && !pack; ++k) {
        const float half = (float)(need[k] - need[k] / 2);
        for (int j = 0; j < n; ++j) {
            if (j != k && row[j] == row[k] && half > std::abs(x[j] - x[k]) / 2 - (float)gap / 2)
                return false;
        }
    }
    ams_over_lane_label_spans(x, row, need, n, gap, lo, hi, span, pack);
    for (int k = 0; k < n; ++k) {
        if (span[k].left + span[k].right < need[k])
            return false;
    }
    return true;
}

/**
 * @brief The rows (1 to kAmsOverLaneMaxRows) the labels over lanes at @p x take, rows cycling
 * label by label (k % rows): the fewest that give every label its whole text (@p whole), else
 * the fewest that give each at least a few readable characters (@p readable), else
 * @p max_rows (at most kAmsOverLaneMaxRows), where the labels shorten to their room. Rows pack
 * with @p pack (ams_over_lane_label_spans()). No label reaches past @p lo or @p hi.
 */
inline int ams_over_lane_label_rows(const float x[], const int32_t whole[],
                                    const int32_t readable[], int n, int32_t gap, float lo,
                                    float hi, int max_rows = kAmsOverLaneMaxRows,
                                    bool pack = false) {
    max_rows = std::clamp(max_rows, 1, kAmsOverLaneMaxRows);
    for (const int32_t* need : {whole, readable}) {
        for (int rows = 1; rows <= max_rows; ++rows) {
            if (ams_over_lane_labels_fit(x, need, n, gap, lo, hi, rows, pack))
                return rows;
        }
    }
    return max_rows;
}

/**
 * @brief Widest a staggered label may be, or 0 for no limit.
 *
 * Below the medium breakpoint a label shares its row with the lanes two either
 * side, so it keeps to two slot spacings less @p gap and ellipsizes past that.
 */
inline int32_t ams_stagger_label_width(int32_t slot_spacing, UiBreakpoint bp, int32_t gap) {
    if (bp >= UiBreakpoint::Medium || slot_spacing <= 0)
        return 0;
    return 2 * slot_spacing - gap;
}

/**
 * @brief Whether the operation sidebar lays its step progress out in a row.
 *
 * A portrait panel below the medium breakpoint gives the sidebar about 120 px
 * under the diagram; a four-step vertical list (about 90 px) does not fit there
 * under the strip and status, a row does. Everywhere else the vertical list fits.
 */
inline bool ams_stepper_horizontal(bool portrait, UiBreakpoint bp) {
    return portrait && bp < UiBreakpoint::Medium;
}

} // namespace helix::ui
