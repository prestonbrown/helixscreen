// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../lvgl_test_fixture.h"
#include "board_identity.h"
#include "filament_tube_stroker.h"
#include "memory_utils.h"
#include "test_helpers/scoped_board.h"
#include "theme_manager.h"

#include "../catch_amalgamated.hpp"

using namespace helix::ui;

namespace {

const lv_color_t kBg = lv_color_hex(0x000000);
const lv_color_t kWall = lv_color_hex(0x2196F3);
const lv_color_t kBore = lv_color_hex(0xFF0000);
const lv_color_t IDLE = lv_color_hex(0x808080);

LaneStyle style(bool halo, int32_t gauge = 5) {
    return {kWall, kBore, kBg, gauge, halo};
}

bool same(lv_color_t a, lv_color_t b) {
    return lv_color_eq(a, b);
}

} // namespace

TEST_CASE("reduced effects follow the board row or low memory", "[filament-path][stroker]") {
    using helix::board::Board;
    using helix::board::info;
    using helix::ui::reduced_effects_for;
    CHECK(reduced_effects_for(info(Board::K2), false));
    CHECK(reduced_effects_for(info(Board::K1), true));
    CHECK_FALSE(reduced_effects_for(info(Board::K1), false));
    CHECK_FALSE(reduced_effects_for(info(Board::Generic), false));

    // The live answer follows a board override, not the first board seen.
    {
        helix::test::ScopedBoard board(Board::K2);
        CHECK(helix::ui::reduced_effects());
    }
    helix::test::ScopedBoard board(Board::Generic);
    CHECK(helix::ui::reduced_effects() == helix::get_system_memory_info().is_constrained_device());
}

TEST_CASE("lane_style maps load and route state to walls, bore and halo",
          "[filament-path][stroker]") {
    const lv_color_t fill = kBore;
    const lv_color_t accent = kWall;

    SECTION("empty idle lane: idle walls, background bore, no halo") {
        LaneStyle st = lane_style(false, false, fill, IDLE, accent, kBg, 5);
        CHECK(same(st.wall, IDLE));
        CHECK(same(st.bore, kBg));
        CHECK(same(st.bg, kBg));
        CHECK(st.width == 5);
        CHECK_FALSE(st.halo);
    }
    SECTION("loaded lane off the route: idle walls, filament bore") {
        LaneStyle st = lane_style(true, false, fill, IDLE, accent, kBg, 5);
        CHECK(same(st.wall, IDLE));
        CHECK(same(st.bore, fill));
        CHECK_FALSE(st.halo);
    }
    SECTION("loaded lane on the active route: accent walls, filament bore, halo") {
        LaneStyle st = lane_style(true, true, fill, IDLE, accent, kBg, 5);
        CHECK(same(st.wall, accent));
        CHECK(same(st.bore, fill));
        CHECK(st.halo);
    }
    SECTION("active but empty reads as idle") {
        LaneStyle st = lane_style(false, true, fill, IDLE, accent, kBg, 5);
        CHECK(same(st.wall, IDLE));
        CHECK(same(st.bore, kBg));
        CHECK_FALSE(st.halo);
    }
}

TEST_CASE("A lane paints halo, then wall, then bore", "[filament-path][stroker]") {
    TubePass out[4];
    REQUIRE(lane_passes(style(true), out, false) == 4);
    CHECK(out[0].width == 11);
    CHECK(out[1].width == 8);
    CHECK(same(out[2].color, kWall));
    CHECK(out[2].width == 5);
    CHECK(same(out[3].color, kBore));
    CHECK(out[3].width == 3);

    REQUIRE(lane_passes(style(true), out, true) == 2);
    CHECK(same(out[0].color, kWall));
    CHECK(same(out[1].color, kBore));
}
