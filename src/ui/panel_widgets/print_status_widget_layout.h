// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Pure layout decision for the Print Status home tile.
//
// Free of LVGL so it is unit-testable without a display. PrintStatusWidget measures
// what each part of panel_widget_print_status.xml draws and feeds it here; this header
// picks the rung and the rows the XML shows.
//
// The tile offers three rungs, in both states:
//   Glance  the one row that matters: "11% · 33m" while printing, the action buttons idle.
//   Cell    a stacked column: the name over the progress (or over the buttons, idle).
//   Wide    the picture beside that column.
// Under the rung's block come optional rows, each shown only where the height left
// holds it, in priority order. A row that does not fit ends the list, so a lower row
// never shows while a higher one is missing. Printing, the rows sit in the text
// column, so a Wide tile fits them to wide_column_w and its picture runs the
// card's height.

#include "src/ui/panel_widgets/size_rung.h"

namespace helix {

/// One optional row: the width it needs and the height it adds, its gap included.
struct PrintTileRow {
    int w = 0;
    int h = 0;
};

struct PrintStatusWidgetLayoutInput {
    int content_w = 0; ///< the box the content draws in, chrome already subtracted
    int content_h = 0;
    bool active = false; ///< a job holds the machine: preparing, printing or paused
    /// Glance, Cell and Wide, measured for the state being decided. Idle rungs
    /// include the action buttons, which are the idle tile's reason to exist.
    RungNeeds needs;
    /// The secondary line: "Done 10:21 · 25 / 240" printing, "Completed 23h ago · 18m" idle.
    /// It sits in the text column, which a Wide tile narrows to wide_column_w.
    PrintTileRow detail;
    int wide_column_w = 0;
    /// Pause and Stop while printing, icon-only. Idle, the buttons are in the rungs.
    PrintTileRow controls;
    int controls_labelled_w = 0; ///< the button row with every caption
    PrintTileRow up_next;
    bool has_up_next = false; ///< a queued job is waiting
    PrintTileRow temps;
    /// The tile spans at least 5x2 cells (or 2x5): the only size that shows the
    /// temperatures, which the rest of Home already shows.
    bool big_tile = false;
    int thumb_min_h = 0; ///< the shortest picture worth drawing above a Cell's column
    /// Idle only: the tile shows a rotating tip and the greeting line. The tip
    /// outranks the last print, so a tile that holds the tip or the print's
    /// name, not both, shows the tip.
    bool tips = false;
    /// The tip at its shortest: two lines inside its padding. It takes whatever
    /// height the other rows leave, ahead of the picture.
    PrintTileRow tip;
    /// "Good evening" alone; greeting_full_w also fits the lifetime print time.
    PrintTileRow greeting;
    int greeting_full_w = 0;
};

struct PrintStatusWidgetLayoutVerdict {
    SizeRung rung = SizeRung::Glance;
    bool fits = false;
    bool show_thumb = false;
    bool show_detail = false;
    bool show_controls = false;
    bool controls_labelled = false;
    bool show_up_next = false;
    bool show_temps = false;
    bool show_tip = false;
    bool show_greeting = false;
    /// The greeting line carries the lifetime print time too.
    bool greeting_full = false;
    /// Idle in a tall tile: the tip keeps its own height and the picture above
    /// the name takes the rest.
    bool tall = false;
    /// The box the tip gets when shown: its row and whatever height is left.
    int tip_w = 0;
    int tip_h = 0;
    /// What the shown parts add up to, for the invariant that the tile never draws
    /// past its content box.
    int used_h = 0;
};

/// Whether a tile spans at least 5x2 or 2x5 whole cells. Spans are in grid
/// tracks, @p tracks_per_cell to a cell, as the grid grants them.
[[nodiscard]] constexpr bool print_status_is_big_tile(int colspan, int rowspan,
                                                      int tracks_per_cell) {
    const int two = 2 * tracks_per_cell;
    const int five = 5 * tracks_per_cell;
    return (colspan >= five && rowspan >= two) || (colspan >= two && rowspan >= five);
}

[[nodiscard]] constexpr PrintStatusWidgetLayoutVerdict
decide_print_status_widget_layout(const PrintStatusWidgetLayoutInput& in) {
    PrintStatusWidgetLayoutVerdict v;
    v.rung = choose_size_rung(in.content_w, in.content_h, in.needs);
    v.fits = holds_any_rung(in.content_w, in.content_h, in.needs);
    if (!v.fits)
        return v;
    const bool tips = in.tips && !in.active;
    // Idle with tips, a tile too short for the print's name and the tip together
    // gives the name's place to the tip.
    if (tips && v.rung != SizeRung::Glance && in.content_w >= in.tip.w &&
        in.content_h - in.needs.at(v.rung).h < in.tip.h &&
        in.content_h - in.needs.glance.h >= in.tip.h) {
        v.rung = SizeRung::Glance;
    }

    // Tall: idle with the tip up, a tile whose spare height holds a picture at
    // least as big as Wide's side picture stacks as a Cell, the picture on top.
    if (tips && (v.rung == SizeRung::Wide || v.rung == SizeRung::Cell) &&
        in.content_w >= in.needs.cell.w && in.content_w >= in.tip.w) {
        const int spare = in.content_h - in.needs.cell.h - in.tip.h - in.greeting.h - in.detail.h -
                          (in.has_up_next ? in.up_next.h : 0);
        const int side = in.content_w - in.wide_column_w;
        if (spare >= (in.thumb_min_h > side ? in.thumb_min_h : side) && spare > 0) {
            v.rung = SizeRung::Cell;
            v.tall = true;
        }
    }
    const RungBox& base = in.needs.at(v.rung);
    int left = in.content_h - base.h;
    v.used_h = base.h;
    const bool roomy = v.rung != SizeRung::Glance;
    const auto take_in = [&](const PrintTileRow& row, int width) {
        if (left < row.h || width < row.w)
            return false;
        left -= row.h;
        v.used_h += row.h;
        return true;
    };
    const int column_w = v.rung == SizeRung::Wide ? in.wide_column_w : in.content_w;
    // Printing, every row is in the text column; idle, only the detail line is.
    const int rows_w = in.active ? column_w : in.content_w;
    const auto take = [&](const PrintTileRow& row) { return take_in(row, rows_w); };

    // The idle buttons are inside every rung; printing, they are the first row
    // under the progress.
    bool open = roomy;
    if (in.active) {
        v.show_detail = open && take_in(in.detail, column_w);
        open = v.show_detail;
        v.show_controls = open && take(in.controls);
        open = v.show_controls;
    } else {
        v.show_controls = true;
        v.show_tip = tips && take(in.tip);
        v.show_detail = open && take_in(in.detail, column_w);
        open = v.show_detail;
        v.show_greeting = v.show_tip && (open || v.rung == SizeRung::Glance) && take(in.greeting);
        v.greeting_full = v.show_greeting && rows_w >= in.greeting_full_w;
        open = open && (v.show_greeting || !v.show_tip);
    }
    v.controls_labelled = v.show_controls && rows_w >= in.controls_labelled_w;

    v.show_up_next = open && in.has_up_next && take(in.up_next);
    open = open && (v.show_up_next || !in.has_up_next);
    v.show_temps = open && in.active && in.big_tile && take(in.temps);

    // Wide draws the picture beside its column. A Cell gives it what the rows
    // left, unless the tip is up: then the tip takes it.
    if (v.show_tip && v.tall) {
        v.tip_w = rows_w;
        v.tip_h = in.tip.h;
        v.show_thumb = true;
        v.used_h += left;
    } else if (v.show_tip) {
        v.tall = false;
        v.tip_w = rows_w;
        v.tip_h = in.tip.h + left;
        v.used_h += left;
        if (v.rung == SizeRung::Wide)
            v.show_thumb = true;
    } else if (v.rung == SizeRung::Wide) {
        v.show_thumb = true;
    } else if (v.rung == SizeRung::Cell && in.thumb_min_h > 0 && left >= in.thumb_min_h) {
        v.show_thumb = true;
        v.used_h += left;
    }
    return v;
}

} // namespace helix
