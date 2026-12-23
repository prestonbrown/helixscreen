// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// The filament lane tray on Print Status: the gate that decides whether a
// printer has one, and where each layout puts it.

#include "ui_ams_lane_spool.h"
#include "ui_ams_mini_status.h"

#include "../lvgl_ui_test_fixture.h"
#include "ams_state.h"
#include "core/update_queue.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "print_status_tile_layout.h"
#include "target_tool.h"

#include <set>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix;

TEST_CASE("side by side tiles never show the lane tray", "[print_status_tray]") {
    // Landscape 800x480, a landscape box with height to spare for a tray,
    // and a short portrait panel.
    for (const auto& [w, h] : {std::pair{760, 414}, {976, 520}, {288, 400}}) {
        const auto l = decide_print_status_tile_layout(w, h, 12, 48, 96, true);
        REQUIRE(l.arrangement == PrintStatusArrangement::SideBySide);
        CHECK(l.lane_tray == PrintStatusLaneTray::None);
        CHECK(l.lane_tray_h == 0);
    }
}

namespace {

/// The laid-out lane spools of a 4-lane tray in a `w` x `h` box.
std::vector<lv_obj_t*> tray_spools(lv_obj_t* screen, int32_t w, int32_t h, bool fill) {
    using helix::ui::AmsMiniFill;
    lv_obj_t* host = lv_obj_create(screen);
    lv_obj_set_size(host, w, h);
    lv_obj_set_style_pad_all(host, 0, LV_PART_MAIN);
    lv_obj_set_style_border_width(host, 0, LV_PART_MAIN);
    lv_obj_t* tray = ui_ams_mini_status_create(host, h);
    REQUIRE(tray != nullptr);
    lv_obj_set_size(tray, lv_pct(100), lv_pct(100));
    ui::UpdateQueue::instance().drain();
    lv_obj_update_layout(host);
    helix::ui::ams_mini_status_set_fill(tray, fill ? AmsMiniFill::On : AmsMiniFill::Off);
    ui_ams_mini_status_set_slot_count(tray, 4);
    for (int i = 0; i < 4; ++i) {
        ui_ams_mini_status_set_slot_label(tray, i, "PLA", 50);
    }
    ui_ams_mini_status_set_width(tray, w);
    ui::UpdateQueue::instance().drain();
    lv_obj_update_layout(host);
    ui_ams_mini_status_refresh(tray);
    lv_obj_update_layout(host);
    std::vector<lv_obj_t*> spools;
    for (int i = 0; i < 4; ++i) {
        lv_obj_t* cell = lv_obj_find_by_name(tray, ("spool_cell_" + std::to_string(i)).c_str());
        if (lv_obj_t* spool = cell ? lv_obj_find_by_name(cell, "lane_spool") : nullptr) {
            spools.push_back(spool);
        }
    }
    return spools;
}

std::set<int32_t> rows_of(const std::vector<lv_obj_t*>& spools) {
    std::set<int32_t> ys;
    for (lv_obj_t* s : spools) {
        lv_area_t a;
        lv_obj_get_coords(s, &a);
        ys.insert(a.y1);
    }
    return ys;
}

} // namespace

TEST_CASE_METHOD(LVGLUITestFixture,
                 "a fill tray sizes its spools from its height; the home tray keeps one row",
                 "[print_status_tray][ams_mini]") {
    ui_ams_mini_status_init();
    // The ultrawide column at 1920x480.
    const auto home = tray_spools(test_screen(), 360, 388, false);
    const auto fill = tray_spools(test_screen(), 360, 388, true);
    REQUIRE(home.size() == 4);
    REQUIRE(fill.size() == 4);

    // The home tray: one row, spools at its cap however tall the box.
    CHECK(rows_of(home).size() == 1);
    for (lv_obj_t* s : home) {
        CHECK(lv_obj_get_height(s) <= 56 + ui::kAmsLaneSpoolBadgeMarginPx);
    }
    // A fill tray wraps into two rows of larger spools.
    CHECK(rows_of(fill).size() == 2);
    CHECK(lv_obj_get_height(fill[0]) > lv_obj_get_height(home[0]) + 32);
    // Its lane badges stay at the home tray's size rather than covering the spool.
    lv_obj_t* home_badge = lv_obj_find_by_name(lv_obj_get_parent(home[0]), "spool_badge_0");
    lv_obj_t* fill_badge = lv_obj_find_by_name(lv_obj_get_parent(fill[0]), "spool_badge_0");
    REQUIRE((home_badge && fill_badge));
    CHECK(lv_obj_get_width(fill_badge) == lv_obj_get_width(home_badge));
}
