// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_tile_layout.cpp
 * @brief Boundaries of the centred-tile sizing decision.
 *
 * The fixtures below are measured, not invented: they come from
 * theme_manager_get_font() and lv_text_get_width() at the medium tier, which is
 * what the suite's default display resolves to. Boundaries pinned against
 * measured widths are the ones the widget really meets.
 *
 * Run with: ./build/bin/helix-tests "[tile][layout]"
 */

#include "../test_helpers/sample_checks.h"
#include "src/ui/panel_widgets/tile_layout.h"

#include <optional>

#include "../catch_amalgamated.hpp"

using namespace helix;

namespace {

/// Medium tier, measured.
///   icon_font_xs..xl  line height 18/24/33/48/66, glyph width 16/24/32/48/64;
///   xxl is #tile_icon_xxl_size, 128, drawn 132 tall, with the value in
///   font_xl and the label in font_body
///   paired value face font_xs/font_xs/font_small/font_body/font_heading
///   line height        18/18/22/24/34
///   "888 / 888°"       57/57/75/85/125      "888°"  26/26/34/38/56
///   label face is one rung below the value face; "Nozzle" 38/38/38/48/56
constexpr TileRungMetrics kMedium[kTileRungs] = {
    //  icon_w icon_h  full  cur  val_h  lbl_w lbl_h
    {16, 18, 57, 26, 18, 38, 18}, {24, 24, 57, 26, 18, 38, 18},  {32, 33, 75, 34, 22, 38, 18},
    {48, 48, 85, 38, 24, 48, 22}, {64, 66, 125, 56, 34, 56, 24}, {128, 132, 140, 63, 38, 56, 24},
};

constexpr int kGap = 4;

TileVerdict verdict_at(int w, int h, bool has_value = true, bool labels = true) {
    return decide_tile_layout(w, h, kGap, kMedium, has_value, labels);
}

} // namespace

TEST_CASE("decide_tile_layout: direction, glyph, label and target by box", "[tile][layout][1559]") {
    constexpr int kAny = -1;
    constexpr int kYes = 1;
    constexpr int kNo = 0;
    struct Row {
        const char* name;
        int w, h;
        bool labels;
        bool fits;
        int rung;                           ///< kAny: not decided here
        std::optional<TileDirection> dir;   ///< nullopt: not decided here
        std::optional<TileLabelRung> label; ///< nullopt: not decided here
        int target;                         ///< kYes, kNo or kAny
    };
    const auto column = TileDirection::Column;
    const auto row_dir = TileDirection::Row;
    const auto shown = TileLabelRung::Label;
    const auto none = TileLabelRung::None;
    const Row rows[] = {
        // Rung 4 needs 125 wide for "888 / 888°"; rung 3 needs 85 by 102.
        {"one cell at medium", 110, 108, true, true, 3, column, shown, kYes},
        // No rung stacks inside 52px, so direction follows fit, not aspect.
        {"half-height strip", 110, 52, true, true, kAny, row_dir, shown, kAny},
        // Under the 57px a full value needs: the target goes, and rung 3 fits again.
        {"target goes before the label", 50, 108, true, true, 3, {}, shown, kNo},
        // Too short for any stack with a label, too narrow for any row.
        {"label goes last", 44, 44, true, true, kAny, {}, none, kNo},
        {"label hidden by the setting", 400, 400, false, true, kTileRungs - 1, {}, none, kAny},
        {"too small for anything", 10, 10, true, false, kAny, {}, {}, kAny},
        // A caller that renders anyway draws this arrangement.
        {"nothing fits, tall", 10, 200, true, false, kAny, column, {}, kAny},
        {"nothing fits, wide", 200, 10, true, false, kAny, row_dir, {}, kAny},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        const TileVerdict v = verdict_at(row.w, row.h, /*has_value=*/true, row.labels);
        CHECK(v.fits == row.fits);
        if (row.rung != kAny) {
            CHECK(v.icon_rung == row.rung);
        }
        if (row.dir) {
            CHECK(v.direction == *row.dir);
        }
        if (row.label) {
            CHECK(v.label == *row.label);
        }
        if (row.target != kAny) {
            CHECK(v.show_target == (row.target == kYes));
        }
    }

    // A row tile insets its sides (styles.tile_row), so a row that fits the bare
    // box by less than the inset must not be chosen. Rung 1: 54 wide, 24 tall.
    const TileVerdict bare = decide_tile_layout(60, 30, kGap, kMedium, true, false, 0, 0);
    REQUIRE(bare.fits);
    CHECK(bare.direction == TileDirection::Row);
    const TileVerdict inset = decide_tile_layout(60, 30, kGap, kMedium, true, false, 0, 20);
    CHECK_FALSE((inset.fits && inset.direction == TileDirection::Row && inset.icon_rung >= 1));
}

TEST_CASE("a size that fits keeps fitting as it grows", "[tile][layout][1559]") {
    // The resize clamp walks outward assuming the first accepting size is the
    // nearest one; a non-monotonic answer makes that walk stop at the wrong
    // size or not terminate.
    int fitting = 0;
    helix::test::SampleChecks samples;
    for (int w = 8; w <= 400; w += 4) {
        for (int h = 8; h <= 400; h += 4) {
            if (!verdict_at(w, h).fits) {
                continue;
            }
            ++fitting;
            INFO("fits at " << w << "x" << h << " so it must still fit larger");
            SAMPLE_CHECK(samples, verdict_at(w + 4, h).fits, w * 1000 + h);
            SAMPLE_CHECK(samples, verdict_at(w, h + 4).fits, w * 1000 + h);
            SAMPLE_CHECK(samples, verdict_at(w + 4, h + 4).fits, w * 1000 + h);
        }
    }
    samples.done(3 * fitting);
    // A sweep where nothing ever fits would pass every CHECK above vacuously.
    CHECK(fitting > 100);
}

TEST_CASE("a tile gives up text before shrinking its glyph below the authored rung",
          "[tile][layout][1559]") {
    // 80x108: rung 3 needs 85px of width for the target half, so keeping the
    // target means dropping to rung 2. Dropping the target keeps rung 3.
    const TileVerdict authored_lg = decide_tile_layout(80, 108, kGap, kMedium, true, true, 3);
    CHECK(authored_lg.fits);
    CHECK(authored_lg.icon_rung == 3);
    CHECK_FALSE(authored_lg.show_target);
    CHECK(authored_lg.label == TileLabelRung::Label);

    // Below the authored rung, content is what is kept: with no authored rung
    // to protect, the target survives at the smaller glyph.
    const TileVerdict no_floor = decide_tile_layout(80, 108, kGap, kMedium, true, true, 0);
    CHECK(no_floor.icon_rung == 2);
    CHECK(no_floor.show_target);

    // A box that cannot hold the authored glyph at all still shrinks it.
    const TileVerdict tight = decide_tile_layout(40, 40, kGap, kMedium, true, false, 3);
    CHECK(tight.fits);
    CHECK(tight.icon_rung < 3);
}

TEST_CASE("an identity label outlasts the glyph", "[tile][layout][identity]") {
    // 90x90 at authored lg: rung 3 holds the value but not the label under it
    // (48 + 4 + 24 + 4 + 22 = 102 tall), rung 2 holds all three.
    const TileVerdict plain = decide_tile_layout(90, 90, kGap, kMedium, true, true, 3, 0, false);
    CHECK(plain.icon_rung == 3);
    CHECK(plain.label == TileLabelRung::None);

    const TileVerdict named = decide_tile_layout(90, 90, kGap, kMedium, true, true, 3, 0, true);
    CHECK(named.fits);
    CHECK(named.icon_rung == 2);
    CHECK(named.label == TileLabelRung::Label);

    // It still goes once no rung can hold it: 50x22 fits rung 0 as a row with
    // the value beside it (16 + 4 + 26 = 46 wide), and the label beside
    // instead (16 + 4 + 38 = 58) or under it (58 tall) does not.
    const TileVerdict tight = decide_tile_layout(50, 22, kGap, kMedium, true, true, 3, 0, true);
    CHECK(tight.fits);
    CHECK(tight.label == TileLabelRung::None);

    // The setting still wins: an identity label the user hid stays hidden.
    const TileVerdict hidden = decide_tile_layout(90, 90, kGap, kMedium, true, false, 3, 0, true);
    CHECK(hidden.label == TileLabelRung::None);
    CHECK(hidden.icon_rung == 3);
}

TEST_CASE("a detail line under the label costs a column its height and a row nothing",
          "[tile][layout][1805]") {
    // Value-less, so rung 3 stacks 48+4+22 = 74 without the line and
    // 74+4+18 = 96 with it.
    TileRungMetrics with_detail[kTileRungs];
    for (int r = 0; r < kTileRungs; ++r) {
        with_detail[r] = kMedium[r];
        with_detail[r].detail_h = 18;
    }
    const TileVerdict plain = decide_tile_layout(110, 96, kGap, kMedium, false, true);
    const TileVerdict tight = decide_tile_layout(110, 95, kGap, with_detail, false, true);
    const TileVerdict exact = decide_tile_layout(110, 96, kGap, with_detail, false, true);
    REQUIRE(plain.direction == TileDirection::Column);
    REQUIRE(plain.label == TileLabelRung::Label);
    CHECK(exact.icon_rung == 3);
    CHECK(exact.direction == TileDirection::Column);
    CHECK(tight.icon_rung < 3);

    // A row never draws the line, so a box too short to stack decides as it would without it.
    const TileVerdict row_plain = decide_tile_layout(160, 38, kGap, kMedium, false, true);
    const TileVerdict row_detail = decide_tile_layout(160, 38, kGap, with_detail, false, true);
    REQUIRE(row_plain.direction == TileDirection::Row);
    CHECK(row_detail.direction == row_plain.direction);
    CHECK(row_detail.icon_rung == row_plain.icon_rung);
    CHECK(row_detail.label == row_plain.label);
}
