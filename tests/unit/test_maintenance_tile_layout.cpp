// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "src/ui/panel_widgets/maintenance_tile_layout.h"

#include "../catch_amalgamated.hpp"

using namespace helix;

namespace {

MaintenanceTileLayoutInput input(int w, int h) {
    MaintenanceTileLayoutInput in;
    in.content_w = w;
    in.content_h = h;
    in.needs.glance = rung_box(40, 40);
    in.needs.strip = rung_box(90, 16);
    in.needs.column = rung_box(40, 58);
    in.needs.cell = rung_box(56, 76);
    in.needs.wide = rung_box(170, 60);
    in.needs.full = rung_box(200, 180);
    in.caption_h = 18;
    in.list_w = 110;
    in.total_line_w = 120;
    in.total_line_h = 16;
    return in;
}

} // namespace

TEST_CASE("maintenance tile: each rung at its box, the next one down a pixel short",
          "[maintenance][layout]") {
    struct Row {
        int w, h;
        SizeRung rung;
    };
    const Row rows[] = {
        {40, 40, SizeRung::Glance}, {39, 40, SizeRung::Glance}, {90, 16, SizeRung::Strip},
        {40, 58, SizeRung::Column}, {56, 76, SizeRung::Cell},   {55, 76, SizeRung::Column},
        {170, 76, SizeRung::Wide},  {169, 76, SizeRung::Cell},  {200, 180, SizeRung::Full},
        {200, 179, SizeRung::Wide},
    };
    for (const Row& r : rows) {
        INFO(r.w << "x" << r.h);
        CHECK(decide_maintenance_tile_layout(input(r.w, r.h)).rung == r.rung);
    }
}

TEST_CASE("maintenance tile: the total line at Full only, and the ranked rows that fit",
          "[maintenance][layout]") {
    struct Row {
        const char* name;
        int w, h;
        int total_line_w;
        int full_need_h;
        bool total;
        int rows;
    };
    const Row rows[] = {
        {"total line fits", 200, 196, 120, 180, true, 4},
        {"a pixel too short for it", 200, 195, 120, 180, false, 4},
        {"a pixel too narrow for it", 200, 196, 201, 180, false, 4},
        {"not at Wide", 400, 179, 120, 180, false, 4},
        {"Wide", 220, 97, 120, 180, false, 4},
        {"Wide, shorter", 220, 76, 120, 180, false, 3},
        // Above the 3-row budget the fourth row needs its own room.
        {"Full, short of a fourth row", 200, 150, 120, 100, true, 3},
        {"never more than the slots", 200, 900, 120, 100, true, maintenance::kTileRows},
        {"a rung without rows", 50, 44, 120, 180, false, 0},
    };
    for (const Row& r : rows) {
        INFO(r.name);
        MaintenanceTileLayoutInput in = input(r.w, r.h);
        in.total_line_w = r.total_line_w;
        in.needs.full.h = r.full_need_h;
        in.list_row_h = 20;
        in.full_row_h = 30;
        in.row_gap = 4;
        in.full_title_h = 20;
        const auto layout = decide_maintenance_tile_layout(in);
        CHECK(layout.show_total == r.total);
        CHECK(layout.rows == r.rows);
    }
}
