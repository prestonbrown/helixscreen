// SPDX-License-Identifier: GPL-3.0-or-later
#include "print_detail_layout.h"

#include "../catch_amalgamated.hpp"

using helix::ui::decide_detail_portrait_preview;

namespace {
// 480x800 portrait numbers: preview 452 wide -> base 226 (2:1), floor 150.
constexpr int W = 452;
constexpr int BASE = W / 2;
constexpr int kFloor = W / 3;
constexpr int kTile = 48;
constexpr int kGap = 6;
constexpr int kGridTop = 120; // tile grid starts 120px into the scroll content
constexpr int kPitch = kTile + kGap;
// The shrink target: the middle of the second tile row.
constexpr int TARGET = kGridTop + kPitch + kTile / 2;

} // namespace

TEST_CASE("portrait preview height for a column of a preview and tile rows",
          "[print_detail_layout]") {
    constexpr int kFits = BASE + 200;
    constexpr int kShort = 378; // base leaves 152px, too little for the content below
    // nudged rows: the edge falls in a grid gap or a tile's outer quarter and moves mid-tile
    constexpr int kInGap = BASE + kGridTop + 2 * kPitch - 3;
    constexpr int kRowTop = BASE + kGridTop + 2 * kPitch + 8;
    constexpr int kRowBottom = BASE + kGridTop + kPitch + kTile - 2;
    constexpr int kNudge = -1; // any height under base that leaves the edge mid-tile
    struct Row {
        const char* name;
        int avail, content, tile;
        bool fit_all;
        int expected;
    };
    const Row rows[] = {
        {"content fits", kFits, 150, kTile, false, BASE},
        {"no tile rows", 400, 1000, 0, false, BASE},
        {"overflow cuts row 2 through its middle", kShort, 300, kTile, false, kShort - TARGET},
        {"content ends before row 2's middle", kShort, 170, kTile, false, kShort - 170},
        {"shrink stops at the width / 3 floor", 298, 300, kTile, false, kFloor},
        {"edge already mid-tile", BASE + TARGET, 1000, kTile, false, BASE},
        {"edge in a grid gap", kInGap, 1000, kTile, false, kNudge},
        {"edge in a tile's top outer quarter", kRowTop, 1000, kTile, false, kNudge},
        {"edge in a tile's bottom outer quarter", kRowBottom, 1000, kTile, false, kNudge},
        {"fit_all shows the whole content", kShort, 220, kTile, true, kShort - 220},
        {"the same column without fit_all", kShort, 220, kTile, false, kShort - TARGET},
        {"fit_all below the floor cuts row 2", kShort, 300, kTile, true, kShort - TARGET},
        {"fit_all on a column that fits at base", kFits, 150, kTile, true, BASE},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        const int h = decide_detail_portrait_preview(W, row.avail, row.content, kGridTop, row.tile,
                                                     kGap, row.fit_all);
        if (row.expected != kNudge) {
            CHECK(h == row.expected);
            continue;
        }
        CHECK(h < BASE);
        CHECK(BASE - h <= kGap + kTile / 2);
        const int in_row = (row.avail - h - kGridTop) % kPitch;
        CHECK(in_row >= kTile / 4);
        CHECK(in_row <= kTile - kTile / 4);
    }
}
