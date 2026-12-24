// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// The dashes a leader draws along its legs, including the diagonal leg LVGL
// does not dash itself.

#include "ui_leader_line.h"

#include "../lvgl_test_fixture.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "lvgl/lvgl.h"

#include <cmath>

#include "../catch_amalgamated.hpp"

using helix::ui::leader_dashes;
using helix::ui::LeaderPoint;

TEST_CASE("a rounding remainder at a dash's end does not stall the walk", "[leader_line]") {
    // An ordinary 45-degree leader whose float phase lands a hair short of the
    // dash's end, where t + remainder rounds back to t.
    const LeaderPoint pts[] = {{22, 258}, {74.3258972f, 310.325897f}, {246.325897f, 310.325897f}};
    const auto d = leader_dashes(pts, 3, 2, 3);
    // About 246px of leader at a 5px period.
    CHECK(d.size() >= 45);
    CHECK(d.size() <= 52);
    CHECK(d.back().b.x == Catch::Approx(246.325897f).margin(2));
}

TEST_CASE("coordinates too large or infinite still give a bounded result", "[leader_line]") {
    // Far enough out that a 2px step does not change a float at all.
    const LeaderPoint huge[] = {{0, 0}, {6e7f, 0}};
    CHECK(leader_dashes(huge, 2, 2, 3).size() <= helix::ui::kMaxLeaderDashSteps);
    const LeaderPoint inf[] = {{0, 0}, {INFINITY, 0}};
    CHECK(leader_dashes(inf, 2, 2, 3).empty());
}

TEST_CASE_METHOD(LVGLTestFixture, "a leader_line draws its diagonal leg dashed", "[leader_line]") {
    helix::ui::register_leader_line_widget();
    lv_obj_t* box = lv_obj_create(test_screen());
    lv_obj_remove_style_all(box);
    lv_obj_set_size(box, 60, 60);
    auto* line = static_cast<lv_obj_t*>(lv_xml_create(box, "leader_line", nullptr));
    REQUIRE(line != nullptr);
    static const lv_point_precise_t pts[] = {{2, 2}, {52, 52}};
    lv_line_set_points(line, pts, 2);
    lv_obj_set_style_line_width(line, 2, LV_PART_MAIN);
    lv_obj_set_style_line_color(line, lv_color_black(), LV_PART_MAIN);
    lv_obj_set_style_line_opa(line, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_line_dash_width(line, 4, LV_PART_MAIN);
    lv_obj_set_style_line_dash_gap(line, 6, LV_PART_MAIN);
    lv_obj_update_layout(box);

    lv_draw_buf_t* snap = lv_snapshot_take(box, LV_COLOR_FORMAT_ARGB8888);
    REQUIRE(snap != nullptr);
    int inked = 0;
    int clear = 0;
    for (uint32_t i = 4; i < 50; ++i) {
        const uint8_t alpha = snap->data[i * snap->header.stride + i * 4 + 3];
        if (alpha > 200)
            ++inked;
        else if (alpha < 50)
            ++clear;
    }
    lv_draw_buf_destroy(snap);
    lv_obj_delete(box);

    // LVGL itself would draw the diagonal solid.
    CHECK(inked > 0);
    CHECK(clear > 0);
}
