// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_print_status_widget_layout.cpp
 * @brief decide_print_status_widget_layout(): which rows the Print Status tile shows
 * at each size, in each state. Rung choice itself is choose_size_rung's
 * (test_size_rung.cpp).
 *
 * Run with: ./build/bin/helix-tests "[print_status_widget][layout]"
 */

#include "src/ui/panel_widgets/print_status_widget_layout.h"

#include <string>

#include "../catch_amalgamated.hpp"

using namespace helix;

namespace {

// Round numbers in the proportions the 800x480 theme measures.
PrintStatusWidgetLayoutInput printing(int w, int h) {
    PrintStatusWidgetLayoutInput in;
    in.content_w = w;
    in.content_h = h;
    in.wide_column_w = w * 6 / 10;
    in.active = true;
    in.needs.glance = rung_box(90, 20);
    in.needs.cell = rung_box(120, 70);
    in.needs.wide = rung_box(260, 70);
    in.detail = {150, 20};
    in.controls = {100, 45};
    in.controls_labelled_w = 220;
    in.up_next = {120, 20};
    in.has_up_next = true;
    in.temps = {300, 25};
    in.thumb_min_h = 40;
    return in;
}

PrintStatusWidgetLayoutInput idle(int w, int h) {
    PrintStatusWidgetLayoutInput in = printing(w, h);
    in.active = false;
    // Idle rungs carry the buttons: Glance is the buttons alone.
    in.needs.glance = rung_box(100, 45);
    in.needs.cell = rung_box(120, 70);
    in.needs.wide = rung_box(260, 90);
    return in;
}

PrintStatusWidgetLayoutInput idle_tips(int w, int h) {
    PrintStatusWidgetLayoutInput in = idle(w, h);
    in.tips = true;
    in.tip = {110, 50};
    in.greeting = {80, 20};
    in.greeting_full_w = 200;
    return in;
}

} // namespace

TEST_CASE("print status tile: printing rows arrive in priority order, never skipping one",
          "[print_status_widget][layout]") {
    struct Row {
        const char* label;
        int w, h;
        SizeRung rung;
        bool detail, controls, up_next;
    };
    const Row rows[] = {
        {"glance: the progress line alone", 100, 200, SizeRung::Glance, false, false, false},
        {"room for the detail line only", 200, 90, SizeRung::Cell, true, false, false},
        {"the short up-next row would fit", 200, 110, SizeRung::Cell, true, false, false},
        {"then the controls", 200, 135, SizeRung::Cell, true, true, false},
        {"then up next", 200, 155, SizeRung::Cell, true, true, true},
        {"detail too wide: nothing under it", 140, 300, SizeRung::Cell, false, false, false},
    };
    for (const Row& row : rows) {
        INFO(row.label);
        const auto v = decide_print_status_widget_layout(printing(row.w, row.h));
        CHECK(v.rung == row.rung);
        CHECK(v.show_detail == row.detail);
        CHECK(v.show_controls == row.controls);
        CHECK(v.show_up_next == row.up_next);
    }

    // A Wide tile fits its printing rows to the 180 column beside the picture: the
    // buttons and up-next fit it, the captions (220) and temperatures (300) do not.
    auto in = printing(300, 300);
    in.big_tile = true;
    auto v = decide_print_status_widget_layout(in);
    REQUIRE(v.rung == SizeRung::Wide);
    CHECK(v.show_controls);
    CHECK_FALSE(v.controls_labelled);
    CHECK(v.show_up_next);
    CHECK_FALSE(v.show_temps);
    in.wide_column_w = 220;
    CHECK(decide_print_status_widget_layout(in).controls_labelled);
    // A column narrower than the icon buttons ends the rows under the lines.
    in.detail = {90, 20};
    in.wide_column_w = 99;
    v = decide_print_status_widget_layout(in);
    CHECK(v.show_detail);
    CHECK_FALSE(v.show_controls);
    CHECK_FALSE(v.show_up_next);
    // Idle keeps its rows at the card's width.
    auto idle_in = idle(300, 300);
    idle_in.detail = {90, 20};
    idle_in.wide_column_w = 99;
    v = decide_print_status_widget_layout(idle_in);
    REQUIRE(v.rung == SizeRung::Wide);
    CHECK(v.show_up_next);
}

TEST_CASE("print status tile: idle tips outrank the name, then last print, then greeting",
          "[print_status_widget][layout]") {
    // 100 high holds the name and the buttons (70), or the tip and the buttons
    // (95), not all three: the tip wins.
    auto v = decide_print_status_widget_layout(idle_tips(200, 100));
    CHECK(v.rung == SizeRung::Glance);
    CHECK(v.show_tip);
    // Without tips the same box keeps the name.
    CHECK(decide_print_status_widget_layout(idle(200, 100)).rung == SizeRung::Cell);
    // Too narrow for the widest tip title: the name stays and no tip shows.
    auto narrow = idle_tips(130, 100);
    narrow.tip.w = 150;
    v = decide_print_status_widget_layout(narrow);
    CHECK(v.rung == SizeRung::Cell);
    CHECK_FALSE(v.show_tip);

    // Name, buttons and tip (120), then the detail line (140).
    v = decide_print_status_widget_layout(idle_tips(200, 140));
    CHECK(v.rung == SizeRung::Cell);
    CHECK(v.show_tip);
    CHECK(v.show_detail);
    CHECK_FALSE(v.show_greeting);
    // Then the greeting, with the lifetime print time where the width holds both.
    v = decide_print_status_widget_layout(idle_tips(200, 160));
    CHECK(v.show_greeting);
    CHECK(v.greeting_full);
    v = decide_print_status_widget_layout(idle_tips(190, 160));
    CHECK(v.show_greeting);
    CHECK_FALSE(v.greeting_full);
}

TEST_CASE("print status tile: the shown parts never overrun the box",
          "[print_status_widget][layout]") {
    // Crampedness: whatever the size, the rows shown add up to no more than the
    // height, and none is wider than the box. Reports the first box that overruns.
    std::string first_overrun;
    int boxes = 0;
    for (int w = 60; w <= 600 && first_overrun.empty(); w += 7) {
        for (int h = 15; h <= 420 && first_overrun.empty(); h += 5) {
            for (const int kind : {0, 1, 2}) {
                const bool active = kind == 0;
                auto in = active ? printing(w, h) : kind == 1 ? idle(w, h) : idle_tips(w, h);
                in.big_tile = true;
                const auto v = decide_print_status_widget_layout(in);
                if (!v.fits)
                    continue;
                ++boxes;
                const bool over =
                    v.used_h > h || (v.show_detail && in.detail.w > w) ||
                    (v.show_temps && in.temps.w > w) || (v.show_up_next && in.up_next.w > w) ||
                    (v.show_tip && in.tip.w > w) || (v.show_greeting && in.greeting.w > w) ||
                    (v.greeting_full && in.greeting_full_w > w);
                if (over) {
                    first_overrun = std::to_string(w) + "x" + std::to_string(h) +
                                    (active      ? " printing"
                                     : kind == 1 ? " idle"
                                                 : " idle+tips");
                    break;
                }
            }
        }
    }
    CHECK(boxes > 1000);
    CHECK(first_overrun.empty());
}
