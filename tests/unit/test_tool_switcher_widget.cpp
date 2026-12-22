// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_tool_switcher_widget.cpp
 * @brief Tests for ToolSwitcherWidget registration and metadata
 *
 * Verifies that the tool_switcher widget is registered correctly in the
 * panel widget registry with expected metadata and hardware gating, and that
 * the rail, the face and the sheet it draws keep every target finger-sized and
 * route each tap where it belongs.
 */

#include "ui_modal.h"
#include "ui_swatch.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/backend_user_edit.h"
#include "../test_helpers/print_state_test_drivers.h"
#include "../test_helpers/tool_switcher_rig.h"
#include "../test_helpers/tool_switcher_test_access.h"
#include "../test_helpers/tool_topologies.h"
#include "display_numbering.h"
#include "helix/ui/text_metrics.h"
#include "panel_widget_registry.h"
#include "printer_print_state.h"
#include "printer_state.h"
#include "printer_temperature_state.h"
#include "settings_manager.h"
#include "spool_latch_gate.h"
#include "src/ui/panel_widgets/content_chrome.h"
#include "theme_manager.h"
#include "tool_heads_model.h"
#include "tool_state.h"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix;

// The rail, the face and the sheet as drawn (prestonbrown/helixscreen#1784)

namespace {

int mode() {
    return lv_subject_get_int(lv_xml_get_subject(nullptr, "tool_switcher_mode"));
}

bool shown(lv_obj_t* obj) {
    return obj && !lv_obj_is_hidden(obj);
}

lv_obj_t* named(PanelWidgetHarness<ToolSwitcherWidget>& h, const std::string& name) {
    return h.child(name.c_str());
}

void tap(lv_obj_t* obj) {
    REQUIRE(obj != nullptr);
    lv_obj_send_event(obj, LV_EVENT_CLICKED, nullptr);
}

/// The picker's head cells and its Park button, while it is open.
struct Sheet {
    std::vector<lv_obj_t*> rows;
    lv_obj_t* park = nullptr;
};

Sheet open_sheet(ToolSwitcherWidget& widget) {
    Sheet sheet;
    lv_obj_t* list = ToolSwitcherTestAccess::picker_list(widget);
    REQUIRE(list != nullptr);
    lv_obj_update_layout(lv_obj_get_parent(list));
    for (uint32_t i = 0; i < lv_obj_get_child_count(list); ++i) {
        sheet.rows.push_back(lv_obj_get_child(list, static_cast<int32_t>(i)));
    }
    sheet.park = lv_obj_find_by_name(lv_obj_get_parent(list), "tool_park_btn");
    return sheet;
}

} // namespace

namespace {

std::string published(const std::string& name) {
    lv_subject_t* s = lv_xml_get_subject(nullptr, name.c_str());
    REQUIRE(s != nullptr);
    return lv_subject_get_string(s);
}

int published_int(const std::string& name) {
    lv_subject_t* s = lv_xml_get_subject(nullptr, name.c_str());
    REQUIRE(s != nullptr);
    return lv_subject_get_int(s);
}

} // namespace

namespace {

/// Each head sources its own lane, which is where its colour comes from.
void map_heads_to_lanes(int heads) {
    ToolTopology topo;
    topo.tool_count = heads;
    topo.active_tool = 0;
    for (int i = 0; i < heads; ++i) {
        topo.tool_to_slot.push_back(i);
    }
    ToolState::instance().set_ams_topology(topo);
}

} // namespace

TEST_CASE_METHOD(LVGLUITestFixture,
                 "tool_switcher: the rail draws a finger-sized segment per head, then Park",
                 "[tool_switcher][1784]") {
    ToolChangerRig rig(4);
    PanelWidgetHarness<ToolSwitcherWidget> h(test_screen(), "tool_switcher", state());
    process_lvgl(30);
    const int floor = resolve_px("touch_target_min", 48);

    // 214x93: four segments fit at the floor, a fifth cell for Park does not.
    resize_content(h, 214, 93);
    process_lvgl(30);
    REQUIRE(mode() == static_cast<int>(ToolSwitcherMode::Rail));
    lv_obj_update_layout(h.root());
    CHECK(shown(named(h, "tool_switcher_rail_view")));
    CHECK_FALSE(shown(named(h, "tool_switcher_face_view")));
    int last_x = -1;
    for (int i = 0; i < 4; ++i) {
        CAPTURE(i);
        lv_obj_t* seg = named(h, "tool_switcher_seg_" + std::to_string(i));
        REQUIRE(shown(seg));
        CHECK(lv_obj_get_width(seg) >= floor);
        CHECK(lv_obj_get_height(seg) >= floor);
        // Side by side in head order, not stacked.
        CHECK(lv_obj_get_x(seg) > last_x);
        last_x = lv_obj_get_x(seg);
        CHECK_FALSE(shown(named(h, "tool_switcher_rail_park_" + std::to_string(i))));
    }
    CHECK(named(h, "tool_switcher_seg_4") == nullptr);

    // A wide tile has a cell for Park too: after the last head, finger-sized.
    resize_content(h, 600, 60);
    process_lvgl(30);
    REQUIRE(mode() == static_cast<int>(ToolSwitcherMode::RailWithActions));
    lv_obj_update_layout(h.root());
    lv_obj_t* park = named(h, "tool_switcher_rail_park_3");
    REQUIRE(shown(park));
    CHECK(lv_obj_get_width(park) >= floor);
    CHECK(lv_obj_get_height(park) >= floor);
    CHECK(lv_obj_get_x(park) > lv_obj_get_x(named(h, "tool_switcher_seg_3")));
    for (int i = 0; i < 3; ++i) {
        CHECK_FALSE(shown(named(h, "tool_switcher_rail_park_" + std::to_string(i))));
    }
}

TEST_CASE_METHOD(LVGLUITestFixture,
                 "tool_switcher: a segment tap mounts its head; the mounted one opens the sheet",
                 "[tool_switcher][1784]") {
    ToolChangerRig rig(4);
    PanelWidgetHarness<ToolSwitcherWidget> h(test_screen(), "tool_switcher", state());
    process_lvgl(30);
    resize_content(h, 214, 93);
    process_lvgl(30);
    REQUIRE(mode() == static_cast<int>(ToolSwitcherMode::Rail));
    REQUIRE(ToolState::instance().active_tool_index() == 0);

    tap(named(h, "tool_switcher_seg_1"));
    CHECK(rig.backend->change_tool_calls == 1);
    CHECK(rig.backend->last_tool == 1);
    CHECK_FALSE(h.widget().has_overlay_open());

    tap(named(h, "tool_switcher_seg_0"));
    CHECK(h.widget().has_overlay_open());
    CHECK(rig.backend->change_tool_calls == 1);
    ToolSwitcherTestAccess::hide_picker(h.widget());
    process_lvgl(30);
}

TEST_CASE_METHOD(LVGLUITestFixture,
                 "ToolSwitcherWidget: a copy leaving keeps the picker another copy raised",
                 "[tool_switcher][panel_widget][multi_instance]") {
    ToolChangerRig rig(4);
    PanelWidgetHarness<ToolSwitcherWidget> a(test_screen(), "tool_switcher", state());
    process_lvgl(30);
    resize_content(a, 214, 93);
    {
        PanelWidgetHarness<ToolSwitcherWidget> b(test_screen(), "tool_switcher:2", state());
        process_lvgl(30);
        resize_content(b, 214, 93);
        process_lvgl(30);

        tap(named(a, "tool_switcher_seg_0"));
        REQUIRE(a.widget().has_overlay_open());
        CHECK_FALSE(b.widget().has_overlay_open());
    }
    process_lvgl(30);
    CHECK(a.widget().has_overlay_open());
    ToolSwitcherTestAccess::hide_picker(a.widget());
    process_lvgl(30);
}

TEST_CASE_METHOD(LVGLUITestFixture,
                 "tool_switcher: the Pair face opens the sheet, and Park beside it needs a head",
                 "[tool_switcher][1784]") {
    ToolChangerRig rig(5);
    PanelWidgetHarness<ToolSwitcherWidget> h(test_screen(), "tool_switcher", state());
    process_lvgl(30);
    const int floor = resolve_px("touch_target_min", 48);

    // 214x93: five heads do not fit a rail, so the mounted head beside Park.
    resize_content(h, 214, 93);
    process_lvgl(30);
    REQUIRE(mode() == static_cast<int>(ToolSwitcherMode::Pair));
    lv_obj_update_layout(h.root());
    CHECK_FALSE(shown(named(h, "tool_switcher_rail_view")));
    REQUIRE(shown(named(h, "tool_switcher_face_view")));
    lv_obj_t* face = named(h, "tool_switcher_face");
    lv_obj_t* park_cell = named(h, "tool_switcher_face_park");
    lv_obj_t* park = named(h, "tool_switcher_face_park_btn");
    REQUIRE(shown(face));
    REQUIRE(shown(park_cell));
    CHECK(lv_obj_get_width(face) >= floor);
    CHECK(lv_obj_get_height(face) >= floor);
    CHECK(lv_obj_get_width(park) >= floor);
    CHECK(lv_obj_get_x(park_cell) > lv_obj_get_x(face));

    // A head is mounted, so Park is live; an empty carriage disables it.
    CHECK_FALSE(lv_obj_has_state(park, LV_STATE_DISABLED));
    ToolChangerRig::unmount();
    process_lvgl(30);
    REQUIRE(ToolState::instance().active_tool_index() == -1);
    CHECK(lv_obj_has_state(park, LV_STATE_DISABLED));
    const std::string face_label =
        lv_subject_get_string(lv_xml_get_subject(nullptr, "tool_switcher_face_label"));
    CHECK((face_label == lv_tr("Choose head") || face_label == lv_tr("None")));

    tap(face);
    CHECK(h.widget().has_overlay_open());
    ToolSwitcherTestAccess::hide_picker(h.widget());
    process_lvgl(30);
}

TEST_CASE_METHOD(
    LVGLUITestFixture,
    "tool_switcher: the sheet lists every head, Park and any feeder, each a finger tall",
    "[tool_switcher][1784][feeder][picker]") {
    const auto [heads, feeder] = GENERATE(table<int, bool>({{3, false}, {6, false}, {6, true}}));
    CAPTURE(heads, feeder);
    ToolChangerRig rig(heads);
    rig.backend->has_feeder = feeder;
    PanelWidgetHarness<ToolSwitcherWidget> h(test_screen(), "tool_switcher", state());
    process_lvgl(30);
    const int floor = resolve_px("touch_target_min", 48);
    h.resize(1, 1, 60, 60);
    process_lvgl(30);

    ToolSwitcherTestAccess::show_picker(h.widget());
    Sheet sheet = open_sheet(h.widget());
    REQUIRE(sheet.rows.size() == static_cast<size_t>(heads));
    for (size_t i = 0; i < sheet.rows.size(); ++i) {
        CAPTURE(i);
        CHECK(lv_obj_get_width(sheet.rows[i]) >= floor);
        CHECK(lv_obj_get_height(sheet.rows[i]) >= floor);
    }
    REQUIRE(shown(sheet.park));
    CHECK(lv_obj_get_height(sheet.park) >= floor);
    CHECK_FALSE(lv_obj_has_state(sheet.park, LV_STATE_DISABLED));

    lv_obj_t* list = ToolSwitcherTestAccess::picker_list(h.widget());
    lv_obj_t* feeder_btn = lv_obj_find_by_name(lv_obj_get_parent(list), "tool_feeder_btn");
    REQUIRE(feeder_btn != nullptr);
    CHECK(shown(feeder_btn) == feeder);
    if (feeder) {
        CHECK(lv_obj_get_height(feeder_btn) >= floor);
        // The footer's buttons split the grid's width.
        CHECK(std::abs(lv_obj_get_width(sheet.park) - lv_obj_get_width(feeder_btn)) <= 1);
    }

    if (heads == 6) {
        // Three columns of square cells: the fourth cell starts the second row.
        lv_area_t first;
        lv_obj_get_coords(sheet.rows[0], &first);
        for (size_t i = 0; i < sheet.rows.size(); ++i) {
            CAPTURE(i);
            CHECK(lv_obj_get_width(sheet.rows[i]) == lv_obj_get_height(sheet.rows[i]));
            lv_area_t cell;
            lv_obj_get_coords(sheet.rows[i], &cell);
            CHECK((cell.y1 > first.y2) == (i >= 3));
        }
        CHECK(lv_obj_get_scroll_bottom(list) <= 0);
        // The card stays on screen, however wide the grid made it.
        lv_area_t card;
        lv_obj_get_coords(lv_obj_get_parent(list), &card);
        CHECK(card.x1 >= 0);
        CHECK(card.x2 < lv_display_get_horizontal_resolution(lv_display_get_default()));
    }

    // Nothing mounted: nothing to park.
    ToolChangerRig::unmount();
    process_lvgl(30);
    REQUIRE(ToolState::instance().active_tool_index() == -1);
    CHECK(lv_obj_has_state(sheet.park, LV_STATE_DISABLED));
    ToolSwitcherTestAccess::hide_picker(h.widget());
    process_lvgl(30);
}

TEST_CASE_METHOD(LVGLUITestFixture,
                 "tool_switcher: a backend that cannot park gets no Park cell anywhere",
                 "[tool_switcher][1784]") {
    SECTION("a rail with room for Park is a rail of heads") {
        ToolChangerRig rig(4);
        rig.backend->can_park = false;
        PanelWidgetHarness<ToolSwitcherWidget> h(test_screen(), "tool_switcher", state());
        process_lvgl(30);
        resize_content(h, 600, 60);
        process_lvgl(30);
        CHECK(mode() == static_cast<int>(ToolSwitcherMode::Rail));
        lv_obj_update_layout(h.root());
        for (int i = 0; i < 4; ++i) {
            CAPTURE(i);
            CHECK(shown(named(h, "tool_switcher_seg_" + std::to_string(i))));
            CHECK_FALSE(shown(named(h, "tool_switcher_rail_park_" + std::to_string(i))));
        }
        // The heads take the whole width: no cell is held back for Park.
        const int floor = resolve_px("touch_target_min", 48);
        lv_obj_t* last = named(h, "tool_switcher_seg_3");
        CHECK(lv_obj_get_x(last) + lv_obj_get_width(last) + floor > 600);
    }
    SECTION("a box for a face beside Park is the face alone") {
        ToolChangerRig rig(5);
        rig.backend->can_park = false;
        PanelWidgetHarness<ToolSwitcherWidget> h(test_screen(), "tool_switcher", state());
        process_lvgl(30);
        resize_content(h, 214, 93);
        process_lvgl(30);
        CHECK(mode() == static_cast<int>(ToolSwitcherMode::Single));
        lv_obj_update_layout(h.root());
        CHECK_FALSE(shown(named(h, "tool_switcher_face_park")));
        CHECK(lv_obj_get_width(named(h, "tool_switcher_face")) == 214);
    }
    SECTION("a backend that learns to park re-decides the tile it already sized") {
        ToolChangerRig rig(4);
        rig.backend->can_park = false;
        PanelWidgetHarness<ToolSwitcherWidget> h(test_screen(), "tool_switcher", state());
        process_lvgl(30);
        resize_content(h, 600, 60);
        process_lvgl(30);
        REQUIRE(mode() == static_cast<int>(ToolSwitcherMode::Rail));

        rig.backend->can_park = true;
        AmsState::instance().bump_slots_version();
        process_lvgl(30);
        CHECK(mode() == static_cast<int>(ToolSwitcherMode::RailWithActions));
        CHECK(shown(named(h, "tool_switcher_rail_park_3")));
    }
}

TEST_CASE_METHOD(LVGLUITestFixture,
                 "tool_switcher: rail, face and picker bands take the head's colour, readably",
                 "[tool_switcher][1784][band]") {
    ToolChangerRig rig(4);
    // Each head sources its own lane, which is where its colour comes from.
    map_heads_to_lanes(4);
    state().temperature_state().init_extruders({"extruder", "extruder1", "extruder2", "extruder3"});
    process_lvgl(30);
    PanelWidgetHarness<ToolSwitcherWidget> h(test_screen(), "tool_switcher", state());
    process_lvgl(30);
    state().update_from_status(nlohmann::json{{"extruder1", {{"temperature", 215.0}}}});
    process_lvgl(30);

    // A theme apply walks every label and recolours the ones nothing chose a
    // colour for; the bound readable colour has to survive it.
    auto apply_theme = [this] {
        const helix::ThemeData theme = theme_manager_get_active_theme();
        theme_manager_apply_theme(theme, theme_manager_is_dark_mode());
        process_lvgl(30);
    };
    auto color_of = [](const std::string& name) {
        return lv_color_to_u32(lv_subject_get_color(lv_xml_get_subject(nullptr, name.c_str())));
    };
    // The colour the label draws in, against the readable choice for its fill.
    auto check_label = [](lv_obj_t* cell) {
        REQUIRE(cell != nullptr);
        lv_obj_t* fill = lv_obj_find_by_name(cell, "tool_switcher_band_fill");
        lv_obj_t* text = lv_obj_find_by_name(cell, "tool_switcher_band_text");
        REQUIRE(fill != nullptr);
        REQUIRE(text != nullptr);
        REQUIRE_FALSE(lv_obj_is_hidden(fill));
        // A single colour paints the fill's bg; a multi-colour spool its stops.
        const std::vector<lv_color_t> stops = ui::swatch_paint_colors(fill);
        const lv_color_t want = theme_manager_get_readable_on(
            stops.empty() ? lv_obj_get_style_bg_color(fill, LV_PART_MAIN) : stops.front());
        CHECK(lv_color_to_u32(lv_obj_get_style_text_color(text, LV_PART_MAIN)) ==
              lv_color_to_u32(want));
        return lv_color_to_u32(want);
    };

    resize_content(h, 214, 93);
    process_lvgl(30);
    REQUIRE(mode() == static_cast<int>(ToolSwitcherMode::Rail));
    apply_theme();
    std::vector<uint32_t> seg_text;
    for (int i = 0; i < 4; ++i) {
        CAPTURE(i);
        seg_text.push_back(check_label(named(h, "tool_switcher_seg_" + std::to_string(i))));
    }
    // The rig loads a light lane and a dark one, so both answers are checked.
    REQUIRE(std::count(seg_text.begin(), seg_text.end(), seg_text.front()) < 4);

    // Mounted in turn: a dark lane, a light one, then the dark one again, so
    // the face's text colour has to change both ways.
    resize_content(h, 90, 90);
    process_lvgl(30);
    REQUIRE(mode() == static_cast<int>(ToolSwitcherMode::Single));
    for (const int head : {0, 1, 0}) {
        CAPTURE(head);
        ToolState::instance().set_ams_topology(helix::test::make_head_topology(4, head));
        process_lvgl(30);
        apply_theme();
        const std::string seg = "tool_switcher_seg_" + std::to_string(head);
        REQUIRE_FALSE(published(seg + "_material").empty());
        CHECK(published("tool_switcher_face_material") == published(seg + "_material"));
        CHECK(color_of("tool_switcher_face_color") == color_of(seg + "_color"));
        CHECK(color_of("tool_switcher_face_band_text") == color_of(seg + "_band_text"));
        check_label(named(h, "tool_switcher_face"));
    }

    ToolSwitcherTestAccess::show_picker(h.widget());
    lv_obj_t* list = ToolSwitcherTestAccess::picker_list(h.widget());
    REQUIRE(list != nullptr);
    REQUIRE(lv_obj_get_child_count(list) == 4);
    lv_obj_t* temp = lv_obj_find_by_name(lv_obj_get_child(list, 1), "tool_switcher_seg_sub");
    REQUIRE(temp != nullptr);
    CHECK(std::string(lv_label_get_text(temp)) == "215°C");
    apply_theme();
    // The band's fill follows the head's own colour subject, shown exactly
    // when the head's filament colour is known.
    int known = 0;
    for (int i = 0; i < 4; ++i) {
        CAPTURE(i);
        const std::string seg = "tool_switcher_seg_" + std::to_string(i);
        lv_obj_t* cell = lv_obj_get_child(list, i);
        lv_obj_t* fill = lv_obj_find_by_name(cell, "tool_switcher_band_fill");
        REQUIRE(fill != nullptr);
        const bool has_color = published_int(seg + "_has_color") != 0;
        CHECK(lv_obj_is_hidden(fill) != has_color);
        if (has_color) {
            ++known;
            CHECK((lv_color_to_u32(lv_obj_get_style_bg_color(fill, LV_PART_MAIN)) & 0xFFFFFF) ==
                  (color_of(seg + "_color") & 0xFFFFFF));
            check_label(cell);
        }
    }
    CHECK(known > 0);
    ToolSwitcherTestAccess::hide_picker(h.widget());
    process_lvgl(30);
}

TEST_CASE_METHOD(LVGLUITestFixture, "tool_switcher: spools on the bed block every head and Park",
                 "[tool_switcher][1784]") {
    ToolChangerRig rig(4);
    PanelWidgetHarness<ToolSwitcherWidget> h(test_screen(), "tool_switcher", state());
    process_lvgl(30);
    resize_content(h, 600, 60);
    process_lvgl(30);
    REQUIRE(mode() == static_cast<int>(ToolSwitcherMode::RailWithActions));
    lv_obj_t* seg = named(h, "tool_switcher_seg_1");
    lv_obj_t* park = named(h, "tool_switcher_rail_park_btn_3");
    REQUIRE(shown(named(h, "tool_switcher_rail_park_3")));
    REQUIRE_FALSE(lv_obj_has_state(seg, LV_STATE_DISABLED));
    REQUIRE_FALSE(lv_obj_has_state(park, LV_STATE_DISABLED));

    state().print_state().set_spool_latch(true);
    process_lvgl(30);
    CHECK(lv_obj_has_state(seg, LV_STATE_DISABLED));
    CHECK(lv_obj_has_state(park, LV_STATE_DISABLED));
    CHECK(lv_obj_has_state(named(h, "tool_switcher_face"), LV_STATE_DISABLED));

    // A tap that reaches them anyway is refused, and says why.
    tap(seg);
    tap(park);
    CHECK(rig.backend->change_tool_calls == 0);
    CHECK(rig.backend->park_calls == 0);
    REQUIRE(rig.warnings.size() == 2);
    for (const std::string& w : rig.warnings) {
        CHECK(w.find(lv_tr(spool_latch_message())) != std::string::npos);
    }

    // The sheet's head rows too.
    ToolSwitcherTestAccess::show_picker(h.widget());
    Sheet sheet = open_sheet(h.widget());
    REQUIRE_FALSE(sheet.rows.empty());
    for (lv_obj_t* row : sheet.rows) {
        CHECK(lv_obj_has_state(row, LV_STATE_DISABLED));
    }
    ToolSwitcherTestAccess::hide_picker(h.widget());
    process_lvgl(30);

    state().print_state().set_spool_latch(false);
    process_lvgl(30);
}

TEST_CASE_METHOD(LVGLUITestFixture,
                 "tool_switcher: a paused print still lets a head change through its confirmation",
                 "[tool_switcher][1784]") {
    ToolChangerRig rig(4);
    PanelWidgetHarness<ToolSwitcherWidget> h(test_screen(), "tool_switcher", state());
    process_lvgl(30);
    resize_content(h, 600, 60);
    process_lvgl(30);
    REQUIRE(mode() == static_cast<int>(ToolSwitcherMode::RailWithActions));
    lv_obj_t* seg = named(h, "tool_switcher_seg_1");
    lv_obj_t* park = named(h, "tool_switcher_rail_park_btn_3");
    helix::test::set_wire_state(state(), PrintJobState::PAUSED);
    process_lvgl(30);
    REQUIRE(ModalStack::instance().empty());

    SECTION("a head is offered, behind the paused-change confirmation") {
        CHECK_FALSE(lv_obj_has_state(seg, LV_STATE_DISABLED));
        CHECK_FALSE(lv_obj_has_state(named(h, "tool_switcher_face"), LV_STATE_DISABLED));
        tap(seg);
        process_lvgl(30);
        CHECK_FALSE(ModalStack::instance().empty());
        CHECK(rig.backend->change_tool_calls == 0);
        CHECK(rig.warnings.empty());
    }
    SECTION("Park is not: resuming with the head docked prints nothing") {
        CHECK(lv_obj_has_state(park, LV_STATE_DISABLED));
        tap(park);
        CHECK(rig.backend->park_calls == 0);
        REQUIRE(rig.warnings.size() == 1);
        CHECK(rig.warnings[0].find("Cannot park while a print is active") != std::string::npos);
    }
    SECTION("spools on the bed refuse the head change as well") {
        state().print_state().set_spool_latch(true);
        process_lvgl(30);
        CHECK(lv_obj_has_state(seg, LV_STATE_DISABLED));
        tap(seg);
        process_lvgl(30);
        CHECK(ModalStack::instance().empty());
        CHECK(rig.backend->change_tool_calls == 0);
        REQUIRE(rig.warnings.size() == 1);
        CHECK(rig.warnings[0].find(lv_tr(spool_latch_message())) != std::string::npos);
        state().print_state().set_spool_latch(false);
        process_lvgl(30);
    }
    helix::test::set_wire_state(state(), PrintJobState::STANDBY);
    process_lvgl(30);
}

TEST_CASE_METHOD(LVGLUITestFixture,
                 "tool_switcher: the picker reaches every head where the rail cannot",
                 "[tool_switcher][1784]") {
    constexpr int kHeads = ToolSwitcherWidget::kMaxRailHeads + 2;
    ToolChangerRig rig(kHeads);
    map_heads_to_lanes(kHeads);
    PanelWidgetHarness<ToolSwitcherWidget> h(test_screen(), "tool_switcher", state());
    process_lvgl(30);
    h.resize(2, 2, 160, 60);
    process_lvgl(30);

    // More heads than the rail draws: the face, and no rail cells behind it.
    CHECK(mode() >= static_cast<int>(ToolSwitcherMode::Pair));
    lv_obj_t* rail = named(h, "tool_switcher_rail");
    REQUIRE(rail != nullptr);
    CHECK(lv_obj_get_child_count(rail) == 0);

    // The picker has a cell for every head, the last one named for its head.
    ToolSwitcherTestAccess::show_picker(h.widget());
    lv_obj_t* list = ToolSwitcherTestAccess::picker_list(h.widget());
    REQUIRE(list != nullptr);
    CHECK(lv_obj_get_child_count(list) == static_cast<uint32_t>(kHeads));
    const std::string last = "tool_picker_cell_" + std::to_string(kHeads - 1);
    CHECK(lv_obj_find_by_name(list, last.c_str()) != nullptr);
    // Its number in the printer's numbering is on one of its two lines,
    // whichever form they read in.
    const std::string seg = "tool_switcher_seg_" + std::to_string(kHeads - 1);
    lv_subject_t* label = lv_xml_get_subject(nullptr, (seg + "_pick").c_str());
    lv_subject_t* sub = lv_xml_get_subject(nullptr, (seg + "_pick_sub").c_str());
    REQUIRE(label != nullptr);
    REQUIRE(sub != nullptr);
    const std::string text =
        std::string(lv_subject_get_string(label)) + " " + lv_subject_get_string(sub);
    const std::string number = ui::active_head_label(
        ui::ToolHeadsModel::instance().head_identity(kHeads - 1), ui::ToolLabelForm::Short);
    REQUIRE_FALSE(number.empty());
    CHECK(text.find(number) != std::string::npos);
    ToolSwitcherTestAccess::hide_picker(h.widget());
    process_lvgl(30);
}

namespace {

lv_area_t coords_of(lv_obj_t* obj) {
    lv_area_t a;
    lv_obj_get_coords(obj, &a);
    return a;
}

} // namespace

TEST_CASE_METHOD(LVGLUITestFixture,
                 "tool_switcher: a stacked Pair puts a finger-sized Park under the face",
                 "[tool_switcher][1784]") {
    ToolChangerRig rig(5);
    PanelWidgetHarness<ToolSwitcherWidget> h(test_screen(), "tool_switcher", state());
    process_lvgl(30);
    const int floor = resolve_px("touch_target_min", 48);

    // 95x211 is the 1x2 content box at 800x480: too narrow for a rail of five.
    resize_content(h, 95, 211);
    process_lvgl(30);
    REQUIRE(mode() == static_cast<int>(ToolSwitcherMode::Pair));
    REQUIRE(lv_subject_get_int(lv_xml_get_subject(nullptr, "tool_switcher_rows")) == 2);
    lv_obj_update_layout(h.root());

    const lv_area_t tile = coords_of(h.root());
    const lv_area_t face = coords_of(named(h, "tool_switcher_face"));
    lv_obj_t* park_btn = named(h, "tool_switcher_face_park_btn");
    REQUIRE(shown(named(h, "tool_switcher_face_park")));
    const lv_area_t park = coords_of(park_btn);
    CAPTURE(face.x1, face.y1, face.x2, face.y2, park.x1, park.y1, park.x2, park.y2);
    CHECK(lv_obj_get_width(park_btn) >= floor);
    CHECK(lv_obj_get_height(park_btn) >= floor);
    CHECK(park.x1 >= tile.x1);
    CHECK(park.x2 <= tile.x2);
    CHECK(park.y2 <= tile.y2);
    CHECK(park.y1 > face.y2);
    // Face and Park share the column's width.
    CHECK(lv_obj_get_width(named(h, "tool_switcher_face")) == lv_obj_get_width(park_btn));
}

TEST_CASE_METHOD(LVGLUITestFixture,
                 "tool_switcher: a temperature tick republishes the temperatures alone",
                 "[tool_switcher][1784]") {
    // Extruder temperatures notify several times a second per head; reading
    // every head's slot on each one holds the backend's mutex for nothing.
    ToolChangerRig rig(3);
    map_heads_to_lanes(3);
    state().temperature_state().init_extruders({"extruder", "extruder1", "extruder2"});
    process_lvgl(30);
    PanelWidgetHarness<ToolSwitcherWidget> h(test_screen(), "tool_switcher", state());
    process_lvgl(30);

    // A rail with its detail block.
    resize_content(h, 214, 211);
    process_lvgl(30);
    REQUIRE(published_int("tool_switcher_detail") == 1);
    REQUIRE(published_int("tool_switcher_detail_rows") >= 2);
    const std::string label = published("tool_switcher_seg_1_label");
    const int reads = rig.backend->slot_info_calls;

    state().update_from_status(nlohmann::json{{"extruder1", {{"temperature", 150.0}}}});
    process_lvgl(30);
    CHECK(published("tool_switcher_seg_1_temp") == "150°C");
    if (published_int("tool_switcher_label_form") == static_cast<int>(ui::ToolLabelForm::Short)) {
        CHECK(published("tool_switcher_seg_1_sub") == "150°C");
    }
    // Head 0 is mounted, so head 1 is the second detail row.
    CHECK(published("tool_switcher_detail_1_text").find("150°C") != std::string::npos);
    CHECK(published("tool_switcher_seg_1_label") == label);
    CHECK(rig.backend->slot_info_calls == reads);

    // The face's second line is the mounted head's temperature.
    h.resize(2, 2, 60, 60);
    process_lvgl(30);
    REQUIRE(published_int("tool_switcher_mode") == static_cast<int>(ToolSwitcherMode::Single));
    const int face_reads = rig.backend->slot_info_calls;
    state().update_from_status(nlohmann::json{{"extruder", {{"temperature", 200.0}}}});
    process_lvgl(30);
    CHECK(published("tool_switcher_face_sub") == "200°C");
    CHECK(rig.backend->slot_info_calls == face_reads);
}

// The feeder and the changer fault

namespace {

/// An eight-track strip one cell tall at 800x480, which holds eight cells of
/// 54 px: six heads, Park and the feeder.
constexpr int kStripW = 214 + 2 * 119;
constexpr int kStripH = 93;

int subject_value(const char* name) {
    return lv_subject_get_int(lv_xml_get_subject(nullptr, name));
}

} // namespace

TEST_CASE_METHOD(LVGLUITestFixture,
                 "tool_switcher: a backend with a feeder gets a feeder cell after Park",
                 "[tool_switcher][feeder]") {
    ToolChangerRig rig(6);
    const bool feeder = GENERATE(true, false);
    CAPTURE(feeder);
    rig.backend->has_feeder = feeder;
    PanelWidgetHarness<ToolSwitcherWidget> h(test_screen(), "tool_switcher", state());
    process_lvgl(30);
    resize_content(h, kStripW, kStripH);
    process_lvgl(30);

    REQUIRE(mode() == static_cast<int>(ToolSwitcherMode::RailWithActions));
    CHECK(subject_value("tool_switcher_cols") == (feeder ? 8 : 7));
    CHECK(subject_value("tool_switcher_cell_w") >= resolve_px("touch_target_min", 48));
    CHECK(shown(named(h, "tool_switcher_rail_park_5")));
    CHECK(shown(named(h, "tool_switcher_rail_feeder_5")) == feeder);
    // Only after the last head.
    CHECK_FALSE(shown(named(h, "tool_switcher_rail_feeder_4")));

    lv_obj_update_layout(h.root());
    if (feeder) {
        lv_obj_t* cell = named(h, "tool_switcher_rail_feeder_btn_5");
        REQUIRE(cell != nullptr);
        CHECK(lv_obj_get_width(cell) >= resolve_px("touch_target_min", 48));
        CHECK(lv_obj_get_height(cell) >= resolve_px("touch_target_min", 48));
    }
}

TEST_CASE_METHOD(LVGLUITestFixture,
                 "tool_switcher: a feeder tap opens a closed feeder and closes an open one",
                 "[tool_switcher][feeder]") {
    ToolChangerRig rig(6);
    rig.backend->has_feeder = true;
    PanelWidgetHarness<ToolSwitcherWidget> h(test_screen(), "tool_switcher", state());
    process_lvgl(30);
    resize_content(h, kStripW, kStripH);
    process_lvgl(30);
    lv_obj_t* cell = named(h, "tool_switcher_rail_feeder_btn_5");
    REQUIRE(shown(named(h, "tool_switcher_rail_feeder_5")));

    tap(cell);
    rig.backend->feeder_is_open = true;
    tap(cell);
    CHECK(rig.backend->feeder_requests == std::vector<bool>{true, false});
    CHECK(rig.warnings.empty());
    // A tap landing after the backend withdrew its feeder, before the cell hides.
    rig.backend->has_feeder = false;
    tap(cell);
    CHECK(rig.backend->feeder_requests.size() == 2);

    // The cell shows the state AmsState publishes: the open lock and the
    // filled look while open, the closed lock while closed.
    lv_subject_t* open = AmsState::instance().get_feeder_open_subject();
    lv_obj_t* closed_icon = lv_obj_find_by_name(cell, "tool_switcher_feeder_icon_closed");
    lv_obj_t* open_icon = lv_obj_find_by_name(cell, "tool_switcher_feeder_icon_open");
    REQUIRE(closed_icon != nullptr);
    REQUIRE(open_icon != nullptr);
    const uint32_t primary = lv_color_to_u32(theme_manager_get_color("primary"));
    lv_subject_set_int(open, 0);
    process_lvgl(30);
    CHECK(shown(closed_icon));
    CHECK_FALSE(shown(open_icon));
    CHECK(lv_obj_get_style_bg_opa(cell, LV_PART_MAIN) == LV_OPA_TRANSP);
    lv_subject_set_int(open, 1);
    process_lvgl(30);
    CHECK_FALSE(shown(closed_icon));
    CHECK(shown(open_icon));
    CHECK(lv_obj_get_style_bg_opa(cell, LV_PART_MAIN) == LV_OPA_COVER);
    CHECK(lv_color_to_u32(lv_obj_get_style_bg_color(cell, LV_PART_MAIN)) == primary);
    lv_subject_set_int(open, 0);
}

TEST_CASE_METHOD(LVGLUITestFixture,
                 "tool_switcher: the feeder is refused while a print holds the machine",
                 "[tool_switcher][feeder]") {
    ToolChangerRig rig(6);
    rig.backend->has_feeder = true;
    helix::test::set_wire_state(state(), PrintJobState::PRINTING);
    PanelWidgetHarness<ToolSwitcherWidget> h(test_screen(), "tool_switcher", state());
    process_lvgl(30);
    resize_content(h, kStripW, kStripH);
    process_lvgl(30);
    lv_obj_t* cell = named(h, "tool_switcher_rail_feeder_btn_5");
    REQUIRE(cell != nullptr);
    CHECK(lv_obj_has_state(cell, LV_STATE_DISABLED));

    // A tap that lands before the binding catches up is refused with a reason.
    tap(cell);
    CHECK(rig.backend->feeder_requests.empty());
    CHECK(rig.warnings.size() == 1);
    helix::test::set_wire_state(state(), PrintJobState::STANDBY);
    process_lvgl(30);
}

TEST_CASE_METHOD(LVGLUITestFixture,
                 "tool_switcher: a changer fault marks every head but the mounted one",
                 "[tool_switcher][band]") {
    ToolChangerRig rig(3);
    // A machine whose heads dock, against a shared toolhead whose filament
    // system errors: only the first has heads that can be out of place, and only
    // when the error is about the changer rather than a lane.
    const auto [docked_heads, changer_error] =
        GENERATE(std::pair{true, true}, std::pair{false, false}, std::pair{true, false});
    CAPTURE(docked_heads, changer_error);
    rig.backend->heads_dock = docked_heads;
    rig.backend->carriage_fault = changer_error;
    REQUIRE(rig.backend->carriage_can_be_empty() == docked_heads);
    PanelWidgetHarness<ToolSwitcherWidget> h(test_screen(), "tool_switcher", state());
    process_lvgl(30);
    resize_content(h, 214, 93);
    process_lvgl(30);
    REQUIRE(ToolState::instance().active_tool_index() == 0);
    auto state_of = [](int i) {
        return subject_value(("tool_switcher_seg_" + std::to_string(i) + "_state").c_str());
    };
    using S = ToolSwitcherCellState;
    CHECK(state_of(0) == static_cast<int>(S::Mounted));
    CHECK(state_of(1) == static_cast<int>(S::Idle));

    lv_subject_set_int(AmsState::instance().get_ams_action_subject(),
                       static_cast<int>(AmsAction::ERROR));
    process_lvgl(30);
    const S others = changer_error ? S::Fault : S::Idle;
    CHECK(state_of(0) == static_cast<int>(S::Mounted));
    CHECK(state_of(1) == static_cast<int>(others));
    CHECK(state_of(2) == static_cast<int>(others));

    // The faulted cell fills its text area red and rules it off from the band
    // in the cell's own background, so a red band still reads.
    lv_obj_t* area = lv_obj_find_by_name(named(h, "tool_switcher_seg_1"), "tool_switcher_seg_text");
    REQUIRE(area != nullptr);
    const uint32_t danger = lv_color_to_u32(theme_manager_get_color("danger"));
    const bool red = lv_obj_get_style_bg_opa(area, LV_PART_MAIN) == LV_OPA_COVER &&
                     lv_color_to_u32(lv_obj_get_style_bg_color(area, LV_PART_MAIN)) == danger;
    CHECK(red == changer_error);
    if (changer_error) {
        CHECK(lv_obj_get_style_border_width(area, LV_PART_MAIN) == 2);
        CHECK(lv_obj_get_style_border_side(area, LV_PART_MAIN) == LV_BORDER_SIDE_BOTTOM);
        CHECK(lv_color_to_u32(lv_obj_get_style_border_color(area, LV_PART_MAIN)) ==
              lv_color_to_u32(theme_manager_get_color("elevated_bg")));
    }
    lv_obj_t* mounted_area =
        lv_obj_find_by_name(named(h, "tool_switcher_seg_0"), "tool_switcher_seg_text");
    CHECK(lv_obj_get_style_bg_opa(mounted_area, LV_PART_MAIN) == LV_OPA_TRANSP);

    lv_subject_set_int(AmsState::instance().get_ams_action_subject(),
                       static_cast<int>(AmsAction::IDLE));
    process_lvgl(30);
    CHECK(state_of(1) == static_cast<int>(S::Idle));
}

// Physical heads only: lanes are chosen in the filament panel

TEST_CASE_METHOD(LVGLUITestFixture,
                 "tool_switcher: a hub-fed rig draws one segment per physical head, not per lane",
                 "[tool_switcher][physical-heads]") {
    ToolChangerRig rig(7, 18);
    ToolState::instance().set_ams_topology(helix::test::make_hub_topology());
    REQUIRE(ToolState::instance().tool_count() == 18);
    PanelWidgetHarness<ToolSwitcherWidget> h(test_screen(), "tool_switcher", state());
    process_lvgl(30);
    resize_content(h, 600, 60);
    process_lvgl(30);

    CHECK(lv_subject_get_int(lv_xml_get_subject(nullptr, "tool_switcher_heads")) == 7);
    REQUIRE(mode() == static_cast<int>(ToolSwitcherMode::RailWithActions));
    lv_obj_update_layout(h.root());
    CHECK(shown(named(h, "tool_switcher_seg_6")));
    CHECK(named(h, "tool_switcher_seg_7") == nullptr);
    // The sixth head is numbered as a head and named by the lane a tap sends.
    const std::string seg5 =
        std::string(
            lv_subject_get_string(lv_xml_get_subject(nullptr, "tool_switcher_seg_5_label"))) +
        "|" + lv_subject_get_string(lv_xml_get_subject(nullptr, "tool_switcher_seg_5_sub"));
    CAPTURE(seg5);
    CHECK(seg5.find("T8") != std::string::npos);
    CHECK(seg5.find('9') == std::string::npos);

    SECTION("a head is mounted by its own lowest lane") {
        tap(named(h, "tool_switcher_seg_5"));
        process_lvgl(30);
        CHECK(rig.backend->change_tool_calls == 1);
        CHECK(rig.backend->last_tool == 8);
    }
    SECTION("a parked head is mounted by the lane already seated in it") {
        // A seat moving changes that lane's loaded state too, so the same sync
        // that pushes the topology bumps the slot version.
        ToolState::instance().set_ams_topology(helix::test::make_hub_topology(0, {0, 10}));
        AmsState::instance().bump_slots_version();
        process_lvgl(30);
        const std::string label =
            std::string(
                lv_subject_get_string(lv_xml_get_subject(nullptr, "tool_switcher_seg_5_label"))) +
            "|" + lv_subject_get_string(lv_xml_get_subject(nullptr, "tool_switcher_seg_5_sub"));
        CAPTURE(label);
        CHECK(label.find("T10") != std::string::npos);
        tap(named(h, "tool_switcher_seg_5"));
        process_lvgl(30);
        CHECK(rig.backend->change_tool_calls == 1);
        CHECK(rig.backend->last_tool == 10);
    }
    SECTION("a rebuilt tool list names the seated lane from its first draw") {
        // Two shape changes, the second carrying a seat. No slot bump: the
        // tool-list version alone has to draw the head right.
        ToolState::instance().set_ams_topology(helix::test::make_head_topology(7));
        process_lvgl(30);
        ToolState::instance().set_ams_topology(helix::test::make_hub_topology(0, {0, 10}));
        process_lvgl(30);
        const std::string label =
            std::string(
                lv_subject_get_string(lv_xml_get_subject(nullptr, "tool_switcher_seg_5_label"))) +
            "|" + lv_subject_get_string(lv_xml_get_subject(nullptr, "tool_switcher_seg_5_sub"));
        CAPTURE(label);
        CHECK(label.find("T10") != std::string::npos);
        tap(named(h, "tool_switcher_seg_5"));
        process_lvgl(30);
        CHECK(rig.backend->last_tool == 10);
    }
    SECTION("the head a lane is mounted on reads mounted, and its tap opens the sheet") {
        ToolState::instance().set_ams_topology(helix::test::make_hub_topology(9));
        process_lvgl(30);
        CHECK(lv_subject_get_int(lv_xml_get_subject(nullptr, "tool_switcher_seg_5_state")) ==
              static_cast<int>(ToolSwitcherCellState::Mounted));
        CHECK(lv_subject_get_int(lv_xml_get_subject(nullptr, "tool_switcher_seg_0_state")) ==
              static_cast<int>(ToolSwitcherCellState::Idle));
        tap(named(h, "tool_switcher_seg_5"));
        process_lvgl(30);
        CHECK(rig.backend->change_tool_calls == 0);
        CHECK(ToolSwitcherTestAccess::picker_list(h.widget()) != nullptr);
        ToolSwitcherTestAccess::hide_picker(h.widget());
        process_lvgl(30);
    }
}

TEST_CASE_METHOD(LVGLUITestFixture, "tool_switcher: the feeder state follows the backend",
                 "[tool_switcher][feeder]") {
    ToolChangerRig rig(2);
    rig.backend->has_feeder = true;
    lv_subject_t* open = AmsState::instance().get_feeder_open_subject();

    rig.backend->feeder_is_open = true;
    AmsState::instance().sync_from_backend();
    CHECK(lv_subject_get_int(open) == 1);

    rig.backend->feeder_is_open = false;
    AmsState::instance().sync_from_backend();
    CHECK(lv_subject_get_int(open) == 0);

    // A printer switch takes the backend away: its feeder is no one's.
    rig.backend->feeder_is_open = true;
    AmsState::instance().sync_from_backend();
    REQUIRE(lv_subject_get_int(open) == 1);
    rig.backend->stop();
    rig.backend = nullptr;
    AmsState::instance().clear_backends();
    CHECK(lv_subject_get_int(open) == 0);
}

TEST_CASE_METHOD(LVGLUITestFixture,
                 "tool_switcher: a multi-colour spool paints its split and finish through the "
                 "swatch painter",
                 "[tool_switcher][band][swatch]") {
    ToolChangerRig rig(3);
    map_heads_to_lanes(3);
    SlotInfo spool = rig.backend->get_slot_info(1);
    spool.color_rgb = 0xFF0000;
    spool.multi_color_hexes = "#FF0000,#00FF00,#0000FF";
    spool.material = "PLA Silk";
    REQUIRE(helix::test::apply_edit(*rig.backend, 1, spool).success());
    process_lvgl(30);
    PanelWidgetHarness<ToolSwitcherWidget> h(test_screen(), "tool_switcher", state());
    process_lvgl(30);
    resize_content(h, 214, 211);
    process_lvgl(30);
    REQUIRE(published_int("tool_switcher_detail") == 1);
    REQUIRE(published_int("tool_switcher_detail_rows") >= 2);

    // The rail segment's band: its colours split, its finish silk.
    lv_obj_t* band =
        lv_obj_find_by_name(named(h, "tool_switcher_seg_1"), "tool_switcher_band_fill");
    REQUIRE(band != nullptr);
    CHECK(ui::has_swatch_paint(band));
    CHECK(ui::swatch_paint_colors(band).size() == 3);
    CHECK(ui::swatch_paint_finish(band) == ui::SwatchFinish::Silk);
    // A single-colour head's band paints its one colour, plain.
    lv_obj_t* plain =
        lv_obj_find_by_name(named(h, "tool_switcher_seg_0"), "tool_switcher_band_fill");
    REQUIRE(plain != nullptr);
    CHECK(ui::has_swatch_paint(plain));
    CHECK(ui::swatch_paint_colors(plain).empty());

    // Head 0 is mounted, so head 1 is the second detail row: its dot splits too.
    lv_obj_t* dot = named(h, "tool_switcher_detail_dot_1");
    REQUIRE(dot != nullptr);
    lv_obj_t* disc = lv_obj_find_by_name(dot, "color_swatch_disc");
    REQUIRE(disc != nullptr);
    CHECK(ui::has_swatch_paint(disc));
    CHECK(ui::swatch_paint_colors(disc).size() == 3);

    // The face mounting head 1 carries the same split and finish.
    ToolState::instance().set_ams_topology(helix::test::make_head_topology(3, 1));
    h.resize(2, 2, 60, 60);
    process_lvgl(30);
    REQUIRE(published_int("tool_switcher_mode") == static_cast<int>(ToolSwitcherMode::Single));
    lv_obj_t* face_band =
        lv_obj_find_by_name(named(h, "tool_switcher_face"), "tool_switcher_band_fill");
    REQUIRE(face_band != nullptr);
    CHECK(ui::swatch_paint_colors(face_band).size() == 3);
    CHECK(ui::swatch_paint_finish(face_band) == ui::SwatchFinish::Silk);
}

// Every span the tile allows draws whole words

namespace {

/// The content boxes a tool switcher tile measures at every span it allows,
/// at 800x480 and at 480x320.
constexpr std::pair<int, int> kSpanBoxes[] = {
    {95, 93},  {155, 93},  {214, 93},  {274, 93},  {333, 93},  {393, 93},  {452, 93},
    {95, 152}, {155, 152}, {214, 152}, {274, 152}, {333, 152}, {393, 152}, {452, 152},
    {95, 211}, {155, 211}, {214, 211}, {274, 211}, {333, 211}, {393, 211}, {452, 211},
    {62, 56},  {104, 56},  {146, 56},  {188, 56},  {230, 56},  {272, 56},  {314, 56},
    {62, 95},  {104, 95},  {146, 95},  {188, 95},  {230, 95},  {272, 95},  {314, 95},
    {62, 134}, {104, 134}, {146, 134}, {188, 134}, {230, 134}, {272, 134}, {314, 134},
};

/// Whether @p label draws all of @p text: a label too narrow for it draws it
/// dotted, which is what lv_label_get_text() then returns.
bool draws_whole_text(lv_obj_t* label, const std::string& text) {
    return text == lv_label_get_text(label);
}

/// Whether @p obj and every ancestor are shown.
bool on_screen(lv_obj_t* obj) {
    for (; obj; obj = lv_obj_get_parent(obj)) {
        if (lv_obj_is_hidden(obj))
            return false;
    }
    return true;
}

/// Every shown detail line and band label in the tile draws its whole text.
void check_whole_words(PanelWidgetHarness<ToolSwitcherWidget>& h, int heads) {
    lv_obj_update_layout(lv_obj_get_screen(h.child("tool_switcher_rail_view")));
    const int rows = published_int("tool_switcher_detail_rows");
    // A block shows only with a line in it; the rail takes the box otherwise.
    if (published_int("tool_switcher_detail") == 1)
        CHECK(rows >= 1);
    for (int r = 0; r < rows && published_int("tool_switcher_detail") == 1; ++r) {
        CAPTURE(r);
        lv_obj_t* text = named(h, "tool_switcher_detail_text_" + std::to_string(r));
        REQUIRE(shown(text));
        const std::string want = published("tool_switcher_detail_" + std::to_string(r) + "_text");
        CAPTURE(want, lv_label_get_text(text));
        CHECK_FALSE(want.empty());
        CHECK(draws_whole_text(text, want));
    }
    for (int i = 0; i < heads; ++i) {
        lv_obj_t* seg = named(h, "tool_switcher_seg_" + std::to_string(i));
        lv_obj_t* band = seg ? lv_obj_find_by_name(seg, "tool_switcher_band_text") : nullptr;
        if (!band || !on_screen(band))
            continue;
        const std::string want = published("tool_switcher_seg_" + std::to_string(i) + "_material");
        CAPTURE(i, want, lv_label_get_text(band));
        CHECK(draws_whole_text(band, want));
    }
    lv_obj_t* face_band =
        lv_obj_find_by_name(named(h, "tool_switcher_face"), "tool_switcher_band_text");
    if (face_band && on_screen(face_band)) {
        const std::string want = published("tool_switcher_face_material");
        CAPTURE(want, lv_label_get_text(face_band));
        CHECK(draws_whole_text(face_band, want));
    }
}

} // namespace

TEST_CASE_METHOD(LVGLUITestFixture,
                 "tool_switcher: one head's detail line is never cut off mid-word at any span",
                 "[tool_switcher][sizes]") {
    ToolChangerRig rig(1);
    map_heads_to_lanes(1);
    state().temperature_state().init_extruders({"extruder"});
    process_lvgl(30);
    PanelWidgetHarness<ToolSwitcherWidget> h(test_screen(), "tool_switcher", state());
    process_lvgl(30);
    state().update_from_status(nlohmann::json{{"extruder", {{"temperature", 215.0}}}});
    process_lvgl(30);
    for (const auto& [w, hpx] : kSpanBoxes) {
        CAPTURE(w, hpx);
        resize_content(h, w, hpx);
        process_lvgl(30);
        check_whole_words(h, 1);
    }
    // The narrowest box the tile takes, tall: no form of the line fits, so the
    // rail fills the box instead of sitting over an empty block.
    resize_content(h, resolve_px("touch_target_min", 48), 211);
    process_lvgl(30);
    check_whole_words(h, 1);
    CHECK(published_int("tool_switcher_detail") == 0);
    CHECK(published_int("tool_switcher_rail_h") == 211);
}

TEST_CASE_METHOD(LVGLUITestFixture,
                 "tool_switcher: a long material name drops the band label rather than dotting it",
                 "[tool_switcher][sizes][band]") {
    ToolChangerRig rig(4);
    map_heads_to_lanes(4);
    SlotInfo spool = rig.backend->get_slot_info(1);
    spool.material = "Silk PLA";
    REQUIRE(helix::test::apply_edit(*rig.backend, 1, spool).success());
    state().temperature_state().init_extruders({"extruder", "extruder1", "extruder2", "extruder3"});
    process_lvgl(30);
    PanelWidgetHarness<ToolSwitcherWidget> h(test_screen(), "tool_switcher", state());
    process_lvgl(30);
    for (const auto& [w, hpx] : kSpanBoxes) {
        CAPTURE(w, hpx);
        resize_content(h, w, hpx);
        process_lvgl(30);
        check_whole_words(h, 4);
    }
    // A box whose cells are wide enough still names every material.
    resize_content(h, 452, 93);
    process_lvgl(30);
    REQUIRE(mode() <= static_cast<int>(ToolSwitcherMode::Rail));
    CHECK(published_int("tool_switcher_band_labelled") == 1);
}
