// SPDX-License-Identifier: GPL-3.0-or-later

#include "print_status_tile_layout.h"

#include <algorithm>

namespace helix {

namespace {
constexpr int32_t kStackedMinHeight = 500;
constexpr int32_t kStackedStripMaxWidth = 400;
constexpr int32_t kJobTileWeight = 236;
constexpr int32_t kPrinterTileWeight = 196;
constexpr int32_t kCompactMinJobWidth = 180;
constexpr int32_t kCompactMinJobHeight = 170;

// Ultrawide column widths as percent of the content height. The printer
// picture's tagged images are about 1.4:1 with their callouts beside them;
// the readouts fit a label and a "220 / 220°C" value; the buttons a label.
constexpr int32_t kPrinterPct = 140;
constexpr int32_t kReadoutsPct = 93;
constexpr int32_t kActionsPct = 38;
// The info column should reach this share of the height before the other
// columns stop giving: the lane tray over the info card needs the width.
constexpr int32_t kInfoTargetPct = 120;
// The readouts column stays only while the info column keeps this share of the height.
constexpr int32_t kInfoWithReadoutsPct = 100;
// The lane tray sits over the info card in the info column: this share of the
// height, and the card takes the rest.
constexpr int32_t kUltrawideTrayPct = 48;
// The inline Tune column: flow stacked under speed and the Z-offset controls
// on one row need about this much, and a taller screen would only spread the
// same buttons wider. Its width comes from the readouts and the preview, down
// to kFloorWithTunePct, never from the printer picture; the info column keeps
// kFloorWithTunePct too. With less room the Tune button opens the overlay.
constexpr int32_t kTunePct = 110;
constexpr int32_t kTuneMaxWidth = 300;
// Screens 480 tall and up (content 400 and up) use the Medium type tier and
// above, whose type grows with the height: the Z-offset step buttons and the
// pressure-advance row clip below 95% of the content height there (measured at
// 1920x480, content 402: 300 px clips the steps, 340 wraps the PA row, 380 fits).
constexpr int32_t kTuneMediumMinH = 400;
constexpr int32_t kTuneMediumPct = 95;
constexpr int32_t kFloorWithTunePct = 70;
// The floors the printer, readouts and preview give width down to, in that
// order, before the info column narrows below the height.
constexpr int32_t kPrinterFloorPct = 100;
constexpr int32_t kReadoutsFloorPct = 75;
constexpr int32_t kPreviewFloorPct = 60;

// The stacked lane tray strip's height.
constexpr int32_t kLaneTrayHeight = 120;

// The stacked printer tile's most height, as percent of its width: the printer
// picture is about as tall as the tile is wide, and more only pads it.
constexpr int32_t kPrinterTileMaxPct = 105;

// The stacked preview's picture area: a wide camera's shape at the full width.
// The extras give way to it: Tune has its button, the lane tray its bars in the
// strip's lines.
constexpr int32_t kPictureAspectW = 16;
constexpr int32_t kPictureAspectH = 9;

bool is_compact_job(int32_t job_w, int32_t job_h) {
    return job_w < kCompactMinJobWidth || job_h < kCompactMinJobHeight;
}
} // namespace

PrintStatusTileLayout decide_print_status_tile_layout(int32_t content_w, int32_t content_h,
                                                      int32_t gap, int32_t strip_row_h,
                                                      int32_t strip_stacked_h, bool lane_tray,
                                                      int32_t job_content_h, int32_t tune_natural_h,
                                                      int32_t job_text_h, int32_t lines_extra_h) {
    PrintStatusTileLayout out;
    const bool stacked = content_h > content_w && content_h >= kStackedMinHeight;
    out.arrangement =
        stacked ? PrintStatusArrangement::Stacked : PrintStatusArrangement::SideBySide;
    out.strip_stacked = stacked || content_w < kStackedStripMaxWidth;
    out.strip_h = out.strip_stacked ? strip_stacked_h : strip_row_h;

    // Carve order, top to bottom of the decision:
    //  1. the strip and its gap come off the content height;
    //  2. the tiles split what is left, 236:196 stacked or halves side by side.
    //     The stacked printer tile stops where its picture does, and the job
    //     tile takes the rest;
    //  3. extras come out of the job tile only, and only while it keeps the
    //     picture area over its text and the height what it shows now needs.
    //     The printer picture is never squeezed to make room. The lane tray
    //     goes first, then the inline Tune section.
    const int32_t area_h = std::max<int32_t>(0, content_h - out.strip_h - gap);
    if (stacked) {
        const int32_t usable = std::max<int32_t>(0, area_h - gap);
        out.job_w = out.printer_w = content_w;
        out.printer_h =
            std::min(usable - usable * kJobTileWeight / (kJobTileWeight + kPrinterTileWeight),
                     content_w * kPrinterTileMaxPct / 100);
        out.job_h = usable - out.printer_h;
        const int32_t picture_floor =
            std::max({kCompactMinJobHeight, job_content_h,
                      job_text_h + content_w * kPictureAspectH / kPictureAspectW});
        if (lane_tray && out.job_h - gap - kLaneTrayHeight >= picture_floor) {
            out.lane_tray = PrintStatusLaneTray::Strip;
            out.lane_tray_h = kLaneTrayHeight;
            out.job_h -= kLaneTrayHeight + gap;
        } else if (lane_tray) {
            out.lane_tray = PrintStatusLaneTray::Lines;
            out.strip_h += lines_extra_h;
            out.job_h -= lines_extra_h;
        }
        if (tune_natural_h > 0 && out.job_h - gap - tune_natural_h >= picture_floor) {
            out.job_h -= tune_natural_h + gap;
            out.tune_h = tune_natural_h;
        }
    } else {
        const int32_t usable = std::max<int32_t>(0, content_w - gap);
        out.job_w = usable / 2;
        out.printer_w = usable - out.job_w;
        out.job_h = out.printer_h = area_h;
    }
    out.checklist_compact = is_compact_job(out.job_w, out.job_h);
    return out;
}

namespace {
PrintStatusColumns fit_columns(int32_t content_w, int32_t h, int32_t gap, bool tune,
                               bool readouts) {
    PrintStatusColumns c;
    c.preview_w = h;
    c.printer_w = h * kPrinterPct / 100;
    c.readouts_w = readouts ? h * kReadoutsPct / 100 : 0;
    c.actions_w = h * kActionsPct / 100;
    c.tune_w = tune ? std::min(h * kTunePct / 100,
                               h >= kTuneMediumMinH ? h * kTuneMediumPct / 100 : kTuneMaxWidth)
                    : 0;
    // Preview, printer, info and actions, plus the Tune and readouts columns that show.
    const int32_t gaps = (3 + (tune ? 1 : 0) + (readouts ? 1 : 0)) * gap;
    const auto rest = [&]() {
        return content_w - gaps - c.preview_w - c.printer_w - c.readouts_w - c.actions_w - c.tune_w;
    };
    int32_t deficit = h * kInfoTargetPct / 100 - rest();
    const auto give = [&](int32_t& col, int32_t floor_pct) {
        const int32_t spare = std::max<int32_t>(0, col - h * floor_pct / 100);
        const int32_t taken = std::clamp<int32_t>(deficit, 0, spare);
        col -= taken;
        deficit -= taken;
    };
    if (tune) {
        give(c.readouts_w, kFloorWithTunePct);
        give(c.preview_w, kFloorWithTunePct);
    } else {
        give(c.printer_w, kPrinterFloorPct);
        give(c.readouts_w, kReadoutsFloorPct);
        give(c.preview_w, kPreviewFloorPct);
    }
    c.info_w = std::max<int32_t>(0, rest());
    return c;
}
} // namespace

PrintStatusColumns decide_print_status_columns(int32_t content_w, int32_t content_h, int32_t gap,
                                               bool tune, bool lane_tray) {
    const int32_t h = std::max<int32_t>(0, content_h);
    // Candidates, richest first: the first whose info column keeps its floor
    // wins. The readouts repeat the printer picture's callouts, so they only
    // stay while the info column is still as wide as the height beside them,
    // and they go before the Tune column does; the lane tray stands in for them.
    const auto keeps_floor = [&](const PrintStatusColumns& c) {
        const int32_t floor_pct = c.readouts_w > 0 ? kInfoWithReadoutsPct : kFloorWithTunePct;
        return c.info_w >= h * floor_pct / 100;
    };
    for (const bool with_tune : {true, false}) {
        if (with_tune && !tune) {
            continue;
        }
        for (const bool with_readouts : {true, false}) {
            if (with_readouts && lane_tray) {
                continue;
            }
            const PrintStatusColumns c = fit_columns(content_w, h, gap, with_tune, with_readouts);
            if (keeps_floor(c)) {
                return c;
            }
        }
    }
    return fit_columns(content_w, h, gap, false, false);
}

PrintStatusTileLayout decide_print_status_ultrawide_layout(int32_t content_w, int32_t content_h,
                                                           int32_t gap, bool lane_tray, bool tune) {
    PrintStatusTileLayout out;
    out.lane_tray = lane_tray ? PrintStatusLaneTray::Column : PrintStatusLaneTray::None;
    out.columns = decide_print_status_columns(content_w, content_h, gap, tune, lane_tray);
    // The tray sits over the info card in the info column.
    out.lane_tray_h = lane_tray ? std::max<int32_t>(0, content_h) * kUltrawideTrayPct / 100 : 0;
    out.job_w = out.columns.preview_w;
    out.job_h = content_h;
    out.printer_w = out.columns.printer_w;
    out.printer_h = content_h;
    out.checklist_compact = is_compact_job(out.job_w, out.job_h);
    return out;
}

} // namespace helix
