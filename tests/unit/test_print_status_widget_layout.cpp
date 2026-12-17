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

TEST_CASE("print status tile: printing, the rows arrive in priority order",
          "[print_status_widget][layout]") {
    // Glance: the progress line alone, nothing under it.
    auto v = decide_print_status_widget_layout(printing(100, 200));
    CHECK(v.rung == SizeRung::Glance);
    CHECK_FALSE(v.show_detail);
    CHECK_FALSE(v.show_controls);
    CHECK_FALSE(v.show_up_next);

    // A Cell with room for the detail line only.
    v = decide_print_status_widget_layout(printing(200, 90));
    CHECK(v.rung == SizeRung::Cell);
    CHECK(v.show_detail);
    CHECK_FALSE(v.show_controls);
    CHECK_FALSE(v.show_up_next);

    // Then the controls, then the up-next row.
    v = decide_print_status_widget_layout(printing(200, 135));
    CHECK(v.show_controls);
    CHECK_FALSE(v.show_up_next);
    v = decide_print_status_widget_layout(printing(200, 155));
    CHECK(v.show_controls);
    CHECK(v.show_up_next);
}

TEST_CASE("print status tile: a lower row never shows while a higher one is missing",
          "[print_status_widget][layout]") {
    // Room for the short up-next row but not for the controls above it.
    auto in = printing(200, 110);
    const auto v = decide_print_status_widget_layout(in);
    CHECK(v.show_detail);
    CHECK_FALSE(v.show_controls);
    CHECK_FALSE(v.show_up_next);

    // The same for the controls behind a detail line that is too wide to draw.
    in = printing(140, 300);
    const auto narrow = decide_print_status_widget_layout(in);
    CHECK(narrow.rung == SizeRung::Cell);
    CHECK_FALSE(narrow.show_detail);
    CHECK_FALSE(narrow.show_controls);
}

TEST_CASE("print status tile: the buttons lose their captions where both do not fit",
          "[print_status_widget][layout]") {
    CHECK_FALSE(decide_print_status_widget_layout(printing(219, 300)).controls_labelled);
    CHECK(decide_print_status_widget_layout(printing(219, 300)).show_controls);
    CHECK(decide_print_status_widget_layout(printing(220, 300)).controls_labelled);
    // Idle, the buttons are always shown and follow the same rule.
    CHECK(decide_print_status_widget_layout(idle(100, 45)).show_controls);
    CHECK_FALSE(decide_print_status_widget_layout(idle(100, 45)).controls_labelled);
    CHECK(decide_print_status_widget_layout(idle(220, 45)).controls_labelled);
}

TEST_CASE("print status tile: temperatures need the big tile, printing, and the room",
          "[print_status_widget][layout]") {
    // A Cell, so the row has the card's width.
    auto in = printing(400, 300);
    in.needs.wide = rung_box(1000, 70);
    in.big_tile = false;
    CHECK_FALSE(decide_print_status_widget_layout(in).show_temps);

    in.big_tile = true;
    CHECK(decide_print_status_widget_layout(in).show_temps);

    // One pixel short of the row.
    in.content_h = 70 + 20 + 45 + 20 + 24;
    CHECK_FALSE(decide_print_status_widget_layout(in).show_temps);
    in.content_h += 1;
    CHECK(decide_print_status_widget_layout(in).show_temps);

    // Narrower than the row.
    in.content_w = 299;
    CHECK_FALSE(decide_print_status_widget_layout(in).show_temps);

    // Idle never shows them.
    auto idle_in = idle(400, 300);
    idle_in.big_tile = true;
    CHECK_FALSE(decide_print_status_widget_layout(idle_in).show_temps);
}

TEST_CASE("print status tile: without a queued job the temperatures still get their turn",
          "[print_status_widget][layout]") {
    auto in = printing(400, 70 + 20 + 45 + 25);
    in.needs.wide = rung_box(1000, 70);
    in.big_tile = true;
    in.has_up_next = false;
    const auto v = decide_print_status_widget_layout(in);
    CHECK_FALSE(v.show_up_next);
    CHECK(v.show_temps);
}

TEST_CASE("print status tile: the picture", "[print_status_widget][layout]") {
    // Wide draws it beside the column.
    CHECK(decide_print_status_widget_layout(printing(260, 70)).show_thumb);
    // A Cell draws it above only with thumb_min_h left over after the rows.
    auto in = printing(200, 155 + 39);
    CHECK_FALSE(decide_print_status_widget_layout(in).show_thumb);
    in.content_h += 1;
    CHECK(decide_print_status_widget_layout(in).show_thumb);
    // Glance never.
    CHECK_FALSE(decide_print_status_widget_layout(printing(100, 400)).show_thumb);
}

TEST_CASE("print status tile: a Wide tile fits the detail line to its text column",
          "[print_status_widget][layout]") {
    // 300 wide holds the 150-wide line, but a Wide tile's column is 180 of it.
    auto in = printing(300, 200);
    in.needs.wide = rung_box(260, 70);
    REQUIRE(decide_print_status_widget_layout(in).rung == SizeRung::Wide);
    CHECK(decide_print_status_widget_layout(in).show_detail);
    in.wide_column_w = 149;
    CHECK_FALSE(decide_print_status_widget_layout(in).show_detail);
    // A Cell's column is the whole width.
    in.needs.wide = rung_box(400, 70);
    REQUIRE(decide_print_status_widget_layout(in).rung == SizeRung::Cell);
    CHECK(decide_print_status_widget_layout(in).show_detail);
}

TEST_CASE("print status tile: a Wide tile fits its printing rows to the text column",
          "[print_status_widget][layout]") {
    // 300 wide, a 180 column beside the picture: the buttons and up-next fit it,
    // the captions (220) and the temperatures (300) do not.
    auto in = printing(300, 300);
    in.big_tile = true;
    REQUIRE(decide_print_status_widget_layout(in).rung == SizeRung::Wide);
    auto v = decide_print_status_widget_layout(in);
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
    REQUIRE(decide_print_status_widget_layout(idle_in).rung == SizeRung::Wide);
    CHECK(decide_print_status_widget_layout(idle_in).show_up_next);
}

TEST_CASE("print status tile: idle shows the detail line where it fits",
          "[print_status_widget][layout]") {
    CHECK_FALSE(decide_print_status_widget_layout(idle(200, 70)).show_detail);
    CHECK(decide_print_status_widget_layout(idle(200, 90)).show_detail);
    CHECK(decide_print_status_widget_layout(idle(200, 110)).show_up_next);
}

TEST_CASE("print status tile: idle tips outrank the print's name",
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
}

TEST_CASE("print status tile: idle tips, then the last print, then the greeting",
          "[print_status_widget][layout]") {
    // Name, buttons and tip (120), then the detail line (140).
    auto v = decide_print_status_widget_layout(idle_tips(200, 140));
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

TEST_CASE("print status tile: the tip takes the height a Cell gave the picture",
          "[print_status_widget][layout]") {
    // Every row (180) leaves 60, short of a picture as big as Wide's side one (80).
    const auto v = decide_print_status_widget_layout(idle_tips(200, 240));
    CHECK(v.show_tip);
    CHECK_FALSE(v.show_thumb);
    CHECK_FALSE(v.tall);
    CHECK(v.tip_h == 50 + 60);
    CHECK(v.used_h == 240);
    // Without tips that height is the picture's.
    CHECK(decide_print_status_widget_layout(idle(200, 240)).show_thumb);
}

TEST_CASE("print status tile: a tall idle tile puts the picture on top and keeps the tip's height",
          "[print_status_widget][layout]") {
    // Every row (180) leaves 80: a picture as big as Wide's side one.
    auto v = decide_print_status_widget_layout(idle_tips(200, 260));
    CHECK(v.tall);
    CHECK(v.rung == SizeRung::Cell);
    CHECK(v.show_thumb);
    CHECK(v.tip_h == 50);
    CHECK(v.used_h == 260);
    // A Wide tile stacks too once its spare height outgrows the side picture
    // (400 - 400 * 6 / 10 = 160).
    v = decide_print_status_widget_layout(idle_tips(400, 339));
    CHECK(v.rung == SizeRung::Wide);
    CHECK_FALSE(v.tall);
    v = decide_print_status_widget_layout(idle_tips(400, 340));
    CHECK(v.rung == SizeRung::Cell);
    CHECK(v.tall);
    CHECK(v.show_detail);
    CHECK(v.show_greeting);
    CHECK(v.show_up_next);
    // Printing never stacks for the tip.
    auto printing_tall = idle_tips(400, 400);
    printing_tall.active = true;
    CHECK_FALSE(decide_print_status_widget_layout(printing_tall).tall);
}

TEST_CASE("print status tile: printing shows no tip", "[print_status_widget][layout]") {
    auto in = printing(200, 300);
    in.tips = true;
    in.tip = {110, 50};
    in.greeting = {80, 20};
    const auto v = decide_print_status_widget_layout(in);
    CHECK_FALSE(v.show_tip);
    CHECK_FALSE(v.show_greeting);
}

TEST_CASE("print status tile: a box that holds no rung does not fit",
          "[print_status_widget][layout]") {
    CHECK_FALSE(decide_print_status_widget_layout(printing(89, 200)).fits);
    CHECK(decide_print_status_widget_layout(printing(90, 20)).fits);
    CHECK_FALSE(decide_print_status_widget_layout(idle(100, 44)).fits);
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

TEST_CASE("print status tile: the big-tile span floor", "[print_status_widget][layout]") {
    constexpr int kTracks = 2;
    CHECK(print_status_is_big_tile(10, 4, kTracks));
    CHECK(print_status_is_big_tile(4, 10, kTracks));
    CHECK(print_status_is_big_tile(12, 6, kTracks));
    CHECK_FALSE(print_status_is_big_tile(9, 6, kTracks));
    CHECK_FALSE(print_status_is_big_tile(10, 3, kTracks));
    CHECK_FALSE(print_status_is_big_tile(8, 8, kTracks));
}
