// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_widget_size_toolhead.cpp
 * @brief The toolhead widget draws what its ladder promises at each rung: which parts
 * carry HIDDEN, which text they show, where the plate puts the crosshair, and what Home
 * All and a tile tap do.
 *
 * Boxes are the pixel budgets measured on a live grid (55x54, 114x54, 55x113, 114x113 at
 * medium; 51x53 / 51x112 / 108x53 at large). The decision is toolhead_layout.h's; these
 * tests pin its wiring to the real fonts and XML.
 *
 * Run with: ./build/bin/helix-tests "[widget_size][toolhead]"
 */

#include "ui_panel_motion.h"

#include "../test_helpers/printer_state_test_access.h"
#include "../test_helpers/toolhead_widget_fixtures.h"
#include "printer_capabilities_state.h"
#include "printer_discovery.h"
#include "printer_network_state.h"
#include "src/ui/panel_widgets/toolhead_widget.h"

#include "../catch_amalgamated.hpp"

TEST_CASE_METHOD(ToolheadFixture, "toolhead: medium-tier budgets land on their rung",
                 "[widget_size][toolhead]") {
    PanelWidgetHarness<ToolheadWidget> h(test_screen(), "toolhead", state());
    const auto& boxes = test::kMediumLadder;
    for (const auto& b : boxes) {
        INFO(b.w << "x" << b.h);
        h.resize(1, 1, b.w, b.h);
        CHECK(rung_subject() == static_cast<int>(b.rung));
    }
}

TEST_CASE_METHOD(ToolheadFixture, "toolhead: large-tier half cells land on their rung",
                 "[widget_size][toolhead]") {
    helix::test::ScopedBreakpoint bp(UiBreakpoint::Large);
    PanelWidgetHarness<ToolheadWidget> h(test_screen(), "toolhead", state());
    const Box boxes[] = {
        {51, 53, SizeRung::Glance},
        {108, 53, SizeRung::Strip},
        {51, 112, SizeRung::Column},
    };
    for (const auto& b : boxes) {
        INFO(b.w << "x" << b.h);
        h.resize(1, 1, b.w, b.h);
        CHECK(rung_subject() == static_cast<int>(b.rung));
    }
}

TEST_CASE_METHOD(ToolheadFixture, "toolhead: each rung shows exactly its parts",
                 "[widget_size][toolhead]") {
    set_homed("xyz");
    PanelWidgetHarness<ToolheadWidget> h(test_screen(), "toolhead", state());

    h.resize(1, 1, 55, 54);
    CHECK(shown(part(h, "toolhead_letters")));
    CHECK_FALSE(shown(part(h, "toolhead_zonly")));
    CHECK_FALSE(shown(part(h, "toolhead_rows")));
    CHECK_FALSE(shown(part(h, "toolhead_map")));

    h.resize(1, 1, 55, 113);
    CHECK_FALSE(shown(part(h, "toolhead_letters")));
    CHECK(shown(part(h, "toolhead_rows")));
    CHECK_FALSE(shown(part(h, "toolhead_row_x_dot")));
    CHECK_FALSE(shown(part(h, "toolhead_map")));

    h.resize(1, 1, 114, 113);
    CHECK(shown(part(h, "toolhead_rows")));
    CHECK(shown(part(h, "toolhead_row_x_dot")));
    CHECK(shown(part(h, "toolhead_row_z_dot")));
    CHECK_FALSE(shown(part(h, "toolhead_map")));

    h.resize(1, 1, kWide.w, kWide.h);
    CHECK_FALSE(shown(part(h, "toolhead_rows")));
    CHECK(shown(part(h, "toolhead_plate")));
    CHECK(shown(part(h, "toolhead_values")));
    CHECK_FALSE(shown(part(h, "toolhead_footer_home")));
    CHECK_FALSE(shown(part(h, "toolhead_footer_status")));

    h.resize(1, 1, kFull.w, kFull.h);
    CHECK(shown(part(h, "toolhead_plate")));
    CHECK(shown(part(h, "toolhead_values")));
    // Homed and idle: nothing to add under the values.
    CHECK_FALSE(shown(part(h, "toolhead_footer_home")));
    CHECK_FALSE(shown(part(h, "toolhead_footer_status")));
}

TEST_CASE_METHOD(ToolheadFixture,
                 "toolhead: Glance and Strip swap the letters for Z while printing",
                 "[widget_size][toolhead]") {
    set_homed("xyz");
    set_position(10000, 10000, 1234);
    PanelWidgetHarness<ToolheadWidget> h(test_screen(), "toolhead", state());

    for (const auto& b : {kGlance, kStrip}) {
        INFO(b.w << "x" << b.h);
        h.resize(1, 1, b.w, b.h);
        CHECK(shown(part(h, "toolhead_letters")));
        CHECK_FALSE(shown(part(h, "toolhead_zonly")));

        set_print_active(true);
        CHECK_FALSE(shown(part(h, "toolhead_letters")));
        CHECK(shown(part(h, "toolhead_zonly")));
        settle();
        CHECK(subject_text("toolhead_z_text") == "12.34");

        set_print_active(false);
    }
}

TEST_CASE_METHOD(ToolheadFixture,
                 "toolhead: an unhomed axis reads a dash, a homed one its position",
                 "[widget_size][toolhead]") {
    set_position(12750, -1000, 2000);
    PanelWidgetHarness<ToolheadWidget> h(test_screen(), "toolhead", state());
    h.resize(1, 1, 114, 113);
    settle();
    CHECK(subject_text("toolhead_x_text") == "--");
    CHECK(subject_text("toolhead_y_text") == "--");
    CHECK(subject_text("toolhead_z_text") == "--");
    CHECK(subject_int("toolhead_homed_x") == 0);

    set_homed("xy");
    settle();
    CHECK(subject_text("toolhead_x_text") == "127.5");
    CHECK(subject_text("toolhead_y_text") == "-10.0");
    CHECK(subject_text("toolhead_z_text") == "--");
    CHECK(subject_int("toolhead_homed_x") == 1);
    CHECK(subject_int("toolhead_homed_y") == 1);
    CHECK(subject_int("toolhead_homed_z") == 0);

    set_homed("xyz");
    settle();
    CHECK(subject_text("toolhead_z_text") == "20.00");
}

TEST_CASE_METHOD(ToolheadFixture, "toolhead: the live position leads only while the toolhead moves",
                 "[widget_size][toolhead]") {
    set_homed("xyz");
    set_position(10000, 10000, 1000);
    set_live_position(10500, 10500, 1500);
    PanelWidgetHarness<ToolheadWidget> h(test_screen(), "toolhead", state());
    h.resize(1, 1, 114, 113);
    settle();
    CHECK(subject_text("toolhead_x_text") == "100.0");

    set_velocity(80);
    settle();
    CHECK(subject_text("toolhead_x_text") == "105.0");
    CHECK(subject_text("toolhead_z_text") == "15.00");

    set_velocity(0);
    settle();
    CHECK(subject_text("toolhead_x_text") == "100.0");
}

TEST_CASE_METHOD(ToolheadFixture, "toolhead: position updates are coalesced to the refresh period",
                 "[widget_size][toolhead]") {
    set_homed("xyz");
    set_position(10000, 10000, 1000);
    PanelWidgetHarness<ToolheadWidget> h(test_screen(), "toolhead", state());
    h.resize(1, 1, 114, 113);
    settle();
    REQUIRE(subject_text("toolhead_x_text") == "100.0");

    for (int x = 10100; x <= 10500; x += 100) {
        set_position(x, 10000, 1000);
        process_lvgl(10);
        drain();
    }
    // Still inside the period the first update armed: nothing republished yet.
    CHECK(subject_text("toolhead_x_text") == "100.0");
    settle();
    CHECK(subject_text("toolhead_x_text") == "105.0");
}

TEST_CASE_METHOD(ToolheadFixture, "toolhead: a rung that shows no positions does no work per tick",
                 "[widget_size][toolhead]") {
    set_homed("xyz");
    PanelWidgetHarness<ToolheadWidget> h(test_screen(), "toolhead", state());
    h.resize(1, 1, 55, 54);
    settle();
    const std::string before = subject_text("toolhead_x_text");
    set_position(12345, 12345, 1234);
    settle();
    CHECK(subject_text("toolhead_x_text") == before);
    CHECK_FALSE(h.widget().plate_geometry().has_value());
}

TEST_CASE_METHOD(ToolheadFixture, "toolhead: homed letters go green, unhomed red",
                 "[widget_size][toolhead]") {
    PanelWidgetHarness<ToolheadWidget> h(test_screen(), "toolhead", state());
    h.resize(1, 1, 55, 54);
    const lv_color_t ok = theme_manager_get_color("success");
    const lv_color_t bad = theme_manager_get_color("danger");
    const auto color = [&](const char* name) {
        return lv_obj_get_style_text_color(part(h, name), LV_PART_MAIN);
    };

    CHECK(lv_color_eq(color("toolhead_letter_x"), bad));
    set_homed("xy");
    CHECK(lv_color_eq(color("toolhead_letter_x"), ok));
    CHECK(lv_color_eq(color("toolhead_letter_y"), ok));
    CHECK(lv_color_eq(color("toolhead_letter_z"), bad));
}

TEST_CASE_METHOD(ToolheadFixture, "toolhead: content sits vertically centred at the small rungs",
                 "[widget_size][toolhead]") {
    set_homed("xyz");
    PanelWidgetHarness<ToolheadWidget> h(test_screen(), "toolhead", state());
    struct Case {
        Box box;
        const char* section;
    };
    const Case cases[] = {{kGlance, "toolhead_letters"},
                          {kStrip, "toolhead_letters"},
                          {kColumn, "toolhead_rows"},
                          {kCell, "toolhead_rows"}};
    for (const auto& c : cases) {
        INFO(c.box.w << "x" << c.box.h << " " << c.section);
        h.resize(1, 1, c.box.w, c.box.h);
        lv_obj_t* section = part(h, c.section);
        lv_area_t box;
        lv_area_t content;
        lv_obj_get_coords(h.root(), &box);
        lv_obj_get_coords(section, &content);
        const int above = content.y1 - box.y1;
        const int below = box.y2 - content.y2;
        CHECK(std::abs(above - below) <= 2);
    }
}

TEST_CASE_METHOD(ToolheadFixture, "toolhead: Home All shows at Full, idle, unhomed, and sends G28",
                 "[widget_size][toolhead][actions]") {
    PanelWidgetHarness<ToolheadWidget> h(test_screen(), "toolhead", state());
    h.resize(1, 1, kFull.w, kFull.h);
    CHECK(shown(part(h, "toolhead_footer_home")));
    CHECK(shown(part(h, "toolhead_home_all")));
    CHECK(subject_int("toolhead_show_home") == 1);

    tap(part(h, "toolhead_home_all"));
    CHECK(last_sent() == "G28");
}

TEST_CASE_METHOD(ToolheadFixture, "toolhead: Home All is gone once homed and while printing",
                 "[widget_size][toolhead][actions]") {
    PanelWidgetHarness<ToolheadWidget> h(test_screen(), "toolhead", state());
    h.resize(1, 1, kFull.w, kFull.h);
    REQUIRE(shown(part(h, "toolhead_home_all")));

    set_homed("xyz");
    CHECK_FALSE(shown(part(h, "toolhead_footer_home")));
    h.widget().home_all();
    CHECK(last_sent() == "M117 sentinel");

    set_homed("xy");
    REQUIRE(shown(part(h, "toolhead_home_all")));
    set_print_active(true);
    CHECK_FALSE(shown(part(h, "toolhead_footer_home")));
    h.widget().home_all();
    CHECK(last_sent() == "M117 sentinel");
}

TEST_CASE_METHOD(ToolheadFixture, "toolhead: below Full there is no Home All to tap",
                 "[widget_size][toolhead][actions]") {
    PanelWidgetHarness<ToolheadWidget> h(test_screen(), "toolhead", state());
    h.resize(1, 1, kWide.w, kWide.h);
    CHECK_FALSE(shown(part(h, "toolhead_footer_home")));
    h.widget().home_all();
    CHECK(last_sent() == "M117 sentinel");
}

TEST_CASE_METHOD(ToolheadFixture, "toolhead: printing at Full shows the tool and the live speed",
                 "[widget_size][toolhead]") {
    set_homed("xyz");
    set_print_active(true);
    set_velocity(120);
    PanelWidgetHarness<ToolheadWidget> h(test_screen(), "toolhead", state());
    h.resize(1, 1, kFull.w, kFull.h);
    settle();
    CHECK(shown(part(h, "toolhead_footer_status")));
    CHECK_FALSE(shown(part(h, "toolhead_footer_home")));
    CHECK(subject_text("toolhead_speed_text") == "120 mm/s");
    // A single-tool printer has no tool to name.
    CHECK(subject_text("toolhead_tool_text").empty());

    set_velocity(95);
    settle();
    CHECK(subject_text("toolhead_speed_text") == "95 mm/s");
}

TEST_CASE_METHOD(ToolheadFixture, "toolhead: a tool changer names its active tool at Full",
                 "[widget_size][toolhead]") {
    PrinterDiscovery hw;
    hw.parse_objects(json::array(
        {"gcode_move", "toolhead", "extruder", "extruder1", "toolchanger", "tool T0", "tool T1"}));
    state().set_hardware(hw);
    ToolState::instance().init_tools(hw);
    ToolState::instance().update_from_status({{"toolchanger", {{"tool_number", 0}}}});
    drain();
    set_homed("xyz");
    set_print_active(true);
    PanelWidgetHarness<ToolheadWidget> h(test_screen(), "toolhead", state());
    h.resize(1, 1, kFull.w, kFull.h);
    settle();
    CHECK_FALSE(subject_text("toolhead_tool_text").empty());
}

TEST_CASE_METHOD(ToolheadFixture, "toolhead: a lane rig names the head, not the mounted lane",
                 "[widget_size][toolhead][head-identity]") {
    // LB6LEZ44: lane T0 is mounted, in extruder2.
    state().set_hardware(helix::test::make_lb6lez44_discovery());
    ToolState::instance().init_tools(state().get_discovery());
    ToolState::instance().set_ams_topology(helix::test::make_lb6lez44_topology());
    drain();
    set_homed("xyz");
    set_print_active(true);
    PanelWidgetHarness<ToolheadWidget> h(test_screen(), "toolhead", state());
    h.resize(1, 1, kFull.w, kFull.h);
    settle();
    CHECK(subject_text("toolhead_tool_text") == "Tool 3");
    ToolState::instance().clear_ams_topology();
    drain();
}

TEST_CASE_METHOD(ToolheadFixture, "toolhead: the crosshair follows the position on the plate",
                 "[widget_size][toolhead]") {
    set_homed("xyz");
    state().update_from_status(
        {{"toolhead", {{"axis_minimum", {0, 0, 0, 0}}, {"axis_maximum", {250, 250, 200, 0}}}}});
    drain();
    PanelWidgetHarness<ToolheadWidget> h(test_screen(), "toolhead", state());
    h.resize(1, 1, kWide.w, kWide.h);
    settle();

    set_position(0, 0, 0);
    settle();
    auto g = h.widget().plate_geometry();
    REQUIRE(g.has_value());
    REQUIRE(g->show_crosshair);
    const float x0 = g->cross_x;
    const float y0 = g->cross_y;

    set_position(10000, 10000, 5000);
    settle();
    g = h.widget().plate_geometry();
    REQUIRE(g.has_value());
    CHECK(g->cross_x > x0);
    CHECK(g->cross_y < y0);
    CHECK(g->z_fraction > 0.0f);

    set_homed("");
    settle();
    g = h.widget().plate_geometry();
    REQUIRE(g.has_value());
    CHECK_FALSE(g->show_crosshair);
}

TEST_CASE_METHOD(ToolheadFixture, "toolhead: a bed that moves in Z hangs the bar from the top",
                 "[widget_size][toolhead]") {
    set_homed("xyz");
    PanelWidgetHarness<ToolheadWidget> h(test_screen(), "toolhead", state());
    h.resize(1, 1, kWide.w, kWide.h);
    settle();
    REQUIRE(h.widget().plate_geometry().has_value());
    CHECK_FALSE(h.widget().plate_geometry()->fill_from_top);

    lv_subject_set_int(state().capabilities_state().subject(Capability::BedMoves), 1);
    settle();
    CHECK(h.widget().plate_geometry()->fill_from_top);
    lv_subject_set_int(state().capabilities_state().subject(Capability::BedMoves), 0);
    drain();
}

TEST_CASE_METHOD(ToolheadFixture, "toolhead: Home All does not open Motion, a tile tap does",
                 "[widget_size][toolhead][actions]") {
    std::array<lv_obj_t*, 7> panels{};
    for (auto& p : panels)
        p = lv_obj_create(lv_screen_active());
    NavigationManager::instance().set_panels(panels.data());

    PanelWidgetHarness<ToolheadWidget> h(test_screen(), "toolhead", state());
    h.resize(1, 1, kFull.w, kFull.h);

    tap(part(h, "toolhead_home_all"));
    process_lvgl(50);
    CHECK_FALSE(get_global_motion_panel().is_visible());

    tap(h.root());
    process_lvgl(500);
    CHECK(get_global_motion_panel().is_visible());
}

TEST_CASE_METHOD(ToolheadFixture, "toolhead: two copies each draw the rung of their own box",
                 "[widget_size][toolhead][multi_instance]") {
    PanelWidgetHarness<ToolheadWidget> big(test_screen(), "toolhead", state());
    PanelWidgetHarness<ToolheadWidget> small(test_screen(), "toolhead:2", state());
    big.resize(1, 1, kFull.w, kFull.h);
    small.resize(1, 1, 55, 54);

    CHECK(subject_int("toolhead_rung") == static_cast<int>(SizeRung::Full));
    CHECK(subject_int("toolhead_2_rung") == static_cast<int>(SizeRung::Glance));
    CHECK(shown(part(big, "toolhead_plate")));
    CHECK(shown(part(big, "toolhead_home_all")));
    CHECK_FALSE(shown(part(small, "toolhead_plate")));
    CHECK_FALSE(shown(part(small, "toolhead_home_all")));
}

TEST_CASE_METHOD(ToolheadFixture, "toolhead: each copy's buttons act for its own box",
                 "[widget_size][toolhead][actions][multi_instance]") {
    PanelWidgetHarness<ToolheadWidget> full(test_screen(), "toolhead", state());
    PanelWidgetHarness<ToolheadWidget> cell(test_screen(), "toolhead:2", state());
    full.resize(1, 1, kFull.w, kFull.h);
    cell.resize(1, 1, 114, 113);
    REQUIRE(subject_int("toolhead_2_show_home") == 0);

    // The Cell copy draws no Home All: its hidden button sends nothing.
    tap(part(cell, "toolhead_home_all"));
    CHECK(last_sent() == "M117 sentinel");
    tap(part(full, "toolhead_home_all"));
    CHECK(last_sent() == "G28");
}

TEST_CASE_METHOD(ToolheadFixture, "toolhead: fits_at refuses what Glance cannot draw",
                 "[widget_size][toolhead]") {
    ToolheadWidget widget("toolhead", state());
    CHECK(widget.fits_at(55, 54));
    CHECK(widget.fits_at(55, 113));
    CHECK(widget.fits_at(114, 54));
    CHECK_FALSE(widget.fits_at(20, 20));
    {
        helix::test::ScopedBreakpoint bp(UiBreakpoint::Large);
        CHECK(widget.fits_at(51, 53));
        CHECK(widget.fits_at(51, 112));
        CHECK(widget.fits_at(108, 53));
    }
    {
        helix::test::ScopedBreakpoint bp(UiBreakpoint::Micro);
        CHECK(widget.fits_at(70, 64));
    }
}

TEST_CASE_METHOD(ToolheadFixture, "toolhead: the default 2x2 span lands on its rung at each tier",
                 "[widget_size][toolhead]") {
    // The plate and its values need more room than the small tiers' 2x2 holds, so they
    // draw the smaller rung their pixels allow rather than clip.
    struct Tier {
        UiBreakpoint bp;
        int w;
        int h;
        SizeRung rung;
    };
    const Tier tiers[] = {
        {UiBreakpoint::Micro, 142, 131, SizeRung::Cell},
        {UiBreakpoint::Tiny, 166, 155, SizeRung::Wide},
        {UiBreakpoint::Small, 163, 152, SizeRung::Wide},
        {UiBreakpoint::Medium, 233, 230, SizeRung::Full},
        {UiBreakpoint::Large, 221, 230, SizeRung::Full},
        {UiBreakpoint::XLarge, 276, 275, SizeRung::Full},
    };
    for (const auto& t : tiers) {
        INFO(static_cast<int>(t.bp) << " " << t.w << "x" << t.h);
        helix::test::ScopedBreakpoint bp(t.bp);
        PanelWidgetHarness<ToolheadWidget> h(test_screen(), "toolhead", state());
        h.resize(1, 1, t.w, t.h);
        CHECK(rung_subject() == static_cast<int>(t.rung));
    }
}

TEST_CASE_METHOD(ToolheadFixture,
                 "toolhead: several tools on one extruder still name the active tool",
                 "[widget_size][toolhead]") {
    PrinterDiscovery hw;
    hw.parse_objects(
        json::array({"gcode_move", "toolhead", "extruder", "toolchanger", "tool T0", "tool T1"}));
    state().set_hardware(hw);
    ToolState::instance().init_tools(hw);
    ToolState::instance().update_from_status({{"toolchanger", {{"tool_number", 0}}}});
    drain();
    REQUIRE(ToolState::instance().is_multi_tool());
    REQUIRE_FALSE(ToolState::instance().has_multiple_extruders());
    set_homed("xyz");
    set_print_active(true);
    PanelWidgetHarness<ToolheadWidget> h(test_screen(), "toolhead", state());
    h.resize(1, 1, kFull.w, kFull.h);
    settle();
    CHECK_FALSE(subject_text("toolhead_tool_text").empty());
}

TEST_CASE_METHOD(ToolheadFixture, "toolhead: AMS slots on one extruder name no tool",
                 "[widget_size][toolhead]") {
    helix::ToolTopology topo;
    topo.tool_count = 4;
    topo.active_tool = 0;
    topo.tool_to_slot = {0, 1, 2, 3};
    ToolState::instance().set_ams_topology(topo);
    drain();
    REQUIRE(ToolState::instance().is_multi_tool());
    set_homed("xyz");
    set_print_active(true);
    PanelWidgetHarness<ToolheadWidget> h(test_screen(), "toolhead", state());
    h.resize(1, 1, kFull.w, kFull.h);
    settle();
    CHECK(subject_text("toolhead_tool_text").empty());
    ToolState::instance().clear_ams_topology();
    drain();
}

TEST_CASE_METHOD(ToolheadFixture,
                 "toolhead: a new rung redraws from live state without a position event",
                 "[widget_size][toolhead]") {
    set_homed("xyz");
    set_position(10000, 5000, 1000);
    PanelWidgetHarness<ToolheadWidget> h(test_screen(), "toolhead", state());
    h.resize(1, 1, 114, 113);
    settle();

    h.resize(1, 1, kWide.w, kWide.h);
    settle();
    auto in = h.widget().drawn_plate_input();
    REQUIRE(in.has_value());
    CHECK(in->homed);
    CHECK(in->align_start);
    CHECK(in->x_mm == Catch::Approx(100.0f));
    CHECK(in->y_mm == Catch::Approx(50.0f));

    h.resize(1, 1, kFull.w, kFull.h);
    settle();
    in = h.widget().drawn_plate_input();
    REQUIRE(in.has_value());
    CHECK_FALSE(in->align_start);
}

TEST_CASE_METHOD(ToolheadFixture,
                 "toolhead: an offscreen panel does no redraw work until it returns",
                 "[widget_size][toolhead]") {
    set_homed("xyz");
    set_position(10000, 5000, 1000);
    PanelWidgetHarness<ToolheadWidget> h(test_screen(), "toolhead", state());
    h.resize(1, 1, kWide.w, kWide.h);
    settle();
    REQUIRE(h.widget().drawn_plate_input()->x_mm == Catch::Approx(100.0f));

    h.widget().on_deactivate();
    set_position(15000, 5000, 1000);
    settle();
    CHECK(h.widget().drawn_plate_input()->x_mm == Catch::Approx(100.0f));

    h.widget().on_activate();
    settle();
    CHECK(h.widget().drawn_plate_input()->x_mm == Catch::Approx(150.0f));
}

TEST_CASE_METHOD(ToolheadFixture, "toolhead: only a delta draws a round plate",
                 "[widget_size][toolhead]") {
    set_homed("xyz");
    {
        PanelWidgetHarness<ToolheadWidget> h(test_screen(), "toolhead", state());
        h.resize(1, 1, kWide.w, kWide.h);
        settle();
        REQUIRE(h.widget().drawn_plate_input().has_value());
        CHECK_FALSE(h.widget().drawn_plate_input()->circular);
    }

    helix::writable_hardware(mock_api).set_kinematics("delta");
    PanelWidgetHarness<ToolheadWidget> h(test_screen(), "toolhead", state());
    h.resize(1, 1, kWide.w, kWide.h);
    settle();
    REQUIRE(h.widget().drawn_plate_input().has_value());
    CHECK(h.widget().drawn_plate_input()->circular);
    helix::writable_hardware(mock_api).set_kinematics("");
}

TEST_CASE_METHOD(ToolheadFixture, "toolhead: any velocity at all counts as moving",
                 "[widget_size][toolhead]") {
    set_homed("xyz");
    set_position(10000, 10000, 1000);
    set_live_position(10500, 10500, 1500);
    PanelWidgetHarness<ToolheadWidget> h(test_screen(), "toolhead", state());
    h.resize(1, 1, 114, 113);
    settle();
    REQUIRE(subject_text("toolhead_x_text") == "100.0");

    set_velocity(1);
    settle();
    CHECK(subject_text("toolhead_x_text") == "105.0");
}

// ============================================================================
// The interactive plate
// ============================================================================

TEST_CASE_METHOD(PlateFixture, "toolhead plate: a homed tap drops a target and moves nothing",
                 "[widget_size][toolhead][interactive]") {
    PanelWidgetHarness<ToolheadWidget> h(test_screen(), "toolhead", state());
    build(h);
    REQUIRE(h.widget().plate_interactive());
    CHECK(lv_obj_is_clickable(part(h, "toolhead_plate")));

    tap_plate(h, plate_centre(h));
    process_lvgl(500);

    CHECK(subject_int("toolhead_ghost_active") == 1);
    REQUIRE(h.widget().ghost_target().has_value());
    CHECK(*h.widget().ghost_target()->x == Catch::Approx(125.0).margin(2.0));
    CHECK(*h.widget().ghost_target()->y == Catch::Approx(125.0).margin(2.0));
    CHECK(shown(part(h, "toolhead_move_here")));
    CHECK(subject_text("toolhead_ghost_text").rfind("-> X12", 0) == 0);
    // From Z 0.2 the move lifts to the 5mm clearance first, and says so.
    CHECK(subject_text("toolhead_ghost_text").find("will lift to 5mm") != std::string::npos);
    CHECK(all_scripts().empty());
    CHECK_FALSE(get_global_motion_panel().is_visible());
}

TEST_CASE_METHOD(PlateFixture, "toolhead plate: Move here lifts, then travels, then clears",
                 "[widget_size][toolhead][interactive]") {
    PanelWidgetHarness<ToolheadWidget> h(test_screen(), "toolhead", state());
    build(h);
    tap_plate(h, plate_centre(h));
    REQUIRE(subject_int("toolhead_ghost_active") == 1);

    lv_obj_send_event(part(h, "toolhead_move_here"), LV_EVENT_CLICKED, nullptr);
    drain();

    const std::string scripts = all_scripts();
    INFO(scripts);
    const auto lift = scripts.find("Z5");
    const auto travel = scripts.find(" X12");
    REQUIRE(lift != std::string::npos);
    REQUIRE(travel != std::string::npos);
    CHECK(lift < travel);
    CHECK(xy_moves() == 1);
    CHECK(subject_int("toolhead_ghost_active") == 0);
    CHECK_FALSE(h.widget().ghost_target().has_value());
    CHECK_FALSE(get_global_motion_panel().is_visible());
}

TEST_CASE_METHOD(PlateFixture, "toolhead plate: dismiss clears the target and sends nothing",
                 "[widget_size][toolhead][interactive]") {
    PanelWidgetHarness<ToolheadWidget> h(test_screen(), "toolhead", state());
    build(h);
    tap_plate(h, plate_centre(h));
    REQUIRE(subject_int("toolhead_ghost_active") == 1);
    CHECK_FALSE(lv_obj_is_hidden(part(h, "toolhead_target_readout")));

    lv_obj_send_event(part(h, "toolhead_ghost_dismiss"), LV_EVENT_CLICKED, nullptr);
    drain();
    CHECK(subject_int("toolhead_ghost_active") == 0);
    CHECK(subject_int("toolhead_target_shown") == 0);
    CHECK(lv_obj_is_hidden(part(h, "toolhead_target_readout")));
    CHECK(all_scripts().empty());
}

TEST_CASE_METHOD(PlateFixture, "toolhead plate: an unconfirmed target clears after its timeout",
                 "[widget_size][toolhead][interactive]") {
    PanelWidgetHarness<ToolheadWidget> h(test_screen(), "toolhead", state());
    build(h);
    tap_plate(h, plate_centre(h));
    REQUIRE(subject_int("toolhead_ghost_active") == 1);

    process_lvgl(ToolheadWidget::kGhostTimeoutMs - 500);
    CHECK(subject_int("toolhead_ghost_active") == 1);
    process_lvgl(501);
    drain();
    CHECK(subject_int("toolhead_ghost_active") == 0);
    CHECK(all_scripts().empty());
}

TEST_CASE_METHOD(PlateFixture, "toolhead plate: unhomed or printing, a tap opens Motion",
                 "[widget_size][toolhead][interactive]") {
    PanelWidgetHarness<ToolheadWidget> h(test_screen(), "toolhead", state());
    build(h);
    const lv_point_t centre = plate_centre(h);

    SECTION("unhomed") {
        set_homed("xy");
    }
    SECTION("printing") {
        set_print_active(true);
    }
    settle();
    CHECK_FALSE(h.widget().plate_interactive());
    CHECK(subject_int("toolhead_plate_interactive") == 0);
    // Not clickable, so a real tap lands on the tile itself.
    CHECK_FALSE(lv_obj_is_clickable(part(h, "toolhead_plate")));

    tap_plate(h, centre);
    process_lvgl(500);
    CHECK(subject_int("toolhead_ghost_active") == 0);
    CHECK(all_scripts().empty());
    CHECK(get_global_motion_panel().is_visible());
}

TEST_CASE_METHOD(PlateFixture, "toolhead plate: a tap on the Z bar opens Motion and sends nothing",
                 "[widget_size][toolhead][interactive]") {
    PanelWidgetHarness<ToolheadWidget> h(test_screen(), "toolhead", state());
    build(h);
    REQUIRE(h.widget().plate_interactive());
    const auto g = h.widget().plate_geometry();
    REQUIRE(g.has_value());
    lv_area_t c;
    lv_obj_get_coords(part(h, "toolhead_plate"), &c);
    const lv_point_t bar{c.x1 + static_cast<int32_t>(g->z_bar.x + g->z_bar.w / 2),
                         c.y1 + static_cast<int32_t>(g->z_bar.y + g->z_bar.h / 2)};

    tap_plate(h, bar);
    process_lvgl(500);
    CHECK(subject_int("toolhead_ghost_active") == 0);
    CHECK(all_scripts().empty());
    CHECK(get_global_motion_panel().is_visible());
}

TEST_CASE_METHOD(PlateFixture, "toolhead plate: a drag moves the head live and drops no target",
                 "[widget_size][toolhead][interactive]") {
    PanelWidgetHarness<ToolheadWidget> h(test_screen(), "toolhead", state());
    build(h);
    const lv_point_t from = plate_centre(h);
    const lv_point_t to{from.x + 30, from.y};

    h.widget().handle_plate_touch(BedTouch::Pressed, from);
    h.widget().handle_plate_touch(BedTouch::Pressing, to);
    drain();
    CHECK(subject_int("toolhead_target_shown") == 1);
    CHECK(subject_text("toolhead_ghost_text").rfind("-> X", 0) == 0);
    h.widget().handle_plate_touch(BedTouch::Released, to);
    lv_obj_send_event(part(h, "toolhead_plate"), LV_EVENT_CLICKED, nullptr);
    drain();

    INFO(all_scripts());
    CHECK(xy_moves() >= 1);
    CHECK(subject_int("toolhead_ghost_active") == 0);
    CHECK(subject_int("toolhead_target_shown") == 0);
    CHECK_FALSE(get_global_motion_panel().is_visible());
}

TEST_CASE_METHOD(PlateFixture,
                 "toolhead plate: a drag sample queued behind a move dies with the gate",
                 "[widget_size][toolhead][interactive]") {
    HoldingAPI held_api{mock, state()};
    set_moonraker_api(&held_api);
    auto& moves = held_api.holding_.held;
    PanelWidgetHarness<ToolheadWidget> h(test_screen(), "toolhead", state());
    build(h);
    const lv_point_t from = plate_centre(h);

    h.widget().handle_plate_touch(BedTouch::Pressed, from);
    h.widget().handle_plate_touch(BedTouch::Pressing, {from.x + 30, from.y});
    drain();
    REQUIRE(moves.size() == 1);
    h.widget().handle_plate_touch(BedTouch::Pressing, {from.x + 40, from.y + 10});
    drain();
    REQUIRE(moves.size() == 1); // the second sample waits behind the first

    // A print started from elsewhere closes the gate while the first move is in flight.
    lv_subject_set_int(state().network_state().get_nav_buttons_enabled_subject(), 0);
    drain();
    moves[0].on_success();
    drain();
    CHECK(moves.size() == 1);

    set_moonraker_api(&mock_api);
}

TEST_CASE_METHOD(PlateFixture, "toolhead plate: Cleared shows while a part may be on the bed",
                 "[widget_size][toolhead][interactive]") {
    PanelWidgetHarness<ToolheadWidget> h(test_screen(), "toolhead", state());
    build(h);
    CHECK_FALSE(shown(part(h, "toolhead_bed_cleared")));

    bed->put(true, 38.0);
    drain();
    CHECK(shown(part(h, "toolhead_bed_cleared")));
    // A target showing hides it, so the two never stack.
    tap_plate(h, plate_centre(h));
    CHECK_FALSE(shown(part(h, "toolhead_bed_cleared")));
    CHECK(subject_text("toolhead_ghost_text").find("last print is 38mm tall") != std::string::npos);
    h.widget().clear_ghost();
    drain();
    REQUIRE(shown(part(h, "toolhead_bed_cleared")));

    // The chip asks first: cancelling keeps the part, and its lift, on the bed.
    lv_obj_send_event(part(h, "toolhead_bed_cleared"), LV_EVENT_CLICKED, nullptr);
    drain();
    helix::test::answer_top_modal("btn_secondary");
    CHECK(lv_subject_get_int(bed->state().get_occupied_subject()) == 1);

    lv_obj_send_event(part(h, "toolhead_bed_cleared"), LV_EVENT_CLICKED, nullptr);
    drain();
    CHECK(lv_subject_get_int(bed->state().get_occupied_subject()) == 1);
    helix::test::answer_top_modal("btn_primary");
    CHECK(lv_subject_get_int(bed->state().get_occupied_subject()) == 0);
    CHECK_FALSE(get_global_motion_panel().is_visible());
}

TEST_CASE_METHOD(PlateFixture, "toolhead plate: a detached tile's target timer never fires",
                 "[widget_size][toolhead][interactive]") {
    PanelWidgetHarness<ToolheadWidget> h(test_screen(), "toolhead", state());
    build(h);
    tap_plate(h, plate_centre(h));
    REQUIRE(subject_int("toolhead_ghost_active") == 1);

    h.widget().detach();
    CHECK_FALSE(h.widget().ghost_target().has_value());
    CHECK(subject_int("toolhead_ghost_active") == 0);
    process_lvgl(ToolheadWidget::kGhostTimeoutMs + 100);
    drain();
    CHECK(all_scripts().empty());
}
