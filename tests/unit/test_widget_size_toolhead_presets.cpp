// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_widget_size_toolhead_presets.cpp
 * @brief The toolhead widget's preset slots on a 2x3 tile: what each slot shows, what a
 * tap sends, and the Dock tool slot on the machines that can dock a tool.
 *
 * Run with: ./build/bin/helix-tests "[widget_size][toolhead][presets]"
 */

#include "../test_helpers/afc_wire.h"
#include "../test_helpers/toolhead_widget_fixtures.h"
#include "../ui_test_utils.h"
#include "src/ui/panel_widgets/toolhead_widget.h"
#include "toolhead_preset_config_modal.h"

#include "../catch_amalgamated.hpp"

// ============================================================================
// Preset slots (a 2x3 tile)
// ============================================================================

namespace {

/// A 2x3 tile at the medium tier: two cells across, three down.
constexpr Box kTall{helix::test::kTileWideW, 3 * helix::test::kTileCellH + 12, SizeRung::Full};

struct PresetFixture : public PlateFixture {
    void build_tall(PanelWidgetHarness<ToolheadWidget>& h) {
        h.resize(2, 3, kTall.w, kTall.h);
        settle();
        REQUIRE(rung_subject() == static_cast<int>(SizeRung::Full));
        REQUIRE(subject_int("toolhead_show_presets") == 1);
        mock.clear_gcode_script_history();
    }
    void tap_slot(PanelWidgetHarness<ToolheadWidget>& h, int index) {
        const std::string name = "toolhead_preset_" + std::to_string(index);
        lv_obj_send_event(part(h, name.c_str()), LV_EVENT_CLICKED, nullptr);
        drain();
    }
    static json slots_config(std::initializer_list<json> entries) {
        json array = json::array();
        for (const auto& entry : entries)
            array.push_back(entry);
        return json{{"presets", array}};
    }
};

} // namespace

TEST_CASE_METHOD(PresetFixture, "toolhead presets: a 2x3 shows the row, a 2x2 does not",
                 "[widget_size][toolhead][presets]") {
    PanelWidgetHarness<ToolheadWidget> h(test_screen(), "toolhead", state());
    build_tall(h);
    CHECK(shown(part(h, "toolhead_presets")));
    CHECK(shown(part(h, "toolhead_lift_line")));
    for (int i = 0; i < 3; ++i) {
        INFO("preset " << i);
        const std::string name = "toolhead_preset_" + std::to_string(i) + "_label";
        CHECK_FALSE(subject_text(name.c_str()).empty());
    }
    CHECK(subject_text("toolhead_preset_0_label") != subject_text("toolhead_preset_1_label"));
    CHECK(subject_text("toolhead_preset_1_label") != subject_text("toolhead_preset_2_label"));
    CHECK(subject_text("toolhead_preset_0_label") != subject_text("toolhead_preset_2_label"));
    // The row sits below the plate, and the plate still spans the tile.
    lv_obj_update_layout(part(h, "toolhead_plate"));
    lv_area_t plate;
    lv_area_t row;
    lv_obj_get_coords(part(h, "toolhead_plate"), &plate);
    lv_obj_get_coords(part(h, "toolhead_presets"), &row);
    CHECK(row.y1 > plate.y2);
    lv_area_t tile;
    lv_obj_get_coords(h.root(), &tile);
    CHECK(row.y2 <= tile.y2);

    h.resize(2, 2, kFull.w, kFull.h);
    settle();
    CHECK(subject_int("toolhead_show_presets") == 0);
    CHECK_FALSE(shown(part(h, "toolhead_presets")));
    CHECK_FALSE(shown(part(h, "toolhead_lift_line")));
}

TEST_CASE_METHOD(PresetFixture, "toolhead presets: a position lifts off the plate first",
                 "[widget_size][toolhead][presets]") {
    PanelWidgetHarness<ToolheadWidget> h(test_screen(), "toolhead", state());
    build_tall(h);
    // From Z 0.2 with nothing on the bed the move rises to the 5mm clearance.
    CHECK(subject_text("toolhead_lift_text").find("will lift to 5mm") != std::string::npos);

    tap_slot(h, 0);
    const std::string scripts = all_scripts();
    INFO(scripts);
    const auto lift = scripts.find("Z5");
    REQUIRE(lift != std::string::npos);
    CHECK(xy_moves() == 1);
    CHECK_FALSE(get_global_motion_panel().is_visible());
}

TEST_CASE_METHOD(PresetFixture, "toolhead presets: a part too tall to clear is announced",
                 "[widget_size][toolhead][presets]") {
    PanelWidgetHarness<ToolheadWidget> h(test_screen(), "toolhead", state());
    build_tall(h);
    // Z travel is 200mm; a 199.5mm part leaves under 1mm above it.
    bed->put(true, 199.5);
    drain();
    CHECK(subject_text("toolhead_lift_text") == part_too_tall_text());
}

TEST_CASE_METHOD(PresetFixture, "toolhead presets: Z down never ends below a part on the bed",
                 "[widget_size][toolhead][presets]") {
    PanelWidgetHarness<ToolheadWidget> h(
        test_screen(),
        HarnessConfig{slots_config(
            {json{{"kind", "z_down"}}, json{{"kind", "z_up"}}, json{{"kind", "empty"}}})},
        "toolhead", state());
    set_position(10000, 10000, 2000);
    bed->put(true, 38.0);
    drain();
    build_tall(h);
    CHECK(subject_text("toolhead_preset_0_label") == "Z -10");
    CHECK(subject_int("toolhead_preset_2_state") == 0);
    CHECK_FALSE(shown(part(h, "toolhead_preset_2")));

    tap_slot(h, 0);
    INFO(all_scripts());
    CHECK(all_scripts().find("Z43") != std::string::npos);
    CHECK(xy_moves() == 0);
}

TEST_CASE_METHOD(PresetFixture, "toolhead presets: Z down that would end below Z 0 is refused",
                 "[widget_size][toolhead][presets][z-floor]") {
    PanelWidgetHarness<ToolheadWidget> h(test_screen(),
                                         HarnessConfig{slots_config({json{{"kind", "z_down"}}})},
                                         "toolhead", state());
    // position_min -5: Klipper would take the nozzle 5mm into the bed.
    state().update_from_status(
        {{"toolhead", {{"axis_minimum", {0, 0, -5, 0}}, {"axis_maximum", {250, 250, 200, 0}}}}});
    set_position(10000, 10000, 500);
    build_tall(h);
    std::vector<std::string> warnings;
    helix::ui::set_test_notification_warning_hook(
        [&warnings](const std::string& msg) { warnings.push_back(msg); });

    tap_slot(h, 0);
    INFO(all_scripts());
    CHECK(all_scripts().find(" Z") == std::string::npos);
    REQUIRE(warnings.size() == 1);
    CHECK(warnings[0].find("below 0") != std::string::npos);

    // From Z 15 the same step lands at Z 5.
    set_position(10000, 10000, 1500);
    tap_slot(h, 0);
    CHECK(all_scripts().find("Z5") != std::string::npos);

    // Something else raises the head to 30: the step starts from the report, not from 5.
    set_position(10000, 10000, 3000);
    tap_slot(h, 0);
    INFO(all_scripts());
    CHECK(all_scripts().find("Z20") != std::string::npos);
    CHECK(warnings.size() == 1);
    helix::ui::set_test_notification_warning_hook(nullptr);
}

TEST_CASE_METHOD(PresetFixture, "toolhead presets: Z down judges the floor in G-code Z",
                 "[widget_size][toolhead][presets][z-floor]") {
    PanelWidgetHarness<ToolheadWidget> h(test_screen(),
                                         HarnessConfig{slots_config({json{{"kind", "z_down"}}})},
                                         "toolhead", state());
    state().update_from_status(
        {{"toolhead", {{"axis_minimum", {0, 0, -5, 0}}, {"axis_maximum", {250, 250, 200, 0}}}}});
    // The toolhead reads 15 (offset and mesh included); G-code Z is 5.
    set_position(10000, 10000, 1500);
    lv_subject_set_int(motion().get_gcode_position_z_subject(), 500);
    drain();
    build_tall(h);
    std::vector<std::string> warnings;
    helix::ui::set_test_notification_warning_hook(
        [&warnings](const std::string& msg) { warnings.push_back(msg); });
    tap_slot(h, 0);
    helix::ui::set_test_notification_warning_hook(nullptr);
    INFO(all_scripts());
    REQUIRE(warnings.size() == 1);
    CHECK(warnings[0].find("below 0") != std::string::npos);
}

TEST_CASE_METHOD(PresetFixture, "toolhead presets: a G-code offset change drops the counted Z",
                 "[widget_size][toolhead][presets][z-floor]") {
    PanelWidgetHarness<ToolheadWidget> h(test_screen(),
                                         HarnessConfig{slots_config({json{{"kind", "z_down"}}})},
                                         "toolhead", state());
    set_position(10000, 10000, 1500);
    build_tall(h);
    std::vector<std::string> warnings;
    helix::ui::set_test_notification_warning_hook(
        [&warnings](const std::string& msg) { warnings.push_back(msg); });
    tap_slot(h, 0); // to Z 5, not yet reported
    // The offset moves every reported Z: the next step starts from the report, 15.
    lv_subject_set_int(motion().get_gcode_z_offset_subject(), 50);
    drain();
    tap_slot(h, 0);
    helix::ui::set_test_notification_warning_hook(nullptr);
    INFO(all_scripts());
    CHECK(warnings.empty());
}

TEST_CASE_METHOD(PresetFixture, "toolhead presets: Z up adds the step to the current height",
                 "[widget_size][toolhead][presets]") {
    PanelWidgetHarness<ToolheadWidget> h(
        test_screen(), HarnessConfig{slots_config({json{{"kind", "z_up"}}})}, "toolhead", state());
    set_position(10000, 10000, 2000);
    build_tall(h);
    tap_slot(h, 0);
    INFO(all_scripts());
    // Relative: an absolute target from a stale-low Z would descend.
    CHECK(all_scripts().find("G91") != std::string::npos);
    CHECK(all_scripts().find("Z10") != std::string::npos);
}

TEST_CASE_METHOD(PresetFixture, "toolhead presets: unhomed, the moving slots are inert",
                 "[widget_size][toolhead][presets]") {
    PanelWidgetHarness<ToolheadWidget> h(test_screen(), "toolhead", state());
    build_tall(h);
    set_homed("");
    settle();
    mock.clear_gcode_script_history();
    for (int i = 0; i < 3; ++i) {
        const std::string name = "toolhead_preset_" + std::to_string(i);
        INFO(name);
        CHECK(lv_obj_has_state(part(h, name.c_str()), LV_STATE_DISABLED));
        tap_slot(h, i);
    }
    CHECK(all_scripts().empty());
    CHECK_FALSE(get_global_motion_panel().is_visible());
}

TEST_CASE_METHOD(PresetFixture, "toolhead presets: the gear's picker changes a slot",
                 "[widget_size][toolhead][presets]") {
    PanelWidgetHarness<ToolheadWidget> h(test_screen(), "toolhead", state());
    build_tall(h);
    REQUIRE(h.widget().has_edit_configure());
    h.widget().on_edit_configure();
    ToolheadPresetConfigModal* modal = h.widget().preset_config_modal();
    REQUIRE(modal != nullptr);
    REQUIRE(modal->is_visible());

    modal->select_slot(2);
    // The choices run nine positions, Park, Z up, Z down, Macro, Empty.
    const auto choices = ToolheadPresetConfigModal::choices(false);
    REQUIRE(choices.size() == 14);
    REQUIRE(choices[10].kind == ToolheadPresetSlot::Kind::ZUp);
    modal->pick_choice(10);
    drain();
    CHECK(h.widget().preset_slots()[2].kind == ToolheadPresetSlot::Kind::ZUp);
    CHECK(subject_text("toolhead_preset_2_label") == "Z +10");

    // Macro opens the macro list; a macro picked there fills the slot.
    modal->select_slot(0);
    modal->pick_choice(12);
    CHECK(modal->showing_macros());
    CHECK(h.widget().preset_slots()[0].kind == ToolheadPresetSlot::Kind::Position);
    modal->pick_macro("CLEAN_NOZZLE");
    drain();
    CHECK_FALSE(modal->showing_macros());
    CHECK(h.widget().preset_slots()[0].kind == ToolheadPresetSlot::Kind::Macro);
    CHECK(h.widget().preset_slots()[0].macro == "CLEAN_NOZZLE");
    CHECK(subject_int("toolhead_preset_0_state") == 2);
    modal->hide();
    drain();
}

TEST_CASE_METHOD(PresetFixture, "toolhead presets: detaching the widget closes its picker",
                 "[widget_size][toolhead][presets]") {
    PanelWidgetHarness<ToolheadWidget> h(test_screen(), "toolhead", state());
    build_tall(h);
    h.widget().on_edit_configure();
    REQUIRE(h.widget().preset_config_modal() != nullptr);
    REQUIRE(h.widget().preset_config_modal()->is_visible());

    h.widget().detach();
    drain();
    CHECK(h.widget().preset_config_modal() == nullptr);
}

TEST_CASE_METHOD(PresetFixture, "toolhead plate: the Move-here chip fits the plate at every rung",
                 "[widget_size][toolhead][interactive]") {
    PanelWidgetHarness<ToolheadWidget> h(test_screen(), "toolhead", state());
    for (const Box& box : {kWide, kFull, kTall}) {
        INFO(box.w << "x" << box.h);
        h.resize(2, 2, box.w, box.h);
        settle();
        REQUIRE(subject_int("toolhead_show_plate") == 1);
        tap_plate(h, plate_centre(h));
        REQUIRE(subject_int("toolhead_ghost_active") == 1);
        lv_obj_t* chip = part(h, "toolhead_ghost_chip");
        lv_obj_update_layout(chip);
        CHECK(lv_obj_get_width(chip) <= lv_obj_get_width(part(h, "toolhead_plate")));
        h.widget().clear_ghost();
        drain();
    }
    // The wide tile's half-width plate takes the chip without its label.
    h.resize(2, 1, kWide.w, kWide.h);
    settle();
    CHECK(subject_int("toolhead_chip_icon_only") == 1);
    h.resize(2, 2, kFull.w, kFull.h);
    settle();
    CHECK(subject_int("toolhead_chip_icon_only") == 0);
}

// ---- Dock tool (#2179) ----

namespace {

/// A tool changer with head 0 mounted.
std::unique_ptr<GateBackend> make_dock_backend() {
    return std::make_unique<GateBackend>(3);
}

} // namespace

TEST_CASE_METHOD(PresetFixture,
                 "toolhead presets: the default third slot becomes Dock tool when the backend "
                 "arrives after the widget",
                 "[widget_size][toolhead][presets][dock]") {
    ToolChangerRig rig(3);
    rig.backend = nullptr;
    AmsState::instance().clear_backends();
    REQUIRE(AmsState::instance().get_backend() == nullptr);

    PanelWidgetHarness<ToolheadWidget> h(test_screen(), "toolhead", state());
    build_tall(h);
    CHECK(subject_text("toolhead_preset_2_label") == "Park");
    CHECK(h.widget().preset_slots()[2].kind == ToolheadPresetSlot::Kind::Park);

    auto owned = make_dock_backend();
    GateBackend* backend = owned.get();
    AmsState::instance().set_backend(std::move(owned));
    drain();
    REQUIRE(AmsState::instance().get_backend() == backend);
    CHECK(subject_text("toolhead_preset_2_label") == "Dock tool");
    CHECK(subject_int("toolhead_preset_2_state") == 2);
    CHECK(h.widget().preset_slots()[2].kind == ToolheadPresetSlot::Kind::DockTool);

    // The backend leaving puts the default back.
    AmsState::instance().clear_backends();
    drain();
    CHECK(subject_text("toolhead_preset_2_label") == "Park");
}

TEST_CASE_METHOD(PresetFixture, "toolhead presets: a saved Park stays Park on a docking machine",
                 "[widget_size][toolhead][presets][dock]") {
    ToolChangerRig rig(3);
    PanelWidgetHarness<ToolheadWidget> h(
        test_screen(),
        HarnessConfig{slots_config({json{{"kind", "position"}, {"position", "front"}},
                                    json{{"kind", "position"}, {"position", "center"}},
                                    json{{"kind", "park"}}})},
        "toolhead", state());
    build_tall(h);
    CHECK(h.widget().preset_slots()[2].kind == ToolheadPresetSlot::Kind::Park);
    CHECK(subject_text("toolhead_preset_2_label") == "Park");
}

TEST_CASE_METHOD(PresetFixture, "toolhead presets: tapping Dock tool parks the mounted tool",
                 "[widget_size][toolhead][presets][dock]") {
    ToolChangerRig rig(3);
    PanelWidgetHarness<ToolheadWidget> h(test_screen(), "toolhead", state());
    build_tall(h);
    REQUIRE(h.widget().preset_slots()[2].kind == ToolheadPresetSlot::Kind::DockTool);
    REQUIRE(ToolState::instance().active_tool_index() == 0);

    tap_slot(h, 2);
    CHECK(rig.backend->park_calls == 1);
    // Never raw gcode: the backend owns the command.
    CHECK(all_scripts().empty());
    CHECK(rig.warnings.empty());
    CHECK(rig.errors.empty());
}

TEST_CASE_METHOD(PresetFixture, "toolhead presets: Dock tool is refused while printing",
                 "[widget_size][toolhead][presets][dock]") {
    ToolChangerRig rig(3);
    PanelWidgetHarness<ToolheadWidget> h(test_screen(), "toolhead", state());
    build_tall(h);
    helix::test::set_wire_state(state(), PrintJobState::PRINTING);
    drain();
    REQUIRE(h.widget().preset_slots()[2].kind == ToolheadPresetSlot::Kind::DockTool);

    tap_slot(h, 2);
    CHECK(rig.backend->park_calls == 0);
    CHECK(all_scripts().empty());
    REQUIRE(rig.warnings.size() == 1);
    CHECK(rig.warnings[0].find("Cannot park while a print is active") != std::string::npos);
}

TEST_CASE_METHOD(PresetFixture, "toolhead presets: Dock tool with nothing mounted says so",
                 "[widget_size][toolhead][presets][dock]") {
    ToolChangerRig rig(3);
    std::vector<std::string> infos;
    helix::ui::set_test_notification_info_hook(
        [&infos](const std::string& msg) { infos.push_back(msg); });
    PanelWidgetHarness<ToolheadWidget> h(test_screen(), "toolhead", state());
    build_tall(h);
    ToolChangerRig::unmount();
    drain();
    REQUIRE(ToolState::instance().active_tool_index() < 0);

    tap_slot(h, 2);
    helix::ui::set_test_notification_info_hook(nullptr);
    CHECK(rig.backend->park_calls == 0);
    CHECK(all_scripts().empty());
    REQUIRE(infos.size() == 1);
    CHECK(infos[0] == "No tool is mounted");
}

TEST_CASE_METHOD(PresetFixture,
                 "toolhead presets: a saved Dock tool on a machine that cannot dock is inert",
                 "[widget_size][toolhead][presets][dock]") {
    ToolChangerRig rig(3);
    rig.backend->can_park = false;
    PanelWidgetHarness<ToolheadWidget> h(
        test_screen(),
        HarnessConfig{slots_config({json{{"kind", "position"}, {"position", "front"}},
                                    json{{"kind", "position"}, {"position", "center"}},
                                    json{{"kind", "tool_park"}}})},
        "toolhead", state());
    build_tall(h);
    REQUIRE(h.widget().preset_slots()[2].kind == ToolheadPresetSlot::Kind::DockTool);
    CHECK(subject_int("toolhead_preset_2_state") == 0);
    CHECK_FALSE(shown(part(h, "toolhead_preset_2")));

    tap_slot(h, 2);
    CHECK(rig.backend->park_calls == 0);
    CHECK(all_scripts().empty());
}

TEST_CASE_METHOD(PresetFixture, "toolhead presets: Dock tool unmounts a tool changer's tool",
                 "[widget_size][toolhead][presets][dock]") {
    ToolChangerRig rig(4);
    rig.backend = nullptr;
    helix::test::RegisteredBackend<helix::test::ToolChangerHelper> tc(4);
    (*tc).feed_status("ready", 0);
    ToolState::instance().update_from_status({{"toolchanger", {{"tool_number", 0}}}});
    drain();

    PanelWidgetHarness<ToolheadWidget> h(test_screen(), "toolhead", state());
    build_tall(h);
    REQUIRE(h.widget().preset_slots()[2].kind == ToolheadPresetSlot::Kind::DockTool);
    REQUIRE((*tc).get_current_slot() == 0);

    tap_slot(h, 2);
    const auto& sent = (*tc).sent();
    CHECK(std::count(sent.begin(), sent.end(), "UNSELECT_TOOL") == 1);
    CHECK(all_scripts().empty());
}

TEST_CASE_METHOD(PresetFixture, "toolhead presets: Dock tool parks a U1's mounted head",
                 "[widget_size][toolhead][presets][dock][snapmaker]") {
    ToolChangerRig rig(4);
    rig.backend = nullptr;
    helix::test::RegisteredU1 u1;
    ToolState::instance().update_from_status({{"toolchanger", {{"tool_number", 0}}}});
    drain();

    PanelWidgetHarness<ToolheadWidget> h(test_screen(), "toolhead", state());
    build_tall(h);
    REQUIRE(h.widget().preset_slots()[2].kind == ToolheadPresetSlot::Kind::DockTool);
    REQUIRE((*u1).get_current_slot() == 0);

    tap_slot(h, 2);
    const auto sent = helix::test::sent_scripts((*u1).wire());
    CHECK(std::count(sent.begin(), sent.end(), "PARK_EXTRUDER") == 1);
    CHECK(all_scripts().empty());
}

TEST_CASE_METHOD(
    PresetFixture,
    "toolhead presets: Dock tool is the default on an AFC toolchanger, not on plain AFC",
    "[widget_size][toolhead][presets][dock]") {
    const bool toolchanger = GENERATE(true, false);
    INFO((toolchanger ? "AFC with a Toolchanger unit" : "AFC Box Turtle"));
    ToolChangerRig rig(4);
    rig.backend = nullptr;
    AmsState::instance().clear_backends();
    const helix::test::RegisteredAfc<> afc(toolchanger ? helix::test::afc_rig("afc_direct")
                                                       : helix::test::afc_boxturtle());
    drain();

    PanelWidgetHarness<ToolheadWidget> h(test_screen(), "toolhead", state());
    build_tall(h);
    CHECK(h.widget().preset_slots()[2].kind ==
          (toolchanger ? ToolheadPresetSlot::Kind::DockTool : ToolheadPresetSlot::Kind::Park));
    CHECK(subject_text("toolhead_preset_2_label") == (toolchanger ? "Dock tool" : "Park"));
    AmsState::instance().clear_backends();
}

TEST_CASE_METHOD(PresetFixture,
                 "toolhead presets: the default follows a backend that learns it can dock later",
                 "[widget_size][toolhead][presets][dock]") {
    ToolChangerRig rig(3);
    rig.backend->can_park = false;
    AmsState::instance().sync_from_backend();
    PanelWidgetHarness<ToolheadWidget> h(test_screen(), "toolhead", state());
    build_tall(h);
    REQUIRE(subject_text("toolhead_preset_2_label") == "Park");

    // The backend's units arrive in a status frame after it was registered: only the AMS data
    // revision moves.
    rig.backend->can_park = true;
    AmsState::instance().bump_data_revision();
    drain();
    CHECK(subject_text("toolhead_preset_2_label") == "Dock tool");
}

TEST_CASE_METHOD(PresetFixture,
                 "toolhead presets: Dock tool is disabled while a job holds the machine",
                 "[widget_size][toolhead][presets][dock]") {
    ToolChangerRig rig(3);
    PanelWidgetHarness<ToolheadWidget> h(test_screen(), "toolhead", state());
    build_tall(h);
    REQUIRE(subject_int("toolhead_preset_2_state") == 2);

    for (const PrintJobState job : {PrintJobState::PRINTING, PrintJobState::PAUSED}) {
        helix::test::set_wire_state(state(), job);
        drain();
        settle();
        INFO(static_cast<int>(job));
        CHECK(subject_int("toolhead_preset_2_state") == 1);
        CHECK(lv_obj_has_state(part(h, "toolhead_preset_2"), LV_STATE_DISABLED));
        CHECK(shown(part(h, "toolhead_preset_2")));
    }
    helix::test::set_wire_state(state(), PrintJobState::STANDBY);
    drain();
    settle();
    CHECK(subject_int("toolhead_preset_2_state") == 2);
}
