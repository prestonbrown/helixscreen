// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
//
// The toolhead widget test fixtures: a connected printer with the widget's subjects up, and
// the homed printer with a plate envelope the interactive-plate cases tap on.
#pragma once

#include "ui_nav_manager.h"
#include "ui_panel_motion.h"

#include "../lvgl_ui_test_fixture.h"
#include "ams_backend_mock.h"
#include "ams_state.h"
#include "app_globals.h"
#include "bed_occupancy_state.h"
#include "bed_plate_context.h"
#include "core/static_panel_registry.h"
#include "core/update_queue.h"
#include "moonraker_api.h"
#include "moonraker_client_mock.h"
#include "panel_widget_manager.h"
#include "printer_capabilities_state.h"
#include "printer_discovery.h"
#include "printer_network_state.h"
#include "printer_print_state.h"
#include "printer_state.h"
#include "src/ui/panel_widgets/toolhead_widget.h"
#include "test_helpers/holding_motion_api.h"
#include "test_helpers/modal_answer.h"
#include "test_helpers/panel_widget_size_harness.h"
#include "test_helpers/part_on_bed.h"
#include "test_helpers/print_state_test_drivers.h"
#include "test_helpers/scoped_breakpoint.h"
#include "test_helpers/tile_boxes.h"
#include "test_helpers/tool_switcher_rig.h"
#include "test_helpers/tool_topologies.h"
#include "test_helpers/u1_wire.h"
#include "tool_state.h"
#include "toolhead_preset_config_modal.h"

#include <algorithm>
#include <array>
#include <memory>
#include <optional>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using namespace helix;
using helix::test::Box;
using helix::test::kCell;
using helix::test::kColumn;
using helix::test::kFull;
using helix::test::kGlance;
using helix::test::kStrip;
using helix::test::kWide;
using nlohmann::json;

struct ToolheadFixture : public LVGLUITestFixture {
    ToolheadFixture() : mock(MoonrakerClientMock::PrinterType::VORON_24), mock_api(mock, state()) {
        StaticPanelRegistry::instance().destroy_all();
        state().set_klippy_state_sync(KlippyState::READY);
        mock.connect("ws://mock/websocket", []() {}, []() {});
        previous_api = get_moonraker_api();
        set_moonraker_api(&mock_api);

        ToolState::instance().deinit_subjects();
        ToolState::instance().init_subjects(true);
        PrinterDiscovery hw;
        hw.parse_objects(json::array({"gcode_move"}));
        ToolState::instance().init_tools(hw);

        AmsState::instance().deinit_subjects();
        AmsState::instance().init_subjects(true);
        PanelWidgetManager::instance().init_widget_subjects();
        reset_state();
        sentinel();
    }
    ~ToolheadFixture() override {
        StaticPanelRegistry::instance().destroy_all();
        AmsState::instance().deinit_subjects();
        reset_state();
        set_moonraker_api(previous_api);
        mock.stop_temperature_simulation();
        mock.disconnect();
        ToolState::instance().deinit_subjects();
        drain();
    }

    PrinterMotionState& motion() {
        return state().motion_state();
    }
    void reset_state() {
        set_print_active(false);
        set_homed("");
        set_velocity(0);
        set_position(0, 0, 0);
        set_live_position(0, 0, 0);
        drain();
    }
    void drain() {
        helix::ui::UpdateQueue::instance().drain_until_empty();
    }
    void set_print_active(bool on) {
        lv_subject_set_int(state().print_state().get_print_active_subject(), on ? 1 : 0);
        drain();
    }
    void set_homed(const char* axes) {
        lv_subject_set_string(motion().get_homed_axes_subject(), axes);
        drain();
    }
    void set_velocity(int mm_s) {
        lv_subject_set_int(motion().get_live_velocity_subject(), mm_s);
        drain();
    }
    /// Centimillimetres, as the printer state stores them. Z is set in G-code space too,
    /// with no offset between the two.
    void set_position(int x, int y, int z) {
        lv_subject_set_int(motion().get_position_x_subject(), x);
        lv_subject_set_int(motion().get_position_y_subject(), y);
        lv_subject_set_int(motion().get_position_z_subject(), z);
        lv_subject_set_int(motion().get_gcode_position_z_subject(), z);
        drain();
    }
    void set_live_position(int x, int y, int z) {
        lv_subject_set_int(motion().get_live_position_x_subject(), x);
        lv_subject_set_int(motion().get_live_position_y_subject(), y);
        lv_subject_set_int(motion().get_live_position_z_subject(), z);
        drain();
    }
    /// Let the 4 Hz refresh come due.
    void settle() {
        process_lvgl(300);
        drain();
    }

    /// A gcode no action sends, so "nothing was sent" is distinguishable.
    void sentinel() {
        mock_api.execute_gcode("M117 sentinel", nullptr, nullptr);
        REQUIRE(last_sent() == "M117 sentinel");
    }
    const std::string& last_sent() const {
        return mock.last_send_script();
    }
    void tap(lv_obj_t* obj) {
        lv_obj_send_event(obj, LV_EVENT_CLICKED, nullptr);
    }

    MoonrakerClientMock mock;
    MoonrakerAPI mock_api;
    IMoonrakerAPI* previous_api = nullptr;
};

inline int subject_int(const char* name) {
    lv_subject_t* subject = lv_xml_get_subject(nullptr, name);
    REQUIRE(subject != nullptr);
    return lv_subject_get_int(subject);
}

inline std::string subject_text(const char* name) {
    lv_subject_t* subject = lv_xml_get_subject(nullptr, name);
    REQUIRE(subject != nullptr);
    return lv_subject_get_string(subject);
}

inline int rung_subject() {
    return subject_int("toolhead_rung");
}

inline lv_obj_t* part(PanelWidgetHarness<ToolheadWidget>& h, const char* name) {
    lv_obj_t* obj = h.child(name);
    REQUIRE(obj != nullptr);
    return obj;
}

inline bool hidden(lv_obj_t* obj) {
    return lv_obj_is_hidden(obj);
}

/// Whether an object draws: it and every ancestor up to the widget root is unhidden.
inline bool shown(lv_obj_t* obj) {
    for (lv_obj_t* o = obj; o != nullptr; o = lv_obj_get_parent(o)) {
        if (hidden(o))
            return false;
    }
    return true;
}

/// A homed, idle, connected printer with a 0..250 x 0..250 x 0..200 envelope, the nozzle
/// at Z 0.2, a bed occupancy state of its own, and a widget at the default 2x2.
struct PlateFixture : public ToolheadFixture {
    PlateFixture() {
        std::array<lv_obj_t*, 7> panels{};
        for (auto& p : panels)
            p = lv_obj_create(lv_screen_active());
        NavigationManager::instance().set_panels(panels.data());

        // The widget's XML binds bed_occupied, so the state exists before the tile.
        bed = std::make_unique<helix::test::PartOnBed>(state());
        drain();
        previous_occupancy = get_bed_occupancy_state();
        set_bed_occupancy_state(&bed->state());

        state().update_from_status(
            {{"toolhead", {{"axis_minimum", {0, 0, 0, 0}}, {"axis_maximum", {250, 250, 200, 0}}}}});
        lv_subject_set_int(state().network_state().get_nav_buttons_enabled_subject(), 1);
        set_homed("xyz");
        set_position(10000, 10000, 20);
        drain();
        mock.clear_gcode_script_history();
    }
    ~PlateFixture() override {
        set_bed_occupancy_state(previous_occupancy);
        bed.reset();
        lv_subject_set_int(state().network_state().get_nav_buttons_enabled_subject(), 0);
    }

    std::string all_scripts() const {
        std::string joined;
        for (const auto& script : mock.gcode_script_history())
            joined += script + "\n";
        return joined;
    }
    size_t xy_moves() const {
        size_t n = 0;
        for (const auto& script : mock.gcode_script_history()) {
            if (script.find("G0 X") != std::string::npos ||
                script.find("G1 X") != std::string::npos)
                ++n;
        }
        return n;
    }

    /// The screen point at the drawn plate's centre.
    static lv_point_t plate_centre(PanelWidgetHarness<ToolheadWidget>& h) {
        const auto g = h.widget().plate_geometry();
        REQUIRE(g.has_value());
        lv_area_t c;
        lv_obj_get_coords(part(h, "toolhead_plate"), &c);
        return {c.x1 + static_cast<int32_t>(g->plate.x + g->plate.w / 2),
                c.y1 + static_cast<int32_t>(g->plate.y + g->plate.h / 2)};
    }
    /// Press and release at @p at, then the CLICKED the indev sends after them.
    void tap_plate(PanelWidgetHarness<ToolheadWidget>& h, lv_point_t at) {
        h.widget().handle_plate_touch(BedTouch::Pressed, at);
        h.widget().handle_plate_touch(BedTouch::Released, at);
        lv_obj_send_event(part(h, "toolhead_plate"), LV_EVENT_CLICKED, nullptr);
        drain();
    }
    /// A Full tile, settled, with the plate on screen.
    void build(PanelWidgetHarness<ToolheadWidget>& h) {
        h.resize(2, 2, kFull.w, kFull.h);
        settle();
        REQUIRE(rung_subject() == static_cast<int>(SizeRung::Full));
        mock.clear_gcode_script_history();
    }

    std::unique_ptr<helix::test::PartOnBed> bed;
    BedOccupancyState* previous_occupancy = nullptr;
};
