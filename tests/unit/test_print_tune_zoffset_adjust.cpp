// SPDX-License-Identifier: GPL-3.0-or-later
//
// PrintTuneOverlay wiring: which base the z-offset baby-step adjusts from and which
// SET_GCODE_OFFSET form it sends. The helper choosing the form is tested in
// test_z_offset_helpers.cpp. The pressure advance and speed/flow cases share the fixture.

#include "ui_button.h"
#include "ui_nav_manager.h"
#include "ui_print_tune_detail_overlay.h"
#include "ui_print_tune_overlay.h"
#include "ui_utils.h"
#include "ui_z_offset_indicator.h"

#include "../lvgl_ui_test_fixture.h"
#include "config.h"
#include "core/static_panel_registry.h"
#include "core/update_queue.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "moonraker_api.h"
#include "moonraker_client_mock.h"
#include "printer_capabilities_state.h"
#include "printer_discovery.h"
#include "printer_motion_state.h"
#include "printer_print_state.h"
#include "printer_profile_state.h"
#include "printer_state.h"
#include "recent_peak.h"
#include "settings_manager.h"
#include "spool_tag_controller.h"
#include "tool_state.h"
#include "tune_change_log.h"
#include "tune_controller.h"
#include "z_offset_utils.h"

#include <array>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using helix::Capability;
using helix::PrinterState;
using helix::ui::PrintTunePaOverlay;
using helix::ui::PrintTuneZOverlay;
using nlohmann::json;

namespace {

class PrintTuneZOffsetFixture : public LVGLUITestFixture {
  public:
    PrintTuneZOffsetFixture() : mock_client(MoonrakerClientMock::PrinterType::VORON_24) {
        // Production always has the active root panel at panel_stack_[0], and
        // push_overlay() reads panel_stack_.back() to inherit from.
        // LVGLUITestFixture already called NavigationManager::init().
        for (auto& p : root_panels_) {
            p = lv_obj_create(lv_screen_active());
        }
        NavigationManager::instance().set_panels(root_panels_.data());

        // execute_gcode() silently swallows sends while klippy reads SHUTDOWN,
        // which is the default once the client is connected.
        state().set_klippy_state_sync(KlippyState::READY);
        mock_client.connect("ws://mock/websocket", []() {}, []() {});
        capture_api = std::make_unique<MoonrakerAPI>(mock_client, state());

        // The discovery snapshot persists on the process-wide state across test
        // cases; start each one plain so only set_zmod() cases see the provider.
        state().set_hardware(helix::PrinterDiscovery{});
    }

    ~PrintTuneZOffsetFixture() override {
        helix::ui::UpdateQueue::instance().drain();
        mock_client.stop_temperature_simulation();
        mock_client.disconnect();
        capture_api.reset();
        // The overlay is a lazily-created singleton owning XML-scope subjects;
        // drop it so the next test case builds a clean one.
        StaticPanelRegistry::instance().destroy_all();
        helix::ui::UpdateQueue::instance().drain();
        // Cases that stage a toolchanger leave ToolState holding a tool with a
        // dirty offset; Catch2 shuffles order within a shard, so whatever runs
        // next must not inherit it.
        helix::ToolState::instance().deinit_subjects();
    }

    /// Open the Z or pressure advance screen; its root.
    template <typename Screen> lv_obj_t* show_detail() {
        const auto open = std::is_same_v<Screen, PrintTuneZOverlay> ? &PrintTuneOverlay::show_z
                                                                    : &PrintTuneOverlay::show_pa;
        (get_print_tune_overlay().*open)(lv_screen_active(), capture_api.get(), state());
        helix::ui::UpdateQueue::instance().drain();
        return helix::lazy_global_if_exists<Screen>()->get_root();
    }

    /// Bring the overlay up the way ControlsPanel::handle_zoffset_tune() does.
    PrintTuneOverlay& show_overlay() {
        auto& overlay = get_print_tune_overlay();
        overlay.show(lv_screen_active(), capture_api.get(), state());
        helix::ui::UpdateQueue::instance().drain();
        process_lvgl(20);
        overlay.on_activate(); // seeds the adjustment base from PrinterState
        helix::ui::UpdateQueue::instance().drain();
        return overlay;
    }

    /// Klipper's live gcode offset, in mm.
    void set_live_offset(double mm) {
        state().update_from_status(
            json{{"gcode_move", json{{"homing_origin", {0.0, 0.0, mm, 0.0}}}}});
    }
    /// ZMOD's stored offset, in mm.
    void set_persisted_offset(double mm) {
        state().update_from_status(json{
            {"save_variables", json{{"variables", json{{"gcode_offsets", json{{"z", mm}}}}}}}});
    }
    void set_printing(bool printing) {
        state().update_from_status(
            json{{"print_stats", json{{"state", printing ? "printing" : "standby"}}}});
    }
    void set_homed(bool homed) {
        state().update_from_status(json{{"toolhead", json{{"homed_axes", homed ? "xyz" : ""}}}});
    }
    /// Give the discovery snapshot ZMOD's signature macro, the way a real
    /// session does once Moonraker lists the printer's gcode macros.
    void set_zmod() {
        helix::PrinterDiscovery hw;
        json objects = json::array({"gcode_macro SAVE_ZMOD_DATA"});
        hw.parse_objects(objects);
        state().set_hardware(std::move(hw));
    }

    std::string last_gcode() const {
        return mock_client.last_send_script();
    }

    MoonrakerClientMock mock_client;
    std::unique_ptr<MoonrakerAPI> capture_api;
    std::array<lv_obj_t*, kUiPanelCount> root_panels_{};
};

} // namespace

// ZMOD zeroes gcode_move's live offset in END_PRINT/CANCEL_PRINT, keeps the real one in
// save_variables.gcode_offsets and persists whatever SET_GCODE_OFFSET computes, so an idle
// relative step would discard the stored offset. Each persisted value is that minus
// _TEST_POINT.temp_z_offset, which outlives the print: idle zeroes it first (ghzserg/zmod#699),
// printing must not. The #1280 travel guard bounds session travel, never the absolute offset.
TEST_CASE_METHOD(PrintTuneZOffsetFixture,
                 "PrintTune: a babystep's gcode and offset follow the base the printer really has",
                 "[ui_integration][zoffset][zmod][1280][regression]") {
    constexpr const char* kIdle = "SET_GCODE_OFFSET Z=-0.160 MOVE=1";
    constexpr const char* kCloser = "SET_GCODE_OFFSET Z_ADJUST=-0.010 MOVE=1";
    constexpr const char* kFarther = "SET_GCODE_OFFSET Z_ADJUST=0.010 MOVE=1";
    struct Row {
        const char* label;
        std::optional<double> stored;
        double live;
        bool printing, homed, zmod;
        int step; ///< 0.010mm toward (-1) or away (+1); 0 opens the screen only
        const char* gcode;
        int microns;
    };
    const Row rows[] = {
        {"idle, stored offset", -0.15, 0.0, false, true, false, -1, kIdle, -160},
        {"idle ZMOD zeroes the probe delta", -0.15, 0.0, false, true, true, -1,
         "SET_GCODE_VARIABLE MACRO=_TEST_POINT VARIABLE=temp_z_offset VALUE=0\n"
         "SET_GCODE_OFFSET Z=-0.160 MOVE=1",
         -160},
        {"printing ZMOD keeps the probe delta", -0.15, -0.15, true, true, true, -1, kCloser, -160},
        {"printing stays relative", -0.15, -0.15, true, true, false, -1, kCloser, -160},
        {"no save_variables stays relative", {}, -0.15, false, true, false, 1, kFarther, -140},
        {"unhomed drops MOVE=1", -0.15, 0.0, false, false, false, -1, "SET_GCODE_OFFSET Z=-0.160",
         -160},
        {"past 2mm, farther", {}, 2.5, true, true, false, 1, kFarther, 2510},
        {"past 2mm, one step closer", {}, 2.5, true, true, false, -1, kCloser, 2490},
        {"idle readout seeds from the stored value", -0.15, 0.0, false, true, false, 0, "", 0},
    };
    const Row& row = rows[GENERATE(range(0, 9))];
    INFO(row.label);
    if (row.stored) {
        set_persisted_offset(*row.stored);
    }
    set_live_offset(row.live);
    set_printing(row.printing);
    set_homed(row.homed);
    if (row.zmod) {
        set_zmod();
    }

    auto& overlay = show_overlay();
    if (row.step == 0) {
        lv_subject_t* subj = lv_xml_get_subject(nullptr, "tune_z_offset_display");
        REQUIRE(subj != nullptr);
        const std::string shown = lv_subject_get_string(subj);
        CHECK(shown.find("0.150") != std::string::npos);
        CHECK(shown.find("0.000") == std::string::npos);
        return;
    }
    overlay.handle_z_step_select(2); // 0.010mm
    overlay.handle_z_adjust(row.step);
    helix::ui::UpdateQueue::instance().drain();

    CHECK(last_gcode() == row.gcode);
    auto& motion = state().motion_state();
    CHECK(lv_subject_get_int(motion.get_gcode_z_offset_subject()) == row.microns);
    // Idle, the stored subject moves too, ahead of ZMOD's save_variables echo.
    if (row.stored && !row.printing) {
        CHECK(lv_subject_get_int(motion.get_persisted_z_offset_subject()) == row.microns);
    }
}

TEST_CASE_METHOD(PrintTuneZOffsetFixture, "PrintTune: session travel is still bounded at 2mm",
                 "[ui_integration][zoffset][1280]") {
    // Session travel stays bounded: 60 x 0.05mm would reach 3mm of travel,
    // and must stop at 2mm past the offset the overlay opened on.
    set_live_offset(2.5);
    set_printing(true);
    set_homed(true);

    auto& overlay = show_overlay();
    overlay.handle_z_step_select(0); // 0.050mm
    for (int i = 0; i < 60; ++i) {
        overlay.handle_z_adjust(-1);
    }
    helix::ui::UpdateQueue::instance().drain();

    // 2.5 - 2.0 = 0.5mm, not 2.5 - 3.0 = -0.5mm.
    CHECK(lv_subject_get_int(state().motion_state().get_gcode_z_offset_subject()) == 500);
}

TEST_CASE_METHOD(PrintTuneZOffsetFixture,
                 "PrintTune: a status frame moving the active tool's Z updates the tool readout",
                 "[ui_integration][zoffset][tool-offsets]") {
    // The tool's own Z is data in ToolState, not a subject: tools_version_ is
    // the only thing telling the overlay a frame moved it. This pins that
    // wiring - without the observer the display freezes on the last value
    // rendered by hand.
    helix::PrinterDiscovery hw;
    json objects = json::array({"toolchanger", "gcode_move", "tool T0", "extruder"});
    hw.parse_objects(objects);
    helix::ToolState& ts = helix::ToolState::instance();
    ts.deinit_subjects();
    ts.init_subjects(false);
    ts.init_tools(hw);

    auto& overlay = show_overlay();
    overlay.handle_z_target_select(1); // the heading follows the tool's own Z

    ts.update_from_status(json{{"toolchanger", json{{"tool_number", 0}}},
                               {"tool T0", json{{"gcode_z_offset", 0.10}}}});
    helix::ui::UpdateQueue::instance().drain();

    lv_subject_t* display = lv_xml_get_subject(nullptr, "tune_z_offset_display");
    REQUIRE(display != nullptr);
    REQUIRE(std::string(lv_subject_get_string(display)) == "0.100 mm");

    ts.update_from_status(json{{"tool T0", json{{"gcode_z_offset", 0.25}}}});
    helix::ui::UpdateQueue::instance().drain();

    CHECK(std::string(lv_subject_get_string(display)) == "0.250 mm");
}

TEST_CASE_METHOD(PrintTuneZOffsetFixture,
                 "PrintTune: under a nonlinear model the row names linear advance and steps it",
                 "[ui_integration][pa_tune][pa_model][pa_mutation]") {
    state().update_from_status(json{{"extruder", json{{"pressure_advance_model", "tanh"},
                                                      {"linear_advance", 0.017},
                                                      {"nonlinear_offset", 0.1},
                                                      {"linearization_velocity", 1.0}}}});
    helix::ui::UpdateQueue::instance().drain();
    auto& overlay = get_print_tune_overlay();
    lv_obj_t* root = show_detail<PrintTunePaOverlay>();
    lv_obj_t* k_label = lv_obj_find_by_name(root, "pa_label");
    lv_obj_t* la_label = lv_obj_find_by_name(root, "pa_label_nonlinear");
    REQUIRE(k_label != nullptr);
    REQUIRE(la_label != nullptr);
    CHECK(lv_obj_has_flag(k_label, LV_OBJ_FLAG_HIDDEN));
    CHECK_FALSE(lv_obj_has_flag(la_label, LV_OBJ_FLAG_HIDDEN));

    // A tap would send a bare ADVANCE=, which changes only part of the model:
    // the step buttons are off. The Nonlinear tuner changes it.
    const char* steps[] = {"btn_pa_minus_5", "btn_pa_minus_1", "btn_pa_plus_1", "btn_pa_plus_5"};
    const auto all_steps_disabled = [&](bool disabled) {
        for (const char* name : steps) {
            lv_obj_t* btn = lv_obj_find_by_name(root, name);
            REQUIRE(btn != nullptr);
            CAPTURE(name);
            CHECK(lv_obj_has_state(btn, LV_STATE_DISABLED) == disabled);
        }
    };
    all_steps_disabled(true);

    overlay.handle_pa_adjust(1);
    helix::ui::UpdateQueue::instance().drain();
    CHECK(last_gcode() == "SET_PRESSURE_ADVANCE EXTRUDER=extruder ADVANCE=0.0180");

    // Back on a classic K: the row says PA again.
    state().update_from_status(
        json{{"extruder", json{{"pressure_advance_model", "linear"}, {"pressure_advance", 0.04}}}});
    helix::ui::UpdateQueue::instance().drain();
    CHECK_FALSE(lv_obj_has_flag(k_label, LV_OBJ_FLAG_HIDDEN));
    CHECK(lv_obj_has_flag(la_label, LV_OBJ_FLAG_HIDDEN));
    all_steps_disabled(false);
}

TEST_CASE_METHOD(PrintTuneZOffsetFixture,
                 "PrintTune: a tag reader's PA override locks the steps and names the reader",
                 "[ui_integration][pa_tune][spool_tags]") {
    auto& tags = helix::spool_tags::controller();
    tags.attach([](const std::string&, const json&, std::function<void(const json&)> ok,
                   std::function<void(const std::string&)>) { ok(json::object()); },
                [](int, const helix::spool_tags::Scan&, auto) {});
    tags.update_from_status({{"lanetag_klipper", {{"contract", "1.0"}, {"pa_override", true}}}});
    helix::ui::UpdateQueue::instance().drain();
    lv_obj_t* root = show_detail<PrintTunePaOverlay>();
    lv_obj_t* owner = lv_obj_find_by_name(root, "pa_owner");
    lv_obj_t* step = lv_obj_find_by_name(root, "btn_pa_plus_1");
    REQUIRE(owner != nullptr);
    REQUIRE(step != nullptr);
    CHECK_FALSE(lv_obj_is_hidden(owner));
    CHECK(lv_obj_has_state(step, LV_STATE_DISABLED));

    tags.update_from_status({{"lanetag_klipper", {{"pa_override", false}}}});
    helix::ui::UpdateQueue::instance().drain();
    const bool owner_hidden = lv_obj_is_hidden(owner);
    const bool step_disabled = lv_obj_has_state(step, LV_STATE_DISABLED);
    tags.detach();
    helix::ui::UpdateQueue::instance().drain();
    CHECK(owner_hidden);
    CHECK_FALSE(step_disabled);
}

TEST_CASE("PrintTune: a step in mm/s is a whole percent of a settled rate, never none or a leap",
          "[print_tune][speed_flow_steps]") {
    CHECK(helix::tune::physical_step_percent(10, 200, 25) == 5);
    CHECK(helix::tune::physical_step_percent(0.1, 40, 10) == 1);
    CHECK(helix::tune::physical_step_percent(10, 5, 25) == 25);

    // The first sample is a move starting from rest: no rate until a window has been seen.
    helix::RecentPeak peak;
    peak.note(5, 1000);
    CHECK_FALSE(peak.value(1500));
    peak.note(200, 20000);
    CHECK(peak.value(31500) == 200);
}

TEST_CASE_METHOD(PrintTuneZOffsetFixture,
                 "PrintTune: the saved offset sits beside the adjustment, moving opposite to it",
                 "[ui_integration][zoffset][1998]") {
    // An endstop printer: the saved value is stepper_z's position_endstop, and
    // Z_OFFSET_APPLY_ENDSTOP saves it minus the gcode offset.
    state().capabilities_state().set_stepper_z_endstop_microns(235000);
    lv_subject_set_int(state().profile_state().get_z_offset_can_save_subject(), 1);
    // The save setting is per printer and persists across cases.
    const int save_mode = SettingsManager::instance().get_z_offset_save_mode();
    helix::zoffset::set_save_enabled(true);
    // A single-tool printer; another case's toolchanger can leave this set.
    lv_subject_set_int(
        helix::ToolState::instance().get_per_tool_axis_supported_subject(helix::Axis::Z), 0);
    set_live_offset(0.02);
    set_printing(true);
    set_homed(true);

    auto& overlay = get_print_tune_overlay();
    lv_obj_t* line = lv_obj_find_by_name(show_detail<PrintTuneZOverlay>(), "z_offset_saved_line");
    REQUIRE(line != nullptr);
    CHECK_FALSE(lv_obj_is_hidden(line));
    CHECK(std::string(lv_label_get_text(line)).find("235.000") != std::string::npos);
    CHECK(std::string(lv_label_get_text(line)).find("234.980") != std::string::npos);

    overlay.handle_z_step_select(2); // 0.010mm
    overlay.handle_z_adjust(-1);     // closer to the bed: the saved value goes up
    helix::ui::UpdateQueue::instance().drain();
    CHECK(std::string(lv_label_get_text(line)).find("235.000") != std::string::npos);
    CHECK(std::string(lv_label_get_text(line)).find("234.990") != std::string::npos);

    // A firmware that re-applies each head's own offset: a save folds the
    // babystep (two steps down so far) into the shared value, so the line
    // compares against the babystep and not the mounted head's live offset.
    state().profile_state().set_z_offset_per_head(true);
    helix::ui::UpdateQueue::instance().drain();
    CHECK_FALSE(lv_obj_is_hidden(line));
    CHECK(std::string(lv_label_get_text(line)).find("235.000") != std::string::npos);
    CHECK(std::string(lv_label_get_text(line)).find("235.010") != std::string::npos);
    state().profile_state().set_z_offset_per_head(false);
    state().motion_state().clear_pending_z_offset_delta();

    state().capabilities_state().set_stepper_z_endstop_microns(0);
    SettingsManager::instance().set_z_offset_save_mode(save_mode);
}

TEST_CASE_METHOD(PrintTuneZOffsetFixture,
                 "PrintTune: the Z adjuster's chips and keys work while a print holds the machine",
                 "[ui_integration][zoffset][z_adjuster][job_holds_machine]") {
    set_live_offset(0.0);
    set_printing(true);
    set_homed(true);
    lv_subject_t* blocked = state().print_state().get_machine_motion_blocked_subject();
    const int blocked_before = lv_subject_get_int(blocked);
    lv_subject_set_int(blocked, 1);
    lv_obj_t* root = show_detail<PrintTuneZOverlay>();
    lv_subject_t* step_microns = lv_xml_get_subject(nullptr, "tune_z_step_microns");
    REQUIRE(step_microns != nullptr);

    for (const char* name :
         {"btn_z_raise_nozzle", "btn_z_raise_bed", "btn_z_lower_nozzle", "btn_z_lower_bed"}) {
        INFO(name);
        lv_obj_t* btn = lv_obj_find_by_name(root, name);
        REQUIRE(btn != nullptr);
        CHECK_FALSE(lv_obj_has_state(btn, LV_STATE_DISABLED));
    }

    lv_obj_t* coarse = lv_obj_find_by_name(root, "zo_step_0");
    lv_obj_t* fine = lv_obj_find_by_name(root, "zo_step_3");
    REQUIRE(coarse != nullptr);
    REQUIRE(fine != nullptr);
    helix::ui::send_tap(coarse);
    helix::ui::UpdateQueue::instance().drain();
    CHECK(lv_subject_get_int(step_microns) == 50);
    CHECK(lv_obj_has_state(coarse, LV_STATE_CHECKED));
    helix::ui::send_tap(fine);
    helix::ui::UpdateQueue::instance().drain();
    CHECK(lv_subject_get_int(step_microns) == 5);
    CHECK_FALSE(lv_obj_has_state(coarse, LV_STATE_CHECKED));

    // Raise nozzle is farther: a positive babystep at the selected size.
    helix::ui::send_tap(lv_obj_find_by_name(root, "btn_z_raise_nozzle"));
    helix::ui::UpdateQueue::instance().drain();
    CHECK(last_gcode() == "SET_GCODE_OFFSET Z_ADJUST=0.005 MOVE=1");
    lv_subject_set_int(blocked, blocked_before);
}

// Print Status's inline Tune section: the same controls, live without the
// overlay ever being built.

namespace {

/// Build the inline section the way PrintStatusPanel does: prepare before the
/// XML, activate once it shows.
lv_obj_t* build_inline_tune(MoonrakerAPI* api, PrinterState& printer_state) {
    auto& tune = get_print_tune_overlay();
    tune.prepare_inline(api, printer_state, lv_screen_active());
    auto* section =
        static_cast<lv_obj_t*>(lv_xml_create(lv_screen_active(), "print_status_tune", nullptr));
    REQUIRE(section != nullptr);
    lv_obj_update_layout(section);
    tune.activate_inline(section);
    helix::ui::UpdateQueue::instance().drain();
    return section;
}

std::string tap_in(lv_obj_t* root, const char* name, MoonrakerClientMock& client) {
    lv_obj_t* btn = lv_obj_find_by_name(root, name);
    REQUIRE(btn != nullptr);
    helix::ui::send_tap(btn);
    helix::ui::UpdateQueue::instance().drain();
    return client.last_send_script();
}

} // namespace

TEST_CASE_METHOD(PrintTuneZOffsetFixture,
                 "PrintTune: the inline section sends the overlay's commands without the overlay",
                 "[ui_integration][print_tune][tune_inline]") {
    state().update_from_status(json{{"extruder", json{{"pressure_advance", 0.04}}}});
    set_live_offset(-0.1);
    set_printing(true);
    set_homed(true);
    helix::tune::ChangeTracker::instance().edit([](auto& log) { log = {}; });
    helix::tune::set_step_pick(helix::tune::StepValue::Speed, 1);
    helix::tune::set_step_pick(helix::tune::StepValue::Flow, 0);
    lv_subject_set_int(lv_xml_get_subject(nullptr, "nav_buttons_enabled"), 1);
    lv_obj_t* section = build_inline_tune(capture_api.get(), state());
    auto& tune = get_print_tune_overlay();
    REQUIRE(tune.get_panel() == nullptr);
    lv_obj_t* reset = lv_obj_find_by_name(section, "ps_tune_reset");
    CHECK(lv_obj_has_state(reset, LV_STATE_DISABLED));

    // The print file sets 90% and 95% while the section shows: steps and Reset start there. A
    // report from before a tap does not undo the tap.
    const json slicer{{"gcode_move", json{{"speed_factor", 0.9}, {"extrude_factor", 0.95}}}};
    state().update_from_status(slicer);
    helix::ui::UpdateQueue::instance().drain();
    CHECK(tap_in(section, "btn_speed_plus", mock_client) == "M220 S95");
    state().update_from_status(json{{"motion_report", json{{"live_velocity", 80.0}}}});
    helix::ui::UpdateQueue::instance().drain();
    CHECK(tap_in(section, "btn_speed_plus", mock_client) == "M220 S100");
    CHECK(tap_in(section, "btn_flow_minus", mock_client) == "M221 S94");
    CHECK(tap_in(section, "btn_flow_plus", mock_client) == "M221 S95");
    tune.handle_z_step_select(2); // 0.010mm
    CHECK(tap_in(section, "btn_z_lower_nozzle", mock_client) ==
          "SET_GCODE_OFFSET Z_ADJUST=-0.010 MOVE=1");
    tap_in(section, "btn_z_lower_nozzle", mock_client);
    CHECK_FALSE(lv_obj_has_state(reset, LV_STATE_DISABLED));

    // Flow is back where it was, so Reset sends the other two only.
    set_live_offset(-0.12);
    mock_client.clear_gcode_script_history();
    tap_in(section, "ps_tune_reset", mock_client);
    CHECK(mock_client.gcode_script_history() ==
          std::vector<std::string>{"M220 S90", "SET_GCODE_OFFSET Z_ADJUST=0.020 MOVE=1"});
    CHECK(lv_obj_has_state(reset, LV_STATE_DISABLED));

    CHECK(tune.get_panel() == nullptr);
    lv_obj_delete(section);
}

TEST_CASE_METHOD(PrintTuneZOffsetFixture,
                 "PrintTune: a deleted inline section leaves adjusting and the overlay working",
                 "[ui_integration][print_tune][tune_inline]") {
    set_live_offset(0.0);
    set_printing(true);
    set_homed(true);
    lv_obj_t* section = build_inline_tune(capture_api.get(), state());
    lv_obj_delete(section);

    // The overlay opening later reuses the subjects the section bound.
    auto& overlay = show_overlay();
    overlay.handle_z_step_select(2);
    overlay.handle_z_adjust(-1);
    helix::ui::UpdateQueue::instance().drain();
    CHECK(last_gcode() == "SET_GCODE_OFFSET Z_ADJUST=-0.010 MOVE=1");
    CHECK(tap_in(overlay.get_panel(), "btn_speed_plus", mock_client) == "M220 S105");
}

TEST_CASE_METHOD(PrintTuneZOffsetFixture,
                 "PrintTune: a printer that re-applies each head's offset leads with the babystep",
                 "[ui_integration][print_tune][tune_inline][per_head]") {
    // The U1: head 3 is mounted, and the live offset carries its own -0.037.
    state().set_printer_type_sync("Snapmaker U1");
    REQUIRE(state().profile_state().z_offset_reapplied_per_head());
    lv_subject_t* bed_moves = state().capabilities_state().subject(Capability::BedMoves);
    lv_subject_set_int(bed_moves, 1);
    set_live_offset(-0.037);
    set_printing(true);
    set_homed(true);
    lv_obj_t* section = build_inline_tune(capture_api.get(), state());
    lv_subject_t* indicator_microns = lv_xml_get_subject(nullptr, "tune_z_offset_microns");
    REQUIRE(indicator_microns != nullptr);
    CHECK(lv_subject_get_int(indicator_microns) == 0);
    lv_obj_t* z = lv_obj_find_by_name(section, "z_offset_display");
    REQUIRE(z != nullptr);
    CHECK(std::string(lv_label_get_text(z)) == "0.000 mm");

    // The pair is named for what moves on Z, and follows the kinematics while
    // the section shows.
    const auto hidden = [&](const char* name) {
        lv_obj_t* btn = lv_obj_find_by_name(section, name);
        REQUIRE(btn != nullptr);
        return lv_obj_is_hidden(btn);
    };
    CHECK_FALSE(hidden("btn_z_raise_bed"));
    CHECK_FALSE(hidden("btn_z_lower_bed"));
    CHECK(hidden("btn_z_raise_nozzle"));
    CHECK(hidden("btn_z_lower_nozzle"));
    lv_subject_set_int(bed_moves, 0);
    helix::ui::UpdateQueue::instance().drain();
    CHECK(hidden("btn_z_raise_bed"));
    CHECK_FALSE(hidden("btn_z_lower_nozzle"));
    lv_subject_set_int(bed_moves, 1);
    helix::ui::UpdateQueue::instance().drain();

    // Raise bed brings the bed to the nozzle: closer.
    get_print_tune_overlay().handle_z_step_select(2); // 0.010mm
    CHECK(tap_in(section, "btn_z_raise_bed", mock_client) ==
          "SET_GCODE_OFFSET Z_ADJUST=-0.010 MOVE=1");
    CHECK(lv_subject_get_int(indicator_microns) == -10); // before Klipper answers
    set_live_offset(-0.047);                             // Klipper's echo of the step
    CHECK(std::string(lv_label_get_text(z)) == "-0.010 mm");
    CHECK(lv_subject_get_int(indicator_microns) == -10);

    get_print_tune_overlay().handle_z_adjust(1);
    get_print_tune_overlay().handle_z_adjust(1);
    CHECK(lv_subject_get_int(indicator_microns) == 10); // the step itself, before any drain
    helix::ui::UpdateQueue::instance().drain();
    set_live_offset(-0.027);
    CHECK(std::string(lv_label_get_text(z)) == "+0.010 mm");

    // The babystep total clearing (a print start, a save) clears the readout
    // without the live offset moving.
    state().motion_state().clear_pending_z_offset_delta();
    helix::ui::UpdateQueue::instance().drain();
    CHECK(std::string(lv_label_get_text(z)) == "0.000 mm");

    lv_obj_delete(section);
    lv_subject_set_int(bed_moves, 0);
    state().set_printer_type_sync("");
}

// Reset puts back the user's changes, and only while the printer still holds them. One command
// from another moment of the print can put the nozzle into it.
TEST_CASE_METHOD(PrintTuneZOffsetFixture,
                 "PrintTune: Reset sends nothing for a value something else has set since",
                 "[ui_integration][print_tune][tune_reset]") {
    const char* const kGcode = "printer.gcode.script";
    const std::vector<std::string> kNothing;
    auto& changes = helix::tune::ChangeTracker::instance();
    auto& tools = helix::ToolState::instance();
    const auto frame = [&](const json& status) {
        state().update_from_status(status);
        tools.update_from_status(status);
        helix::ui::UpdateQueue::instance().drain();
    };
    const auto k = [](double value) {
        return json{{"extruder", json{{"pressure_advance", value}}}};
    };
    helix::PrinterDiscovery hw;
    json objects = json::array({"toolchanger", "gcode_move", "tool T0", "tool T1", "extruder"});
    hw.parse_objects(objects);
    tools.deinit_subjects();
    tools.init_subjects(false);
    tools.init_tools(hw);
    state().set_hardware(std::move(hw));
    frame({{"toolchanger", {{"tool_number", 0}}}, {"tool T0", {{"gcode_z_offset", 0.2}}}});
    frame(k(0.04));
    set_homed(true);
    set_live_offset(0.0);
    frame({{"print_stats",
            {{"state", "printing"}, {"filename", "reset.gcode"}, {"total_duration", 600.0}}}});
    changes.attach();
    auto& overlay = show_overlay();
    lv_obj_t* pa = show_detail<PrintTunePaOverlay>();
    overlay.handle_z_step_select(0); // 0.050mm
    overlay.handle_z_target_select(0);
    const auto reset = [&]() {
        helix::ui::UpdateQueue::instance().drain();
        mock_client.clear_gcode_script_history();
        overlay.handle_reset();
        helix::ui::UpdateQueue::instance().drain();
        return mock_client.gcode_script_history();
    };
    const auto raise = [&]() {
        overlay.handle_z_adjust(1);
        overlay.handle_z_adjust(1);
        helix::ui::UpdateQueue::instance().drain();
    };
    const std::vector<std::string> kZBack{"SET_GCODE_OFFSET Z_ADJUST=-0.100 MOVE=1"};

    SECTION("Z: undone while held, left alone once the offset or the head changed") {
        raise();
        set_live_offset(0.05); // the first step's report, after the second was sent
        CHECK(reset() == kNothing);
        set_live_offset(0.1);
        helix::ui::UpdateQueue::instance().drain();
        SECTION("held") {
            CHECK(reset() == kZBack);
        }
        SECTION("a resume or a start macro put its own offset back") {
            set_live_offset(0.0);
            helix::ui::UpdateQueue::instance().drain();
            set_live_offset(0.1); // the same number later is not the user's any more
            CHECK(reset() == kNothing);
        }
        SECTION("another head, with the same number") {
            frame({{"toolchanger", {{"tool_number", 1}}}});
            CHECK(reset() == kNothing);
        }
        SECTION("the app restarted inside this print") {
            changes.detach();
            REQUIRE(changes.log().empty());
            changes.attach();
            overlay.on_activate();
            CHECK(reset() == kZBack);
        }
        SECTION("the app came back to the same file printed again") {
            changes.detach();
            frame({{"print_stats", {{"total_duration", 1200.0}}}});
            changes.attach();
            CHECK(reset() == kNothing);
        }
        SECTION("the print ended") {
            set_printing(false);
            CHECK(reset() == kNothing);
        }
    }
    SECTION("Z: a step still waiting, or refused, is not undone") {
        mock_client.defer_next(kGcode);
        overlay.handle_z_adjust(1);
        CHECK(reset() == kNothing);
        mock_client.fire_deferred_error(kGcode, MoonrakerError::unknown("refused"));
        set_live_offset(0.05);
        CHECK(reset() == kNothing);
        CHECK(changes.log().empty());
    }
    SECTION("a tool's own Z: undone while held, kept once saved") {
        overlay.handle_z_target_select(1);
        overlay.handle_z_adjust(1);
        frame({{"tool T0", {{"gcode_z_offset", 0.25}}}});
        SECTION("held") {
            const auto sent = reset();
            REQUIRE(sent.size() == 1);
            CHECK(sent[0].find("0.200") != std::string::npos);
        }
        SECTION("set elsewhere") {
            frame({{"tool T0", {{"gcode_z_offset", 0.3}}}});
            CHECK(reset() == kNothing);
        }
    }
    SECTION("pressure advance: the next filament's K stays") {
        CHECK(tap_in(pa, "btn_pa_plus_1", mock_client) ==
              "SET_PRESSURE_ADVANCE EXTRUDER=extruder ADVANCE=0.0410");
        frame(k(0.041));
        SECTION("held") {
            CHECK(reset() == std::vector<std::string>{
                                 "SET_PRESSURE_ADVANCE EXTRUDER=extruder ADVANCE=0.0400"});
        }
        SECTION("a lane change set its own") {
            frame(k(0.07));
            CHECK(reset() == kNothing);
        }
    }
    SECTION("speed and flow: a queued tap stands, the file's own value wins later") {
        frame({{"gcode_move", {{"speed_factor", 1.0}, {"extrude_factor", 1.0}}}});
        mock_client.defer_next(kGcode);
        overlay.handle_speed_adjust(10);
        overlay.handle_flow_adjust(1);
        frame({{"gcode_move", {{"extrude_factor", 1.01}}}});
        CHECK(changes.speed_now() == 110); // M109 still runs, and M220 waits behind it
        frame({{"gcode_move", {{"extrude_factor", 0.95}}}});
        CHECK(reset() == std::vector<std::string>{"M220 S100"});
        CHECK(changes.flow_now() == 95);
    }
}
