// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_widget_size_z_offset.cpp
 * @brief The z_offset widget draws what its ladder promises at each rung: which parts
 * carry HIDDEN, which text they show, and what its buttons send.
 *
 * Boxes are the pixel budgets measured on a live grid (55x54, 114x54, 55x113, 114x113 at
 * medium; 51x53 / 51x112 / 108x53 at large; 70x64 at micro). The decision is
 * z_offset_layout.h's; these tests pin its wiring to the real fonts and XML.
 */

#include "ui_modal.h"
#include "ui_print_tune_detail_overlay.h"
#include "ui_print_tune_overlay.h"
#include "ui_z_offset_indicator.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/panel_widget_size_harness.h"
#include "../test_helpers/printer_state_test_access.h"
#include "../test_helpers/scoped_breakpoint.h"
#include "../test_helpers/tile_boxes.h"
#include "app_globals.h"
#include "core/static_panel_registry.h"
#include "core/update_queue.h"
#include "moonraker_api.h"
#include "moonraker_client_mock.h"
#include "panel_widget_manager.h"
#include "printer_discovery.h"
#include "printer_motion_state.h"
#include "printer_print_state.h"
#include "printer_profile_state.h"
#include "printer_state.h"
#include "src/ui/panel_widgets/z_offset_widget.h"
#include "tool_state.h"
#include "z_offset_utils.h"

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using namespace helix;

using helix::test::kFull;

using helix::test::kWide;
using nlohmann::json;

namespace {

struct ZOffsetFixture : public LVGLUITestFixture {
    ZOffsetFixture() : mock(MoonrakerClientMock::PrinterType::VORON_24), mock_api(mock, state()) {
        // The Tune overlay is a lazily-created singleton; a case that opened it must not
        // leave it visible for the next.
        StaticPanelRegistry::instance().destroy_all();
        state().set_klippy_state_sync(KlippyState::READY);
        mock.connect("ws://mock/websocket", []() {}, []() {});
        previous_api = get_moonraker_api();
        set_moonraker_api(&mock_api);
        PrinterStateTestAccess::pin_z_offset_strategy(state(),
                                                      ZOffsetCalibrationStrategy::PROBE_CALIBRATE);

        ToolState::instance().deinit_subjects();
        ToolState::instance().init_subjects(true);
        PrinterDiscovery hw;
        hw.parse_objects(json::array({"gcode_move"}));
        ToolState::instance().init_tools(hw);
        zoffset::deinit_save_available_subject();
        zoffset::init_save_available_subject(true);
        zoffset::deinit_step_index_subject();
        zoffset::init_step_index_subject();

        PanelWidgetManager::instance().init_widget_subjects();
        zoffset::set_persisted_step_index(zoffset::kZStepDefaultIndex);
        reset_state();
        sentinel();
    }
    ~ZOffsetFixture() override {
        ModalStack::instance().clear();
        StaticPanelRegistry::instance().destroy_all();
        reset_state();
        zoffset::set_persisted_step_index(zoffset::kZStepDefaultIndex);
        set_moonraker_api(previous_api);
        mock.stop_temperature_simulation();
        mock.disconnect();
        zoffset::deinit_save_available_subject();
        ToolState::instance().deinit_subjects();
        drain();
    }

    void reset_state() {
        set_print_active(false);
        set_offset_microns(0);
        state().motion_state().clear_pending_z_offset_delta();
        lv_subject_set_int(ToolState::instance().get_per_tool_axis_supported_subject(Axis::Z), 0);
        drain();
    }
    void set_print_active(bool on) {
        lv_subject_set_int(state().print_state().get_print_active_subject(), on ? 1 : 0);
        drain();
    }
    void set_machine_blocked(bool on) {
        lv_subject_set_int(state().print_state().get_machine_motion_blocked_subject(), on ? 1 : 0);
        drain();
    }
    void set_offset_microns(int microns) {
        lv_subject_set_int(state().motion_state().get_gcode_z_offset_subject(), microns);
        drain();
    }
    void drain() {
        helix::ui::UpdateQueue::instance().drain_until_empty();
    }

    /// A gcode no action sends, so "nothing was sent" is distinguishable.
    void sentinel() {
        mock_api.execute_gcode("M117 sentinel", nullptr, nullptr);
        REQUIRE(last_sent() == "M117 sentinel");
    }
    std::string last_sent() const {
        return mock.last_send_script();
    }
    void tap(lv_obj_t* obj) {
        lv_obj_send_event(obj, LV_EVENT_CLICKED, nullptr);
    }

    /// A tool changer with two tools, the first reporting @p microns.
    void make_tool_changer(int microns) {
        PrinterDiscovery hw;
        hw.parse_objects(json::array(
            {"gcode_move", "toolhead", "extruder", "toolchanger", "tool T0", "tool T1"}));
        state().set_hardware(hw);
        ToolState::instance().init_tools(hw);
        ToolState::instance().update_from_status({{"toolchanger", {{"tool_number", 0}}}});
        lv_subject_set_int(ToolState::instance().get_per_tool_axis_supported_subject(Axis::Z), 1);
        ToolState::instance().set_tool_offset_local(0, Axis::Z, microns);
        drain();
    }

    MoonrakerClientMock mock;
    MoonrakerAPI mock_api;
    IMoonrakerAPI* previous_api = nullptr;
};

int rung_subject() {
    lv_subject_t* subject = lv_xml_get_subject(nullptr, "z_offset_rung");
    REQUIRE(subject != nullptr);
    return lv_subject_get_int(subject);
}

int subject_int(const char* name) {
    lv_subject_t* subject = lv_xml_get_subject(nullptr, name);
    REQUIRE(subject != nullptr);
    return lv_subject_get_int(subject);
}

std::string subject_text(const char* name) {
    lv_subject_t* subject = lv_xml_get_subject(nullptr, name);
    REQUIRE(subject != nullptr);
    return lv_subject_get_string(subject);
}

lv_obj_t* part(PanelWidgetHarness<ZOffsetWidget>& h, const char* name) {
    lv_obj_t* obj = h.child(name);
    REQUIRE(obj != nullptr);
    return obj;
}

bool hidden(lv_obj_t* obj) {
    return lv_obj_is_hidden(obj);
}

/// Whether an object draws: it and every ancestor up to the widget root is unhidden.
bool shown(lv_obj_t* obj) {
    for (lv_obj_t* o = obj; o != nullptr; o = lv_obj_get_parent(o)) {
        if (hidden(o))
            return false;
    }
    return true;
}

} // namespace

TEST_CASE_METHOD(ZOffsetFixture, "z_offset: each rung shows exactly its parts",
                 "[widget_size][z_offset]") {
    set_offset_microns(-100); // something to save, so Save may show
    PanelWidgetHarness<ZOffsetWidget> h(test_screen(), "z_offset", state());

    h.resize(1, 1, 55, 54);
    CHECK(shown(part(h, "z_offset_icon")));
    CHECK(shown(part(h, "z_offset_value")));
    CHECK_FALSE(shown(part(h, "z_offset_unit")));
    CHECK_FALSE(shown(part(h, "z_offset_caption")));
    CHECK_FALSE(shown(part(h, "z_offset_indicator")));
    CHECK_FALSE(shown(part(h, "z_offset_save_wide")));
    CHECK_FALSE(shown(part(h, "z_offset_steppers")));

    // The tall half cell has room for the unit, the caption is a Cell thing.
    h.resize(1, 1, 55, 113);
    CHECK(shown(part(h, "z_offset_unit")));
    CHECK_FALSE(shown(part(h, "z_offset_caption")));

    h.resize(1, 1, 114, 113);
    CHECK_FALSE(shown(part(h, "z_offset_unit")));
    CHECK(shown(part(h, "z_offset_icon")));
    CHECK(shown(part(h, "z_offset_value")));
    CHECK(shown(part(h, "z_offset_caption")));
    CHECK_FALSE(shown(part(h, "z_offset_indicator")));
    CHECK_FALSE(shown(part(h, "z_offset_save_wide")));

    h.resize(1, 1, kWide.w, kWide.h);
    CHECK(shown(part(h, "z_offset_caption")));
    CHECK(shown(part(h, "z_offset_indicator")));
    CHECK(shown(part(h, "z_offset_save_wide")));
    CHECK_FALSE(shown(part(h, "z_offset_save_full")));
    CHECK_FALSE(shown(part(h, "z_offset_steppers")));
    // Save shows only while there is something to save.
    set_offset_microns(0);
    CHECK_FALSE(shown(part(h, "z_offset_save_wide")));

    h.resize(1, 1, kFull.w, kFull.h);
    CHECK_FALSE(shown(part(h, "z_offset_save_full")));
    set_offset_microns(-100);
    CHECK(shown(part(h, "z_offset_indicator")));
    CHECK(shown(part(h, "z_offset_steppers")));
    CHECK(shown(part(h, "z_offset_save_full")));
    CHECK_FALSE(shown(part(h, "z_offset_save_wide")));
    CHECK_FALSE(shown(part(h, "z_offset_tool")));
}

TEST_CASE_METHOD(ZOffsetFixture,
                 "z_offset: the value's decimals follow the rung and the caption the unsaved delta",
                 "[widget_size][z_offset]") {
    set_offset_microns(-126);
    PanelWidgetHarness<ZOffsetWidget> h(test_screen(), "z_offset", state());
    struct Row {
        int w, h;
        SizeRung rung;
        const char* value;
    };
    const Row rows[] = {{55, 54, SizeRung::Glance, "-0.13"},
                        {114, 54, SizeRung::Strip, "-0.126"},
                        {114, 113, SizeRung::Cell, "-0.126"}};
    for (const Row& row : rows) {
        CAPTURE(row.w, row.h);
        h.resize(1, 1, row.w, row.h);
        REQUIRE(rung_subject() == static_cast<int>(row.rung));
        CHECK(subject_text("z_offset_value_text") == row.value);
    }

    CHECK(subject_text("z_offset_caption_text") == "mm Z-offset");
    state().motion_state().add_pending_z_offset_delta(50);
    drain();
    CHECK(subject_text("z_offset_caption_text") == "+0.050 unsaved");
    state().motion_state().clear_pending_z_offset_delta();
    drain();
    CHECK(subject_text("z_offset_caption_text") == "mm Z-offset");
}

TEST_CASE_METHOD(ZOffsetFixture,
                 "z_offset: tool changer shows its tool's offset and name from Full",
                 "[widget_size][z_offset]") {
    make_tool_changer(-100);
    PanelWidgetHarness<ZOffsetWidget> h(test_screen(), "z_offset", state());

    h.resize(1, 1, kWide.w, kWide.h);
    CHECK(subject_text("z_offset_value_text") == "-0.100");
    CHECK_FALSE(shown(part(h, "z_offset_tool")));

    h.resize(1, 1, 234, 260);
    REQUIRE(rung_subject() == static_cast<int>(SizeRung::Full));
    CHECK(subject_int("z_offset_show_tool_label") == 1);
    CHECK(shown(part(h, "z_offset_tool")));
    CHECK(subject_text("z_offset_tool_text").find("1") != std::string::npos);

    // The machine-wide offset does not move the tool's value.
    set_offset_microns(-500);
    CHECK(subject_text("z_offset_value_text") == "-0.100");
}

TEST_CASE_METHOD(ZOffsetFixture, "z_offset: a step picked elsewhere reaches the chip and the tape",
                 "[widget_size][z_offset][tape]") {
    PanelWidgetHarness<ZOffsetWidget> h(test_screen(), "z_offset", state());
    h.resize(1, 1, kFull.w, kFull.h);
    lv_obj_t* tape = part(h, "z_offset_indicator");
    REQUIRE(tape != nullptr);
    drain(); // the resize's own republish lands first, so it cannot stand in for the observer
    REQUIRE(subject_text("z_offset_step_text") == "0.01");

    // Print Tune persists its pick; the tile has no button press of its own to publish on.
    zoffset::set_persisted_step_index(0);
    drain();
    CHECK(subject_text("z_offset_step_text") == "0.05");
    CHECK(ui::z_offset_indicator_tape_span(tape) == 400);
}

TEST_CASE_METHOD(ZOffsetFixture, "z_offset: the step chip cycles the shared step table and wraps",
                 "[widget_size][z_offset][actions]") {
    PanelWidgetHarness<ZOffsetWidget> h(test_screen(), "z_offset", state());
    h.resize(1, 1, kFull.w, kFull.h);
    CHECK(subject_text("z_offset_step_text") == "0.01");

    tap(part(h, "z_offset_step_chip"));
    CHECK(zoffset::persisted_step_index() == 3);
    CHECK(subject_text("z_offset_step_text") == "0.005");
    tap(part(h, "z_offset_step_chip"));
    CHECK(zoffset::persisted_step_index() == 0);
    CHECK(subject_text("z_offset_step_text") == "0.05");
}

TEST_CASE_METHOD(ZOffsetFixture, "z_offset: session travel is bounded from where the steps began",
                 "[widget_size][z_offset][actions]") {
    PanelWidgetHarness<ZOffsetWidget> h(test_screen(), "z_offset", state());
    h.resize(1, 1, kFull.w, kFull.h);
    zoffset::set_persisted_step_index(0); // 0.05mm: forty steps reach the 2mm limit

    for (int i = 0; i < 40; ++i)
        tap(part(h, "z_offset_farther"));
    CHECK(subject_text("z_offset_value_text") == "2.000");
    sentinel();
    tap(part(h, "z_offset_farther"));
    CHECK(last_sent() == "M117 sentinel");

    // A saved session starts the next run from where it ended.
    state().motion_state().clear_pending_z_offset_delta();
    tap(part(h, "z_offset_farther"));
    CHECK(last_sent().find("SET_GCODE_OFFSET") == 0);
}

TEST_CASE_METHOD(ZOffsetFixture,
                 "z_offset: a tool changer's steppers adjust the tool, not the machine",
                 "[widget_size][z_offset][actions]") {
    make_tool_changer(-100);
    PanelWidgetHarness<ZOffsetWidget> h(test_screen(), "z_offset", state());
    h.resize(1, 1, 234, 260);
    REQUIRE(subject_int("z_offset_show_steppers") == 1);

    tap(part(h, "z_offset_farther"));
    CHECK(last_sent() == "SET_TOOL_PARAMETER T=0 PARAMETER=gcode_z_offset VALUE=-0.090");
    CHECK(ToolState::instance().tool_offset_mm(0, Axis::Z) == Catch::Approx(-0.09));
    CHECK(subject_text("z_offset_value_text") == "-0.090");
}

TEST_CASE_METHOD(ZOffsetFixture,
                 "z_offset: a stepper tap does not open the Z offset screen, a tile tap does",
                 "[widget_size][z_offset][actions]") {
    PanelWidgetHarness<ZOffsetWidget> h(test_screen(), "z_offset", state());
    h.resize(1, 1, kFull.w, kFull.h);

    tap(part(h, "z_offset_farther"));
    process_lvgl(50);
    auto* screen = helix::lazy_global_if_exists<helix::ui::PrintTuneZOverlay>();
    CHECK_FALSE((screen && screen->is_visible()));

    tap(h.root());
    process_lvgl(500);
    screen = helix::lazy_global_if_exists<helix::ui::PrintTuneZOverlay>();
    CHECK((screen && screen->is_visible()));
}
