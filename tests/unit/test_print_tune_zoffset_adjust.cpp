// SPDX-License-Identifier: GPL-3.0-or-later
//
// Wiring tests for PrintTuneOverlay's z-offset baby-step: which base it adjusts
// from, and which SET_GCODE_OFFSET form it puts on the wire. The pressure
// advance row's and the speed/flow step buttons' cases share the overlay fixture.
//
// The helper choosing between relative and absolute is unit-tested in
// test_z_offset_utils.cpp. These tests pin the WIRING: that the overlay seeds its
// base from the resolved offset (not the raw live one) and hands the helper the
// right arguments. That is the half a helper test cannot see.
//
// Background: ZMOD zeroes gcode_move's live offset in END_PRINT/CANCEL_PRINT and
// keeps the real one in save_variables.gcode_offsets. An idle relative
// Z_ADJUST would therefore compute from a phantom 0, and ZMOD's
// SET_GCODE_OFFSET override persists whatever it computes -- silently discarding
// the user's stored offset.

#include "ui_button.h"
#include "ui_nav_manager.h"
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
#include "settings_manager.h"
#include "spool_tag_controller.h"
#include "tool_state.h"
#include "z_offset_utils.h"

#include <array>
#include <memory>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using helix::Capability;
using helix::PrinterState;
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

TEST_CASE_METHOD(PrintTuneZOffsetFixture,
                 "PrintTune: idle ZMOD baby-step sends absolute Z= from the stored offset",
                 "[ui_integration][zoffset][zmod][regression]") {
    // The data-loss path. Stored -0.150, live zeroed by END_PRINT, printer idle.
    set_persisted_offset(-0.15);
    set_live_offset(0.0);
    set_printing(false);
    set_homed(true);

    auto& overlay = show_overlay();
    overlay.handle_z_step_select(2); // 0.010mm
    overlay.handle_z_adjust(-1);     // one step closer to the bed
    helix::ui::UpdateQueue::instance().drain();

    // Relative would have been Z_ADJUST=-0.010, landing on -0.010 and persisting
    // that over the user's -0.150.
    CHECK(last_gcode() == "SET_GCODE_OFFSET Z=-0.160 MOVE=1");
}

TEST_CASE_METHOD(PrintTuneZOffsetFixture,
                 "PrintTune: idle ZMOD baby-step zeroes the stale probe delta first",
                 "[ui_integration][zoffset][zmod][regression]") {
    // ZMOD persists each SET_GCODE_OFFSET as `z - _TEST_POINT.temp_z_offset`, and
    // that variable survives END_PRINT/CANCEL_PRINT. Without the zeroing line the
    // -0.160 above is stored as -0.160 minus the last print's probe delta
    // (ghzserg/zmod#699). One script so the variable is cleared before the
    // override reads it.
    set_persisted_offset(-0.15);
    set_live_offset(0.0);
    set_printing(false);
    set_homed(true);
    set_zmod();

    auto& overlay = show_overlay();
    overlay.handle_z_step_select(2);
    overlay.handle_z_adjust(-1);
    helix::ui::UpdateQueue::instance().drain();

    CHECK(last_gcode() == "SET_GCODE_VARIABLE MACRO=_TEST_POINT VARIABLE=temp_z_offset VALUE=0\n"
                          "SET_GCODE_OFFSET Z=-0.160 MOVE=1");
}

TEST_CASE_METHOD(PrintTuneZOffsetFixture,
                 "PrintTune: mid-print ZMOD baby-step never zeroes the probe delta",
                 "[ui_integration][zoffset][zmod][regression]") {
    // THE GATE. Mid-print the subtraction is correct: temp_z_offset holds the
    // live per-print transient the override is supposed to exclude. Zeroing it
    // here would corrupt in-flight baby steps, so the clear line must appear
    // only on the idle path.
    set_persisted_offset(-0.15);
    set_live_offset(-0.15);
    set_printing(true);
    set_homed(true);
    set_zmod();

    auto& overlay = show_overlay();
    overlay.handle_z_step_select(2);
    overlay.handle_z_adjust(-1);
    helix::ui::UpdateQueue::instance().drain();

    CHECK(last_gcode() == "SET_GCODE_OFFSET Z_ADJUST=-0.010 MOVE=1");
}

TEST_CASE_METHOD(PrintTuneZOffsetFixture,
                 "PrintTune: idle ZMOD baby-step moves the persisted subject with it",
                 "[ui_integration][zoffset][zmod]") {
    // Otherwise the Controls row keeps showing the pre-adjust value until ZMOD's
    // save_variables change is broadcast back.
    set_persisted_offset(-0.15);
    set_live_offset(0.0);
    set_printing(false);
    set_homed(true);

    auto& overlay = show_overlay();
    overlay.handle_z_step_select(2);
    overlay.handle_z_adjust(-1);
    helix::ui::UpdateQueue::instance().drain();

    CHECK(lv_subject_get_int(state().motion_state().get_persisted_z_offset_subject()) == -160);
    CHECK(lv_subject_get_int(state().motion_state().get_gcode_z_offset_subject()) == -160);
}

TEST_CASE_METHOD(PrintTuneZOffsetFixture,
                 "PrintTune: mid-print baby-step still sends the relative Z_ADJUST form",
                 "[ui_integration][zoffset][zmod]") {
    // Mid-print START_PRINT has already applied the stored offset, so the live
    // value IS the base and the cheap relative form is correct. This pins
    // that the stored-offset handling leaves printing behavior unchanged.
    set_persisted_offset(-0.15);
    set_live_offset(-0.15);
    set_printing(true);
    set_homed(true);

    auto& overlay = show_overlay();
    overlay.handle_z_step_select(2);
    overlay.handle_z_adjust(-1);
    helix::ui::UpdateQueue::instance().drain();

    CHECK(last_gcode() == "SET_GCODE_OFFSET Z_ADJUST=-0.010 MOVE=1");
}

TEST_CASE_METHOD(PrintTuneZOffsetFixture,
                 "PrintTune: a non-ZMOD printer keeps the legacy relative behavior",
                 "[ui_integration][zoffset][regression]") {
    // No save_variables ever arrives, so nothing about the emitted gcode changes
    // for the overwhelming majority of printers.
    set_live_offset(-0.15);
    set_printing(false);
    set_homed(true);

    auto& overlay = show_overlay();
    overlay.handle_z_step_select(2);
    overlay.handle_z_adjust(1); // farther from the bed
    helix::ui::UpdateQueue::instance().drain();

    CHECK(last_gcode() == "SET_GCODE_OFFSET Z_ADJUST=0.010 MOVE=1");
}

TEST_CASE_METHOD(PrintTuneZOffsetFixture, "PrintTune: MOVE=1 is omitted when the axes are unhomed",
                 "[ui_integration][zoffset]") {
    // MOVE=1 against an unhomed axis is a Klipper error, and idle-on-ZMOD is
    // exactly when the printer is most likely to be unhomed.
    set_persisted_offset(-0.15);
    set_live_offset(0.0);
    set_printing(false);
    set_homed(false);

    auto& overlay = show_overlay();
    overlay.handle_z_step_select(2);
    overlay.handle_z_adjust(-1);
    helix::ui::UpdateQueue::instance().drain();

    CHECK(last_gcode() == "SET_GCODE_OFFSET Z=-0.160");
}

TEST_CASE_METHOD(PrintTuneZOffsetFixture,
                 "PrintTune: an offset already past the travel guard still steps normally",
                 "[ui_integration][zoffset][1280][regression]") {
    // #1280: the guard bounds session travel, not the ABSOLUTE offset. A toolhead
    // running +2.5mm must not be clamped to 2.000 on the first tap (a 0.5mm nose
    // dive into the print), so a step is a step.
    set_live_offset(2.5);
    set_printing(true);
    set_homed(true);

    auto& overlay = show_overlay();
    overlay.handle_z_step_select(2); // 0.010mm
    overlay.handle_z_adjust(1);      // farther from the bed
    helix::ui::UpdateQueue::instance().drain();

    CHECK(last_gcode() == "SET_GCODE_OFFSET Z_ADJUST=0.010 MOVE=1");
    CHECK(lv_subject_get_int(state().motion_state().get_gcode_z_offset_subject()) == 2510);
}

TEST_CASE_METHOD(PrintTuneZOffsetFixture,
                 "PrintTune: stepping toward the bed from a large offset moves one step",
                 "[ui_integration][zoffset][1280][regression]") {
    // The dangerous direction. Under the absolute clamp this produced a
    // -0.500mm jump; it must be -0.010mm.
    set_live_offset(2.5);
    set_printing(true);
    set_homed(true);

    auto& overlay = show_overlay();
    overlay.handle_z_step_select(2);
    overlay.handle_z_adjust(-1);
    helix::ui::UpdateQueue::instance().drain();

    CHECK(last_gcode() == "SET_GCODE_OFFSET Z_ADJUST=-0.010 MOVE=1");
    CHECK(lv_subject_get_int(state().motion_state().get_gcode_z_offset_subject()) == 2490);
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
                 "PrintTune: the displayed offset seeds from the stored value while idle",
                 "[ui_integration][zoffset][zmod][regression]") {
    // Negan's report: opening the tune screen while idle showed 0.000.
    set_persisted_offset(-0.15);
    set_live_offset(0.0);
    set_printing(false);

    show_overlay();

    lv_subject_t* subj = lv_xml_get_subject(nullptr, "tune_z_offset_display");
    REQUIRE(subj != nullptr);
    const char* shown = lv_subject_get_string(subj);
    REQUIRE(shown != nullptr);
    CHECK(std::string(shown).find("0.150") != std::string::npos);
    CHECK(std::string(shown).find("0.000") == std::string::npos);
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
    auto& overlay = show_overlay();
    lv_obj_t* k_label = lv_obj_find_by_name(overlay.get_panel(), "pa_label");
    lv_obj_t* la_label = lv_obj_find_by_name(overlay.get_panel(), "pa_label_nonlinear");
    REQUIRE(k_label != nullptr);
    REQUIRE(la_label != nullptr);
    CHECK(lv_obj_has_flag(k_label, LV_OBJ_FLAG_HIDDEN));
    CHECK_FALSE(lv_obj_has_flag(la_label, LV_OBJ_FLAG_HIDDEN));

    // A tap would send a bare ADVANCE=, which changes only part of the model:
    // the step buttons are off. The Nonlinear tuner changes it.
    const char* steps[] = {"btn_pa_minus_5", "btn_pa_minus_1", "btn_pa_plus_1", "btn_pa_plus_5"};
    const auto all_steps_disabled = [&](bool disabled) {
        for (const char* name : steps) {
            lv_obj_t* btn = lv_obj_find_by_name(overlay.get_panel(), name);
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
    auto& overlay = show_overlay();
    lv_obj_t* owner = lv_obj_find_by_name(overlay.get_panel(), "pa_owner");
    lv_obj_t* step = lv_obj_find_by_name(overlay.get_panel(), "btn_pa_plus_1");
    REQUIRE(owner != nullptr);
    REQUIRE(step != nullptr);
    CHECK_FALSE(lv_obj_has_flag(owner, LV_OBJ_FLAG_HIDDEN));
    CHECK(lv_obj_has_state(step, LV_STATE_DISABLED));

    tags.update_from_status({{"lanetag_klipper", {{"pa_override", false}}}});
    helix::ui::UpdateQueue::instance().drain();
    const bool owner_hidden = lv_obj_has_flag(owner, LV_OBJ_FLAG_HIDDEN);
    const bool step_disabled = lv_obj_has_state(step, LV_STATE_DISABLED);
    tags.detach();
    helix::ui::UpdateQueue::instance().drain();
    CHECK(owner_hidden);
    CHECK_FALSE(step_disabled);
}

TEST_CASE_METHOD(PrintTuneZOffsetFixture,
                 "PrintTune: the pressure advance row shows and sends with beta features off",
                 "[ui_integration][pa_tune]") {
    struct BetaOff {
        lv_subject_t* subject = lv_xml_get_subject(nullptr, "show_beta_features");
        bool prev_config = helix::Config::get_instance()->is_beta_features_enabled();
        int prev_subject = subject ? lv_subject_get_int(subject) : 0;
        BetaOff() {
            helix::Config::get_instance()->set<bool>("/beta_features", false);
            if (subject) {
                lv_subject_set_int(subject, 0);
            }
        }
        ~BetaOff() {
            helix::Config::get_instance()->set<bool>("/beta_features", prev_config);
            if (subject) {
                lv_subject_set_int(subject, prev_subject);
            }
        }
    } beta_off;
    REQUIRE(beta_off.subject != nullptr);

    state().update_from_status(json{{"extruder", json{{"pressure_advance", 0.04}}}});
    helix::ui::UpdateQueue::instance().drain();
    auto& overlay = show_overlay();
    lv_obj_t* row = lv_obj_find_by_name(overlay.get_panel(), "tune_pa_row");
    REQUIRE(row != nullptr);
    CHECK_FALSE(lv_obj_is_hidden(row));

    overlay.handle_pa_adjust(1);
    helix::ui::UpdateQueue::instance().drain();
    CHECK(last_gcode() == "SET_PRESSURE_ADVANCE EXTRUDER=extruder ADVANCE=0.0410");
}

TEST_CASE_METHOD(PrintTuneZOffsetFixture,
                 "PrintTune: flow buttons step 5 and 1 percent, speed buttons 10 and 5",
                 "[ui_integration][print_tune][speed_flow_steps]") {
    auto& overlay = show_overlay();
    overlay.update_speed_flow_display(100, 100);
    auto tap = [&](const char* name) {
        lv_obj_t* btn = lv_obj_find_by_name(overlay.get_panel(), name);
        REQUIRE(btn != nullptr);
        helix::ui::send_tap(btn);
        helix::ui::UpdateQueue::instance().drain();
        return last_gcode();
    };

    CHECK(tap("btn_flow_minus_5") == "M221 S95");
    CHECK(tap("btn_flow_minus_1") == "M221 S94");
    CHECK(tap("btn_flow_plus_1") == "M221 S95");
    CHECK(tap("btn_flow_plus_5") == "M221 S100");

    CHECK(tap("btn_speed_minus_10") == "M220 S90");
    CHECK(tap("btn_speed_minus_5") == "M220 S85");
    CHECK(tap("btn_speed_plus_5") == "M220 S90");
    CHECK(tap("btn_speed_plus_10") == "M220 S100");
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

    auto& overlay = show_overlay();
    lv_obj_t* line = lv_obj_find_by_name(overlay.get_root(), "z_offset_saved_line");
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
                 "PrintTune: the Z adjuster's chips pick the babystep and zoom its tape",
                 "[ui_integration][zoffset][z_adjuster]") {
    set_live_offset(0.0);
    set_printing(true);
    set_homed(true);
    lv_obj_t* root = show_overlay().get_root();
    lv_subject_t* step_microns = lv_xml_get_subject(nullptr, "tune_z_step_microns");
    REQUIRE(step_microns != nullptr);

    lv_obj_t* coarse = lv_obj_find_by_name(root, "zo_step_0");
    REQUIRE(coarse != nullptr);
    helix::ui::send_tap(coarse);
    helix::ui::UpdateQueue::instance().drain();
    CHECK(lv_subject_get_int(step_microns) == 50);
    CHECK(lv_obj_has_state(coarse, LV_STATE_CHECKED));

    lv_obj_t* fine = lv_obj_find_by_name(root, "zo_step_3");
    REQUIRE(fine != nullptr);
    helix::ui::send_tap(fine);
    helix::ui::UpdateQueue::instance().drain();
    CHECK(lv_subject_get_int(step_microns) == 5);
    CHECK_FALSE(lv_obj_has_state(coarse, LV_STATE_CHECKED));

    // Raise nozzle is farther: a positive babystep at the selected size.
    lv_obj_t* raise = lv_obj_find_by_name(root, "btn_z_raise_nozzle");
    REQUIRE(raise != nullptr);
    helix::ui::send_tap(raise);
    helix::ui::UpdateQueue::instance().drain();
    CHECK(last_gcode() == "SET_GCODE_OFFSET Z_ADJUST=0.005 MOVE=1");
}

TEST_CASE_METHOD(
    PrintTuneZOffsetFixture,
    "PrintTune: the Z adjuster's babystep keys stay live while a print holds the machine",
    "[ui_integration][zoffset][z_adjuster][job_holds_machine]") {
    set_live_offset(0.0);
    set_printing(true);
    set_homed(true);
    lv_subject_t* blocked = state().print_state().get_machine_motion_blocked_subject();
    const int blocked_before = lv_subject_get_int(blocked);
    lv_subject_set_int(blocked, 1);
    lv_obj_t* root = show_overlay().get_root();

    for (const char* name :
         {"btn_z_raise_nozzle", "btn_z_raise_bed", "btn_z_lower_nozzle", "btn_z_lower_bed"}) {
        INFO(name);
        lv_obj_t* btn = lv_obj_find_by_name(root, name);
        REQUIRE(btn != nullptr);
        CHECK_FALSE(lv_obj_has_state(btn, LV_STATE_DISABLED));
    }
    get_print_tune_overlay().handle_z_step_select(2); // 0.010mm
    helix::ui::send_tap(lv_obj_find_by_name(root, "btn_z_lower_nozzle"));
    helix::ui::UpdateQueue::instance().drain();
    CHECK(last_gcode() == "SET_GCODE_OFFSET Z_ADJUST=-0.010 MOVE=1");
    lv_subject_set_int(blocked, blocked_before);
}

TEST_CASE_METHOD(PrintTuneZOffsetFixture,
                 "PrintTune: one file lays out the z-offset controls for each orientation",
                 "[ui_integration][zoffset][layout]") {
    lv_subject_t* portrait = lv_xml_get_subject(nullptr, "ui_is_portrait");
    REQUIRE(portrait != nullptr);
    const int portrait_before = lv_subject_get_int(portrait);

    // Portrait: Raise / Lower sit beside the tape and the step chips get a row
    // of their own. Landscape: steps and Raise / Lower share a row beside the
    // tape.
    const bool is_portrait = GENERATE(false, true);
    INFO("portrait=" << is_portrait);
    lv_subject_set_int(portrait, is_portrait ? 1 : 0);

    lv_obj_t* root = show_overlay().get_root();
    lv_obj_t* indicator = lv_obj_find_by_name(root, "z_offset_indicator");
    lv_obj_t* farther = lv_obj_find_by_name(root, "btn_z_raise_nozzle");
    lv_obj_t* step = lv_obj_find_by_name(root, "zo_step_0");
    lv_obj_t* reset = lv_obj_find_by_name(root, "btn_reset");
    REQUIRE(indicator != nullptr);
    REQUIRE(farther != nullptr);
    REQUIRE(step != nullptr);
    REQUIRE(reset != nullptr);

    lv_obj_t* indicator_row = lv_obj_get_parent(indicator);
    lv_obj_t* direction_column = lv_obj_get_parent(farther);
    CHECK((lv_obj_get_parent(direction_column) == indicator_row) == is_portrait);
    CHECK((lv_obj_get_parent(lv_obj_get_parent(step)) == lv_obj_get_parent(direction_column)) ==
          !is_portrait);
    CHECK(std::string(lv_label_get_text(ui_button_get_label(reset))) ==
          (is_portrait ? "Reset" : "Reset Speed & Flow to 100%"));

    lv_subject_set_int(portrait, portrait_before);
}

TEST_CASE_METHOD(PrintTuneZOffsetFixture,
                 "PrintTune: the z-offset indicator keeps its value across a rotation",
                 "[ui_integration][zoffset][layout]") {
    lv_subject_t* portrait = lv_xml_get_subject(nullptr, "ui_is_portrait");
    REQUIRE(portrait != nullptr);
    const int portrait_before = lv_subject_get_int(portrait);
    lv_subject_set_int(portrait, 0);
    set_live_offset(0.02);
    set_printing(true);

    lv_obj_t* root = show_overlay().get_root();
    lv_obj_t* before = lv_obj_find_by_name(root, "z_offset_indicator");
    REQUIRE(before != nullptr);
    CHECK(helix::ui::z_offset_indicator_value(before) == 20);

    // The orientation <if> rebuilds the indicator in place, before any panel
    // rebuild runs; the new one has to show the offset straight away.
    lv_subject_set_int(portrait, 1);
    helix::ui::UpdateQueue::instance().drain();
    lv_obj_t* after = lv_obj_find_by_name(root, "z_offset_indicator");
    REQUIRE(after != nullptr);
    CHECK(helix::ui::z_offset_indicator_value(after) == 20);

    lv_subject_set_int(portrait, portrait_before);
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
    lv_obj_t* section = build_inline_tune(capture_api.get(), state());
    auto& tune = get_print_tune_overlay();
    REQUIRE(tune.get_panel() == nullptr);

    // The same wire forms the overlay's buttons send (cases above).
    CHECK(tap_in(section, "btn_speed_plus_5", mock_client) == "M220 S105");
    CHECK(tap_in(section, "btn_flow_minus_1", mock_client) == "M221 S99");
    CHECK(tap_in(section, "btn_pa_plus_1", mock_client) ==
          "SET_PRESSURE_ADVANCE EXTRUDER=extruder ADVANCE=0.0410");
    tune.handle_z_step_select(2); // 0.010mm
    CHECK(tap_in(section, "btn_z_lower_nozzle", mock_client) ==
          "SET_GCODE_OFFSET Z_ADJUST=-0.010 MOVE=1");
    mock_client.clear_gcode_script_history();
    tap_in(section, "ps_tune_reset", mock_client);
    CHECK(mock_client.gcode_script_history() == std::vector<std::string>{"M220 S100", "M221 S100"});

    CHECK(tune.get_panel() == nullptr);
    lv_obj_delete(section);
}

TEST_CASE_METHOD(PrintTuneZOffsetFixture,
                 "PrintTune: the inline section's readouts follow the printer without the overlay",
                 "[ui_integration][print_tune][tune_inline]") {
    set_live_offset(-0.15);
    set_printing(true);
    lv_obj_t* section = build_inline_tune(capture_api.get(), state());

    lv_obj_t* z = lv_obj_find_by_name(section, "z_offset_display");
    REQUIRE(z != nullptr);
    CHECK(std::string(lv_label_get_text(z)).find("0.150") != std::string::npos);

    state().update_from_status(json{{"extruder", json{{"pressure_advance", 0.055}}}});
    helix::ui::UpdateQueue::instance().drain();
    lv_obj_t* pa = lv_obj_find_by_name(section, "pa_display");
    REQUIRE(pa != nullptr);
    CHECK(std::string(lv_label_get_text(pa)) == "0.0550");
    lv_obj_delete(section);
}

TEST_CASE_METHOD(PrintTuneZOffsetFixture,
                 "PrintTune: a deleted inline section leaves adjusting and the overlay working",
                 "[ui_integration][print_tune][tune_inline]") {
    set_live_offset(0.0);
    set_printing(true);
    set_homed(true);
    lv_obj_t* section = build_inline_tune(capture_api.get(), state());
    REQUIRE(lv_obj_find_by_name(section, "z_offset_indicator") != nullptr);
    lv_obj_delete(section);

    // The overlay opening later reuses the subjects the section bound.
    auto& overlay = show_overlay();
    overlay.handle_z_step_select(2);
    overlay.handle_z_adjust(-1);
    helix::ui::UpdateQueue::instance().drain();
    CHECK(last_gcode() == "SET_GCODE_OFFSET Z_ADJUST=-0.010 MOVE=1");
    CHECK(tap_in(overlay.get_panel(), "btn_speed_plus_10", mock_client) == "M220 S110");
}

TEST_CASE_METHOD(PrintTuneZOffsetFixture,
                 "PrintTune: the live readouts follow the printer only while something shows them",
                 "[ui_integration][print_tune][tune_inline]") {
    lv_subject_t* live = state().motion_state().get_live_velocity_subject();
    lv_subject_t* max_v = state().motion_state().get_max_velocity_subject();
    lv_subject_set_int(max_v, 500);
    lv_subject_set_int(live, 100);
    lv_obj_t* section = build_inline_tune(capture_api.get(), state());
    lv_subject_t* actual = lv_xml_get_subject(nullptr, "tune_actual_speed_display");
    REQUIRE(actual != nullptr);
    const auto shown_speed = [&]() { return std::string(lv_subject_get_string(actual)); };
    REQUIRE(shown_speed() == "100 / 500 mm/s");

    lv_subject_set_int(live, 120);
    helix::ui::UpdateQueue::instance().drain();
    CHECK(shown_speed() == "120 / 500 mm/s");

    // Nothing shows them: the readouts stop following.
    get_print_tune_overlay().deactivate_inline();
    lv_subject_set_int(live, 140);
    helix::ui::UpdateQueue::instance().drain();
    CHECK(shown_speed() == "120 / 500 mm/s");
    lv_obj_delete(section);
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
    // Built as build_inline_tune() does, checked before the queue drains: the
    // indicator leads with the babystep from the moment the section shows.
    auto& tune = get_print_tune_overlay();
    tune.prepare_inline(capture_api.get(), state(), lv_screen_active());
    auto* section =
        static_cast<lv_obj_t*>(lv_xml_create(lv_screen_active(), "print_status_tune", nullptr));
    REQUIRE(section != nullptr);
    lv_obj_update_layout(section);
    tune.activate_inline(section);
    lv_subject_t* indicator_microns = lv_xml_get_subject(nullptr, "tune_z_offset_microns");
    REQUIRE(indicator_microns != nullptr);
    CHECK(lv_subject_get_int(indicator_microns) == 0);
    helix::ui::UpdateQueue::instance().drain();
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

    // Saving folds the babystep into every head, and the help line says so.
    lv_obj_t* all_heads = lv_obj_find_by_name(section, "z_offset_help_text_all_heads");
    REQUIRE(all_heads != nullptr);
    CHECK_FALSE(lv_obj_is_hidden(all_heads));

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

    // The other orientation rebuilds the controls, and the rebuilt pair still
    // follows the kinematics.
    lv_subject_t* portrait = lv_xml_get_subject(nullptr, "ui_is_portrait");
    REQUIRE(portrait != nullptr);
    const int portrait_before = lv_subject_get_int(portrait);
    lv_subject_set_int(portrait, 1 - portrait_before);
    helix::ui::UpdateQueue::instance().drain();
    CHECK_FALSE(hidden("btn_z_raise_bed"));
    CHECK(hidden("btn_z_raise_nozzle"));
    lv_subject_set_int(portrait, portrait_before);
    helix::ui::UpdateQueue::instance().drain();

    // Nothing shows the readout: it stops following the babystep.
    lv_subject_t* heading = lv_xml_get_subject(nullptr, "tune_z_offset_display");
    REQUIRE(heading != nullptr);
    get_print_tune_overlay().deactivate_inline();
    state().motion_state().add_pending_z_offset_delta(-5);
    helix::ui::UpdateQueue::instance().drain();
    CHECK(std::string(lv_subject_get_string(heading)) == "0.000 mm");
    state().motion_state().clear_pending_z_offset_delta();

    lv_obj_delete(section);
    lv_subject_set_int(bed_moves, 0);
    state().set_printer_type_sync("");
}

TEST_CASE_METHOD(PrintTuneZOffsetFixture,
                 "PrintTune: where the head moves on Z, the pair raises and lowers the nozzle",
                 "[ui_integration][print_tune][tune_inline]") {
    lv_subject_set_int(state().capabilities_state().subject(Capability::BedMoves), 0);
    set_live_offset(-0.1);
    lv_obj_t* section = build_inline_tune(capture_api.get(), state());
    CHECK(lv_obj_is_hidden(lv_obj_find_by_name(section, "btn_z_raise_bed")));
    CHECK(lv_obj_is_hidden(lv_obj_find_by_name(section, "btn_z_lower_bed")));
    CHECK_FALSE(lv_obj_is_hidden(lv_obj_find_by_name(section, "btn_z_raise_nozzle")));
    CHECK_FALSE(lv_obj_is_hidden(lv_obj_find_by_name(section, "btn_z_lower_nozzle")));
    lv_obj_t* z = lv_obj_find_by_name(section, "z_offset_display");
    REQUIRE(z != nullptr);
    CHECK(std::string(lv_label_get_text(z)).find("-0.100") != std::string::npos);
    lv_obj_delete(section);
}
