// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_filament_path_canvas.h"

#include "src/ui/filament/ui_filament_path_plan.h"

#include "../catch_amalgamated.hpp"

// Both margins are inclusive, and width is the x extent.
TEST_CASE("hub_box_hit: the box plus its margin, width across and height down",
          "[canvas][hit_test]") {
    const struct {
        const char* name;
        lv_point_t p;
        int32_t w, h, margin;
        bool hit;
    } rows[] = {
        {"center", {200, 90}, 100, 30, 4, true},
        {"on the x margin", {254, 90}, 100, 30, 4, true},
        {"on the y margin", {200, 109}, 100, 30, 4, true},
        {"past the x margin", {255, 90}, 100, 30, 4, false},
        {"past the y margin", {200, 110}, 100, 30, 4, false},
        {"wide short box, inside", {255, 98}, 120, 20, 0, true},
        {"wide short box, below", {255, 102}, 120, 20, 0, false},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        CHECK(helix::ui::hub_box_hit(row.p, 200, 90, row.w, row.h, row.margin) == row.hit);
    }
}

// A box recorded at render time follows the widget when it moves without a re-render (an
// overlay sliding in, a scrolled parent).
TEST_CASE("recorded box: hits where the widget now draws it, at finger size",
          "[canvas][hit_test]") {
    // Recorded while the panel was mid-slide at x=700; it has since settled at x=88.
    const lv_area_t selector = {792, 204, 1180, 232}; // center (986, 218)
    const lv_point_t rendered_at{700, 60};
    const lv_point_t now_at{88, 60};
    CHECK(helix::ui::recorded_box_hit({374, 218}, selector, rendered_at, now_at, 4));
    CHECK(helix::ui::recorded_box_hit({185, 218}, selector, rendered_at, now_at, 4));
    CHECK_FALSE(helix::ui::recorded_box_hit({986, 218}, selector, rendered_at, now_at, 4));
    CHECK_FALSE(helix::ui::recorded_box_hit({374, 240}, selector, rendered_at, now_at, 4));
    // An unmoved widget reads the box as recorded.
    CHECK(helix::ui::recorded_box_hit({1180, 232}, selector, now_at, now_at, 0));
    CHECK_FALSE(helix::ui::recorded_box_hit({1181, 218}, selector, now_at, now_at, 0));
    // A glyph drawn smaller than a finger still takes a finger-sized tap about its center.
    const lv_area_t meter = {100, 100, 110, 108};
    CHECK(helix::ui::recorded_box_hit({120, 104}, meter, {0, 0}, {0, 0}, 4, 32));
    CHECK_FALSE(helix::ui::recorded_box_hit({120, 104}, meter, {0, 0}, {0, 0}, 4));
    CHECK_FALSE(helix::ui::recorded_box_hit({123, 104}, meter, {0, 0}, {0, 0}, 4, 32));
}
