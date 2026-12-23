// SPDX-License-Identifier: GPL-3.0-or-later

#include "print_status_tile_layout.h"

#include "../catch_amalgamated.hpp"

using namespace helix;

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
