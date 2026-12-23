// SPDX-License-Identifier: GPL-3.0-or-later

#include "../test_helpers/sample_checks.h"
#include "print_status_tile_layout.h"

#include "../catch_amalgamated.hpp"

using namespace helix;

namespace {
PrintStatusTileLayout L(int w, int h) {
    return decide_print_status_tile_layout(w, h, 8, 48, 96);
}
} // namespace

TEST_CASE("tile layout: arrangement, strip and checklist by content size",
          "[print_status_tile_layout]") {
    constexpr auto kSide = PrintStatusArrangement::SideBySide;
    constexpr auto kStack = PrintStatusArrangement::Stacked;
    struct Row {
        int w, h;
        PrintStatusArrangement arrangement;
        bool strip_stacked, checklist_compact;
    };
    const Row rows[] = {
        {724, 414, kSide, false, false}, {426, 279, kSide, false, false},
        {438, 224, kSide, false, true},  {304, 346, kSide, true, true},
        {256, 346, kSide, true, true},   {920, 528, kSide, false, false},
    };
    for (const auto& row : rows) {
        CAPTURE(row.w, row.h);
        const auto l = L(row.w, row.h);
        CHECK(l.arrangement == row.arrangement);
        CHECK(l.strip_stacked == row.strip_stacked);
        CHECK(l.checklist_compact == row.checklist_compact);
    }
    const auto wide = L(724, 414);
    CHECK(wide.job_w + wide.printer_w + 8 == 724);

    const auto tall = L(480, 610);
    CHECK(tall.arrangement == kStack);
    CHECK(tall.strip_stacked);
    CHECK(tall.strip_h == 96);
    CHECK(tall.job_w == 480);
    CHECK(tall.job_h + tall.printer_h + 8 == 610 - 96 - 8);
    CHECK(tall.job_h > tall.printer_h);

    // Stacks only when tall enough.
    CHECK(L(400, 499).arrangement == kSide);
    CHECK(L(400, 500).arrangement == kStack);
    CHECK(L(500, 500).arrangement == kSide);
}

// 304x1254 is 320x1480's content box: its tiles split 1142 as 623 job, 519 printer. The job
// tile keeps 170, so a section and its gap get at most 453.
TEST_CASE("tile layout: the Tune section comes out of the job tile's spare height, after the tray",
          "[print_status_tile_layout][tune_inline]") {
    struct Row {
        int w, h;
        bool tray;
        int tune_wanted;
        int tune_h, lane_tray_h, job_h, printer_h;
    };
    const Row rows[] = {
        {304, 1254, false, 0, 0, 0, 623, 519}, // not measured yet: nothing to reserve
        {304, 1254, false, 400, 400, 0, 623 - 408, 519},
        {304, 1254, false, 445, 445, 0, 623 - 453, 519},
        {304, 1254, false, 446, 0, 0, 623, 519},
        {304, 1254, true, 300, 300, 120, 623 - 128 - 308, 519},
        {304, 1254, true, 330, 0, 120, 623 - 128, 519}, // short of room, Tune drops out
    };
    for (const auto& row : rows) {
        CAPTURE(row.tray, row.tune_wanted);
        const auto l =
            decide_print_status_tile_layout(row.w, row.h, 8, 48, 96, row.tray, 0, row.tune_wanted);
        REQUIRE(l.arrangement == PrintStatusArrangement::Stacked);
        CHECK(l.tune_h == row.tune_h);
        CHECK(l.lane_tray_h == row.lane_tray_h);
        CHECK(l.job_h == row.job_h);
        CHECK(l.printer_h == row.printer_h);
        CHECK((l.lane_tray == PrintStatusLaneTray::Strip) == (row.lane_tray_h > 0));
    }
    // 480x800's content box: stacked, but the job tile has only 96 to spare.
    const auto p480 = decide_print_status_tile_layout(448, 600, 8, 48, 96, false, 0, 300);
    REQUIRE(p480.arrangement == PrintStatusArrangement::Stacked);
    CHECK(p480.tune_h == 0);
    CHECK(p480.job_h + p480.printer_h + 8 == 600 - 96 - 8);
    // 800x480: side by side never shows it.
    CHECK(decide_print_status_tile_layout(724, 414, 8, 48, 96, false, 0, 100).tune_h == 0);
}

// Ultrawide columns: preview square, info, printer, readouts, buttons.

namespace {
/// Preview, printer, info and actions, plus the Tune and readouts columns when
/// shown, each with one gap.
int32_t columns_total(const PrintStatusColumns& c, int32_t gap) {
    const int32_t columns = c.preview_w + c.info_w + c.printer_w + c.readouts_w + c.actions_w;
    const int32_t gaps = 3 + (c.tune_w > 0 ? 1 : 0) + (c.readouts_w > 0 ? 1 : 0);
    return columns + c.tune_w + gaps * gap;
}
} // namespace

// The columns in order of giving way: the readouts go before the Tune column, which shows only
// while the info column keeps its floor (70% of the height); a lane tray never meets readouts.
TEST_CASE("ultrawide columns: widths by content size, Tune and lane tray",
          "[print_status_tile_layout][ultrawide][tune_inline]") {
    struct Row {
        int w, h, gap;
        bool tune, tray;
        int tune_w, readouts_w, printer_w, preview_w, actions_w, info_w;
    };
    const Row rows[] = {
        {1410, 269, 6, true, false, 295, 0, 376, 269, 102, 344},  // 1480x320
        {1820, 372, 8, true, false, 300, 0, 520, 372, 141, 455},  // 1920x440: Tune capped
        {1410, 269, 6, false, false, 0, 250, 376, 269, 102, 389}, // no running print
        {1700, 372, 8, false, false, 0, 337, 372, 372, -1, 446},  // printer at its floor
        {1100, 340, 8, false, true, 0, 0, 340, 204, 129, 403},    // preview at its 60% floor
    };
    for (const auto& row : rows) {
        CAPTURE(row.w, row.h, row.tune, row.tray);
        const auto c = decide_print_status_columns(row.w, row.h, row.gap, row.tune, row.tray);
        CHECK(c.tune_w == row.tune_w);
        CHECK(c.readouts_w == row.readouts_w);
        CHECK(c.printer_w == row.printer_w);
        CHECK(c.preview_w == row.preview_w);
        if (row.actions_w >= 0) {
            CHECK(c.actions_w == row.actions_w);
        }
        CHECK(c.info_w == row.info_w);
        CHECK(columns_total(c, row.gap) == row.w);
    }

    // Readouts and Tune stay together down to 1448 px; one less and the readouts go.
    const auto with_both = decide_print_status_columns(1448, 269, 6, true);
    CHECK(with_both.tune_w == 295);
    CHECK(with_both.readouts_w == 188);
    CHECK(with_both.info_w == 269);
    const auto tune_only = decide_print_status_columns(1447, 269, 6, true);
    CHECK(tune_only.tune_w == 295);
    CHECK(tune_only.readouts_w == 0);
    CHECK(tune_only.info_w > 269);
    CHECK(columns_total(tune_only, 6) == 1447);

    // Without readouts, Tune stays down to 1173 px; below that the Tune button comes back.
    const auto fits = decide_print_status_columns(1173, 269, 6, true);
    CHECK(fits.tune_w == 295);
    CHECK(fits.readouts_w == 0);
    CHECK(fits.info_w == 188);
    const auto short_by_one = decide_print_status_columns(1172, 269, 6, true);
    CHECK(short_by_one.tune_w == 0);
    CHECK(short_by_one.info_w > 188);
    CHECK(columns_total(short_by_one, 6) == 1172);

    // Readouts alone show only while the info column is as wide as the height.
    const auto with = decide_print_status_columns(1300, 340, 8);
    CHECK(with.readouts_w == 255);
    CHECK(with.info_w == 340);
    CHECK(columns_total(with, 8) == 1300);
    const auto without = decide_print_status_columns(1299, 340, 8);
    CHECK(without.readouts_w == 0);
    CHECK(without.info_w > 340);
    CHECK(columns_total(without, 8) == 1299);

    const auto tray = decide_print_status_columns(1880, 400, 12, false, true);
    CHECK(tray.readouts_w == 0);
    CHECK(tray.info_w >= 400);
    CHECK(columns_total(tray, 12) == 1880);

    // From the Medium tier up the type is larger, and Tune rows clip below 95% of the height.
    CHECK(decide_print_status_columns(1850, 402, 12, true, true).tune_w == 381);
    CHECK(decide_print_status_columns(1850, 372, 12, true, true).tune_w == 300);
    CHECK(decide_print_status_columns(3200, 624, 12, true, true).tune_w == 592);
}

TEST_CASE("ultrawide columns never narrow the printer picture for Tune",
          "[print_status_tile_layout][ultrawide][tune_inline]") {
    int shown = 0;
    helix::test::SampleChecks samples;
    for (int32_t h = 200; h <= 480; h += 20) {
        for (int32_t w = 2 * h; w <= 2600; w += 37) {
            const auto c = decide_print_status_columns(w, h, 8, true);
            if (c.tune_w == 0) {
                continue;
            }
            ++shown;
            INFO(w << "x" << h);
            SAMPLE_CHECK(samples, c.printer_w == h * 140 / 100, w * 1000 + h);
            SAMPLE_CHECK(samples, c.info_w >= h * 70 / 100, w * 1000 + h);
            SAMPLE_CHECK(samples, columns_total(c, 8) == w, w * 1000 + h);
        }
    }
    CHECK(shown > 0);
    samples.done(3 * static_cast<size_t>(shown));
}

TEST_CASE("ultrawide tile layout sizes the job tile as the preview square",
          "[print_status_tile_layout][ultrawide]") {
    const auto l = decide_print_status_ultrawide_layout(1410, 269, 6, false, true);
    CHECK(l.arrangement == PrintStatusArrangement::SideBySide);
    CHECK(l.job_w == 269);
    CHECK(l.job_h == 269);
    CHECK(l.printer_w == 376);
    CHECK(l.printer_h == 269);
    CHECK(l.columns.info_w == 344);
    CHECK_FALSE(l.checklist_compact);
    CHECK(decide_print_status_ultrawide_layout(900, 160, 6).checklist_compact);
}
