// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_panel_motion.h"

#include "../test_helpers/printer_state_test_access.h"
#include "../test_helpers/toolhead_widget_fixtures.h"
#include "printer_capabilities_state.h"
#include "printer_discovery.h"
#include "printer_network_state.h"
#include "src/ui/panel_widgets/toolhead_plate.h"
#include "src/ui/panel_widgets/toolhead_widget.h"

#include <functional>
#include <initializer_list>

#include "../catch_amalgamated.hpp"

using namespace helix;
using Catch::Approx;

namespace {

ToolheadPlateInput square_bed(int box_w, int box_h) {
    ToolheadPlateInput in;
    in.box_w = box_w;
    in.box_h = box_h;
    in.inset_px = 2;
    in.bar_w_px = 6;
    in.gap_px = 4;
    in.bed = {200.0f, 200.0f, 0.0f, 0.0f};
    in.homed = true;
    in.has_z_range = true;
    in.z_min_mm = 0.0f;
    in.z_max_mm = 100.0f;
    return in;
}

} // namespace

// The toolhead widget draws what its ladder promises at each rung: which parts
// carry HIDDEN, which text they show, where the plate puts the crosshair, and what Home
// All and a tile tap do.
//
// Boxes are the pixel budgets measured on a live grid (55x54, 114x54, 55x113, 114x113 at
// medium; 51x53 / 51x112 / 108x53 at large). The decision is toolhead_layout.h's; these
// tests pin its wiring to the real fonts and XML.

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

TEST_CASE_METHOD(ToolheadFixture,
                 "toolhead: printing at Full shows the live speed and names the head of a "
                 "multi-head rig",
                 "[widget_size][toolhead][head-identity]") {
    set_homed("xyz");
    set_print_active(true);
    set_velocity(120);
    {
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

    const auto changer = [this](std::initializer_list<const char*> objects) {
        PrinterDiscovery hw;
        json list = json::array();
        for (const char* object : objects) {
            list.push_back(object);
        }
        hw.parse_objects(list);
        state().set_hardware(hw);
        ToolState::instance().init_tools(hw);
        ToolState::instance().update_from_status({{"toolchanger", {{"tool_number", 0}}}});
    };
    struct Rig {
        const char* name;
        std::function<void()> setup;
        const char* label; // nullptr: any name
    };
    const Rig rigs[] = {
        // AMS slots feeding one hotend need no label.
        {"AMS slots on one extruder",
         [] {
             helix::ToolTopology topo;
             topo.tool_count = 4;
             topo.active_tool = 0;
             topo.tool_to_slot = {0, 1, 2, 3};
             ToolState::instance().set_ams_topology(topo);
         },
         ""},
        {"tool changer",
         [&] {
             changer({"gcode_move", "toolhead", "extruder", "extruder1", "toolchanger", "tool T0",
                      "tool T1"});
         },
         nullptr},
        {"several tools on one extruder",
         [&] {
             changer({"gcode_move", "toolhead", "extruder", "toolchanger", "tool T0", "tool T1"});
         },
         nullptr},
        // LB6LEZ44: lane T0 is mounted, in extruder2.
        {"lane rig names the head, not the mounted lane",
         [this] {
             state().set_hardware(helix::test::make_lb6lez44_discovery());
             ToolState::instance().init_tools(state().get_discovery());
             ToolState::instance().set_ams_topology(helix::test::make_lb6lez44_topology());
         },
         "Tool 3"},
    };
    for (const Rig& rig : rigs) {
        INFO(rig.name);
        ToolState::instance().deinit_subjects();
        ToolState::instance().init_subjects(false);
        rig.setup();
        drain();
        PanelWidgetHarness<ToolheadWidget> h(test_screen(), "toolhead", state());
        h.resize(1, 1, kFull.w, kFull.h);
        settle();
        if (rig.label) {
            CHECK(subject_text("toolhead_tool_text") == rig.label);
        } else {
            CHECK_FALSE(subject_text("toolhead_tool_text").empty());
        }
        ToolState::instance().clear_ams_topology();
        drain();
    }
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

// The interactive plate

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

// plan_toolhead_plate(): where the plate, crosshair and Z bar land in the canvas.

TEST_CASE("toolhead plate: Z fills the bar, clamped, from the side the kinematics set",
          "[toolhead][plate]") {
    struct Row {
        const char* name;
        bool homed, has_range;
        float z, fill;
    };
    const Row rows[] = {
        {"part way", true, true, 25.0f, 0.25f}, {"above the range", true, true, 400.0f, 1.0f},
        {"below it", true, true, -3.0f, 0.0f},  {"no Z range", true, false, 25.0f, 0.0f},
        {"unhomed", false, true, 50.0f, 0.0f},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        auto in = square_bed(200, 100);
        in.homed = row.homed;
        in.has_z_range = row.has_range;
        in.z_mm = row.z;
        const auto g = plan_toolhead_plate(in);
        CHECK(g.has_room);
        CHECK(g.show_crosshair == row.homed);
        CHECK(g.z_fraction == Approx(row.fill));
    }

    auto in = square_bed(200, 100);
    CHECK_FALSE(plan_toolhead_plate(in).fill_from_top);
    in.bed_moves = true;
    CHECK(plan_toolhead_plate(in).fill_from_top);
}
