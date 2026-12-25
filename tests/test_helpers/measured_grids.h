// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <vector>

namespace helix::test {

/// One measured geometry: a resolution, the home grid container's content box
/// at that resolution, the gutter (home_grid_gap at that breakpoint), and the grid
/// the sizing model produces, in tracks.
///
/// content_w/content_h/gutter were read off a live instance per resolution:
/// `HELIX_SCREEN_SIZE=<WxH> helix-screen --test -vv`, then the
/// `[PanelWidgetManager] Grid layout:` and `Track geometry:` lines. The content
/// box is a property of the panel chrome and does not change with the track
/// count, so it is stable data to pin against.
struct MeasuredGrid {
    const char* name;
    int panel_w, panel_h;
    int content_w, content_h;
    int gutter;
    int cols, rows;
};

// clang-format off
inline const std::vector<MeasuredGrid> kMeasuredGrids = {
    //  name                        panel        content     gut   grid
    {"micro 480x272",            480,  272,   430,  264,   2,   12,  8},
    {"micro 532x300",            532,  300,   482,  292,   2,   14,  8},
    {"micro portrait 272x480",   272,  480,   264,  394,   2,    8, 12},
    {"tiny 480x320",             480,  320,   418,  312,   2,   10,  8},
    {"tiny portrait 320x480",    320,  480,   312,  394,   2,    8, 10},
    {"small 480x400",            480,  400,   414,  388,   4,   10, 10},
    {"small portrait 400x480",   400,  480,   388,  390,   4,   10, 10},
    {"medium 800x480",           800,  480,   710,  466,   5,   12,  8},
    {"portrait 480x800",         480,  800,   466,  664,   5,    8, 12},
    {"large 1024x600",          1024,  600,   904,  584,  10,   16, 10},
    {"large portrait 600x1024",  600, 1024,   584,  868,  10,   10, 14},
    {"xlarge 1280x720",         1280,  720,  1128,  700,  10,   16, 10},
    {"xlarge portrait 720x1280", 720, 1280,   700, 1120,  10,   10, 16},
    {"ultrawide 1920x440",      1920,  440,  1832,  428,   4,   46, 10},
    {"ultratall 440x1920",       440, 1920,   428, 1768,   4,   10, 44},
    {"ultratall 320x1480",       320, 1480,   312, 1332,   2,    8, 34},
    {"ultrawide 1480x320",      1480,  320,  1418,  312,   2,   36,  8},
    {"xxlarge 1920x1080",        1920, 1080,  1720, 1056,  12,   24, 14},
    {"micro 320x240",            320,  240,   270,  232,   2,    8,  6},
    {"xxlarge portrait 1080x1920", 1080, 1920, 1056, 1756, 12,   14, 24},
    {"xxlarge portrait 1080x2400", 1080, 2400, 1056, 2236, 12,   14, 32},
    // A panel under a UI scale lays out as its size divided by the scale, so it is
    // pinned in layout pixels. 1080x2400 at 405 DPI (scale 1.8) measured content
    // 1052x2120 and gutter 18 device px: the large tier's 10x20 grid.
    {"large portrait 1080x2400 at 180%", 600, 1333, 584, 1178, 10, 10, 20},
    {"ultrawide 1920x480",      1920,  480,  1830,  466,   5,   30,  8},
    {"ultrawide 2560x720",      2560,  720,  2464,  700,  10,   34, 10},
    // The printer panels at the UI Scale steps whose grid is not their tier's own.
    {"800x480 at 125%", 640, 384, 556, 376, 2, 14, 10},
    {"800x480 at 150%", 533, 320, 449, 312, 2, 12, 8},
    {"1024x600 at 150%", 683, 400, 595, 388, 4, 14, 10},
    {"1024x600 at 175%", 585, 343, 501, 335, 2, 12, 8},
    {"1280x720 at 175%", 731, 411, 643, 399, 4, 16, 10},
    {"1280x720 at 200%", 640, 360, 556, 352, 2, 14, 8},
    {"480x800 at 125%", 384, 640, 376, 526, 2, 10, 14},
    {"480x800 at 150%", 320, 533, 312, 445, 2, 8, 12},
    {"600x1024 at 150%", 400, 683, 388, 563, 4, 10, 14},
    {"600x1024 at 175%", 343, 585, 335, 469, 2, 8, 12},
    {"720x1280 at 200%", 360, 640, 352, 524, 2, 8, 14},
    // The iOS app lays out in SDL's logical size (native pixels less all four safe-area insets,
    // halved), measured landscape in the iOS 18.6 simulator. The iPhone 16 (1101x558 logical,
    // 245 DPI, scale 1.087) measured content 972x542 and gutter 5: in layout pixels, the medium
    // tier's 14x8 grid. The iPad (A16) lays out exactly as the iPad Air 11.
    {"ios iPhone SE 667x375",     667,  375,   583,  367,   2,   14, 10},
    {"ios iPhone 16 1101x558 at 109%", 1013, 513, 894, 499, 5,   14,  8},
    {"ios iPad mini 1133x719",   1133,  719,   981,  699,  10,   14, 10},
    {"ios iPad 11in 1180x795",   1180,  795,  1028,  775,  10,   14, 10},
    {"ios iPad Pro 13in 1376x1007", 1376, 1007, 1220,  983, 12,  16, 14},
};
// clang-format on

} // namespace helix::test
