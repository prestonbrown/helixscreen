// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "label_renderer.h"
#include "spoolman_types.h"

#include <algorithm>
#include <utility>
#include <vector>

#include "../catch_amalgamated.hpp"

static helix::LabelSize continuous_62mm() {
    return {"62mm", 696, 0, 300, 0x0A, 62, 0};
}

static helix::LabelSize continuous_29mm() {
    return {"29mm", 306, 0, 300, 0x0A, 29, 0};
}

static helix::LabelSize diecut_62x29() {
    return {"62x29mm", 696, 271, 300, 0x0B, 62, 29};
}

/// Check if bitmap has any black pixels
static bool has_black_pixels(const helix::LabelBitmap& bmp) {
    for (int y = 0; y < bmp.height(); y++)
        for (int x = 0; x < bmp.width(); x++)
            if (bmp.get_pixel(x, y))
                return true;
    return false;
}

// Untracked spools (spoolman_id == 0): no Spoolman record, so the QR code and
// the "#n" ID text must be omitted rather than rendering "web+spoolman:s-0"
// and "#0". Negative IDs stay reserved for preview/test labels and keep a QR.

/// A spool with no Spoolman record — the AMS slot editor's untracked case.
static SpoolInfo make_untracked_spool() {
    SpoolInfo spool;
    spool.id = 0; // untracked
    spool.vendor = "Hatchbox";
    spool.material = "PLA";
    spool.filament_name = "Red";
    spool.remaining_weight_g = 800;
    return spool;
}

/// Same fields, but with a real Spoolman ID.
static SpoolInfo make_tracked_spool() {
    SpoolInfo spool = make_untracked_spool();
    spool.id = 42;
    return spool;
}

/// Maximal runs of consecutive rows that contain at least one black pixel.
/// A QR code is a single tall contiguous run; text renders as one run per line.
static std::vector<std::pair<int, int>> row_bands(const helix::LabelBitmap& bmp) {
    std::vector<std::pair<int, int>> bands;
    bool in_band = false;
    int start = 0;
    for (int y = 0; y < bmp.height(); y++) {
        bool black = false;
        for (int x = 0; x < bmp.width() && !black; x++)
            black = bmp.get_pixel(x, y);
        if (black && !in_band) {
            in_band = true;
            start = y;
        } else if (!black && in_band) {
            in_band = false;
            bands.emplace_back(start, y - 1);
        }
    }
    if (in_band)
        bands.emplace_back(start, bmp.height() - 1);
    return bands;
}

// TEST_MIRROR_OK: count_black_pixels() measures a LabelBitmap; niimbot_protocol.cpp's counts raw
// packed bytes
static int count_black_pixels(const helix::LabelBitmap& bmp) {
    int count = 0;
    for (int y = 0; y < bmp.height(); y++)
        for (int x = 0; x < bmp.width(); x++)
            if (bmp.get_pixel(x, y))
                count++;
    return count;
}

/// Height of the tallest contiguous run of inked rows. A QR block is ~200px
/// tall on a 62x29mm label; a single text line is at most ~60px (7px glyph
/// rows scaled by <= 8). This cleanly separates "has a QR" from "text only".
static int tallest_band(const helix::LabelBitmap& bmp) {
    int tallest = 0;
    for (const auto& band : row_bands(bmp))
        tallest = std::max(tallest, band.second - band.first + 1);
    return tallest;
}

TEST_CASE("LabelRenderer untracked narrow label omits QR and ID", "[label][untracked]") {
    // Narrow labels (<150px wide, e.g. Niimbot D110) render landscape then
    // rotate. The QR must be gone and the text must claim the freed width.
    helix::LabelSize d110{"D110", 96, 307, 203, 0x00, 12, 40};

    auto untracked =
        helix::LabelRenderer::render(make_untracked_spool(), helix::LabelPreset::STANDARD, d110);
    auto tracked =
        helix::LabelRenderer::render(make_tracked_spool(), helix::LabelPreset::STANDARD, d110);

    REQUIRE(untracked.width() == 96);
    REQUIRE(untracked.height() == 307);
    REQUIRE(has_black_pixels(untracked));
    REQUIRE(count_black_pixels(untracked) < count_black_pixels(tracked));
}

// Spool number prominence (prestonbrown/helixscreen#1491). The number is what
// a person reads off a label when picking a spool from a rack, so every layout
// prints it on its own line at least as large as the vendor line, never lets
// the weight/length line truncate it, and MINIMAL prints it beside the QR.

/// Row bands (as row_bands) restricted to columns x >= x_min, so the text
/// column beside a QR can be measured line by line.
static std::vector<std::pair<int, int>> row_bands_from(const helix::LabelBitmap& bmp, int x_min) {
    std::vector<std::pair<int, int>> bands;
    bool in_band = false;
    int start = 0;
    for (int y = 0; y < bmp.height(); y++) {
        bool black = false;
        for (int x = x_min; x < bmp.width() && !black; x++)
            black = bmp.get_pixel(x, y);
        if (black && !in_band) {
            in_band = true;
            start = y;
        } else if (!black && in_band) {
            in_band = false;
            bands.emplace_back(start, y - 1);
        }
    }
    if (in_band)
        bands.emplace_back(start, bmp.height() - 1);
    return bands;
}

/// Rightmost column of the QR code, which is always the leftmost ink on a
/// tracked label. A QR's first column is its finder patterns' outer edge:
/// solid from the QR's top row to its bottom row, and the QR is square, so
/// that column's ink height is the QR's width.
static int qr_right_edge(const helix::LabelBitmap& bmp) {
    for (int x = 0; x < bmp.width(); x++) {
        int top = -1, bottom = -1;
        for (int y = 0; y < bmp.height(); y++) {
            if (bmp.get_pixel(x, y)) {
                if (top < 0)
                    top = y;
                bottom = y;
            }
        }
        if (top >= 0)
            return x + (bottom - top + 1) - 1;
    }
    return -1;
}

struct LineMetrics {
    int scale; // font scale: band height / 7 glyph rows
    int cells; // characters drawn, from the band's horizontal extent
};

/// Metrics of one text line. Font: 5x7 glyphs, 1-cell gap, uniformly scaled,
/// so a full-height glyph band is 7 * scale rows and each character advances
/// 6 * scale columns. Digits, '#' and capitals all span 5 columns, so the
/// strings measured here round to their exact length.
static LineMetrics line_metrics(const helix::LabelBitmap& bmp, std::pair<int, int> band,
                                int x_min) {
    int scale = (band.second - band.first + 1) / 7;
    int left = bmp.width(), right = -1;
    for (int y = band.first; y <= band.second; y++) {
        for (int x = x_min; x < bmp.width(); x++) {
            if (bmp.get_pixel(x, y)) {
                left = std::min(left, x);
                right = std::max(right, x);
            }
        }
    }
    int cells = scale > 0 ? (right - left + 1 + scale) / (6 * scale) : 0;
    return {scale, cells};
}

/// Undo the 90° CW rotation narrow labels get, back to the composed landscape.
static helix::LabelBitmap unrotate(const helix::LabelBitmap& bmp) {
    return bmp.rotate_90_cw().rotate_90_cw().rotate_90_cw();
}

static helix::LabelSize niimbot_d110() {
    return {"D110", 96, 307, 203, 0x00, 12, 40};
}

/// Text lines to the right of the QR, top to bottom.
static std::vector<LineMetrics> text_lines(const helix::LabelBitmap& bmp) {
    int x_min = qr_right_edge(bmp) + 2;
    std::vector<LineMetrics> lines;
    for (const auto& band : row_bands_from(bmp, x_min))
        lines.push_back(line_metrics(bmp, band, x_min));
    return lines;
}

TEST_CASE("LabelRenderer omits the QR and number line only for an untracked spool",
          "[label][untracked][spool-number]") {
    struct Row {
        int id; ///< 0: no Spoolman record; negative: a preview/test label, which keeps a QR
        helix::LabelPreset preset;
        bool qr;
        size_t lines;    ///< beside the QR when there is one
        int first_cells; ///< characters in the first line
    };
    using P = helix::LabelPreset;
    const Row rows[] = {
        {0, P::STANDARD, false, 3, 8}, // vendor / material / weight
        {0, P::COMPACT, false, 2, 8},  // vendor / material, no "#0"
        {0, P::MINIMAL, false, 2, 8},  // QR-only has nothing to print, so COMPACT's text
        {-1, P::STANDARD, true, 4, 4}, // "TEST" where the number goes
        {-1, P::COMPACT, true, 3, 4},  {-1, P::MINIMAL, true, 1, 4},
    };
    for (const Row& row : rows) {
        CAPTURE(row.id, static_cast<int>(row.preset));
        SpoolInfo spool = make_untracked_spool();
        spool.id = row.id;
        auto label = helix::LabelRenderer::render(spool, row.preset, diecut_62x29());

        std::vector<LineMetrics> lines;
        if (row.qr) {
            REQUIRE(tallest_band(label) > 100);
            lines = text_lines(label);
        } else {
            REQUIRE(tallest_band(label) <= 70);
            for (const auto& band : row_bands(label))
                lines.push_back(line_metrics(label, band, 0));
        }
        REQUIRE(lines.size() == row.lines);
        CHECK(lines[0].cells == row.first_cells);
        if (row.id == 0 && row.preset == P::STANDARD) {
            // "800G" is 4 cells; with "  #0" appended it is 8.
            CHECK(lines[2].scale >= 2);
            CHECK(lines[2].cells <= 5);
        }
    }
}

TEST_CASE("LabelRenderer spool number leads STANDARD and COMPACT at the vendor scale",
          "[label][spool-number]") {
    const auto spool = make_tracked_spool(); // id 42 -> "#42" (3 cells); "HATCHBOX" is 8
    struct Row {
        helix::LabelSize size;
        bool landscape; ///< narrow tape: composed landscape, then rotated
    };
    const Row rows[] = {{diecut_62x29(), false},
                        {continuous_62mm(), false},
                        {continuous_29mm(), false},
                        {niimbot_d110(), true}};
    for (const Row& row : rows) {
        for (auto preset : {helix::LabelPreset::STANDARD, helix::LabelPreset::COMPACT}) {
            CAPTURE(row.size.name, static_cast<int>(preset));
            auto label = helix::LabelRenderer::render(spool, preset, row.size);
            REQUIRE(label.width() == row.size.width_px);
            if (row.size.height_px)
                REQUIRE(label.height() == row.size.height_px);
            auto lines = text_lines(row.landscape ? unrotate(label) : label);
            // Number / vendor / material+color, then the weight on STANDARD. The landscape
            // layout is the same for every preset. The number is never repeated at the end.
            const bool weight = row.landscape || preset == helix::LabelPreset::STANDARD;
            REQUIRE(lines.size() == (weight ? 4u : 3u));
            CHECK(lines[0].cells == 3);
            CHECK(lines[1].cells == 8);
            CHECK(lines[0].scale >= lines[1].scale);
            if (!row.landscape)
                CHECK(lines[0].scale >= 3);
        }
    }
}

TEST_CASE("LabelRenderer narrow column truncates weight before the spool number",
          "[label][spool-number]") {
    // 29mm tape: the text column fits 9 characters. "800G / 330M" is 11, so
    // it loses characters; "#42" must not lose any.
    auto spool = make_tracked_spool();
    spool.remaining_length_m = 330;

    auto label =
        helix::LabelRenderer::render(spool, helix::LabelPreset::STANDARD, continuous_29mm());
    auto lines = text_lines(label);
    REQUIRE(lines.size() == 4); // number / vendor / material+color / weight
    CHECK(lines[0].cells == 3);
    CHECK(lines[3].cells < 11);
    CHECK(lines[3].cells >= 4); // the weight itself is still there
}

TEST_CASE("LabelRenderer MINIMAL prints the spool number beside or below the QR",
          "[label][spool-number]") {
    struct Row {
        helix::LabelSize size;
        bool beside;    ///< false: no room, so below the QR
        bool landscape; ///< narrow tape: composed landscape, then rotated
        int min_scale;
        int max_height; ///< 0: not asserted
    };
    const Row rows[] = {
        {diecut_62x29(), true, false, 6, 0},
        {continuous_62mm(), true, false, 6, 300}, // 250px QR and margins
        {continuous_29mm(), false, false, 6, 0},
        {{"23x23mm", 202, 202, 300, 0x0B, 23, 23}, false, false, 3, 0}, // the QR shrinks
        {niimbot_d110(), true, true, 6, 0},
    };
    for (const Row& row : rows) {
        CAPTURE(row.size.name);
        auto label = helix::LabelRenderer::render(make_tracked_spool(), helix::LabelPreset::MINIMAL,
                                                  row.size);
        REQUIRE(label.width() == row.size.width_px);
        if (row.size.height_px)
            REQUIRE(label.height() == row.size.height_px);
        if (row.max_height)
            CHECK(label.height() <= row.max_height);

        LineMetrics number{};
        if (row.beside) {
            auto lines = text_lines(row.landscape ? unrotate(label) : label);
            REQUIRE(lines.size() == 1);
            number = lines[0];
        } else {
            auto bands = row_bands(label);
            REQUIRE(bands.size() == 2); // QR block, then the number
            CHECK(bands[1].second - bands[1].first < bands[0].second - bands[0].first);
            number = line_metrics(label, bands[1], 0);
        }
        CHECK(number.cells == 3);
        CHECK(number.scale >= row.min_scale);
    }
}
