// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_modal.h"
#include "ui_panel_controls.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/moonraker_client_test_access.h"
#include "../test_helpers/notice_capture.h"
#include "../test_helpers/printer_state_test_access.h"
#include "ams_state.h"
#include "app_globals.h"
#include "controls_panel_fixture.h"
#include "core/update_queue.h"
#include "moonraker_api.h"
#include "moonraker_client_mock.h"
#include "printer_discovery.h"
#include "printer_motion_state.h"
#include "printer_print_state.h"
#include "printer_profile_state.h"
#include "printer_state.h"
#include "settings_manager.h"
#include "tool_state.h"
#include "z_offset_persistence.h"
#include "z_offset_utils.h"

#include <algorithm>
#include <string>
#include <thread>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

// The Controls panel's Save Z-Offset button, end to end: the XML binding that
// shows it and the handler that runs when it is clicked both ask
// helix::zoffset::save_available().
//
// The pair is the point. A button shown over a state the handler refuses is a
// dead tap; a handler that saves a state the button hides is an offset the user
// was never told about. Either half asking its own question reintroduces that.

using helix::PrinterState;
using helix::ToolState;
using helix::ui::UpdateQueue;
using nlohmann::json;

namespace {

class ControlsSaveZOffsetFixture : public LVGLUITestFixture {
  public:
    ControlsSaveZOffsetFixture()
        : client(MoonrakerClientMock::PrinterType::VORON_24), api(client, state()),
          panel(state(), &api) {
        MoonrakerClientTestAccess::force_connection_state(client, ConnectionState::CONNECTED);
        helix::zoffset::reset_shared_save();
        previous_api = get_moonraker_api();
        set_moonraker_api(&api);
        // The XML callbacks resolve to the global panel, not to `panel`.
        get_global_controls_panel().set_api(&api);
        state().set_klippy_state_sync(helix::KlippyState::READY);
        helix::PrinterStateTestAccess::pin_z_offset_strategy(
            state(), ZOffsetCalibrationStrategy::PROBE_CALIBRATE);
        ToolState::instance().deinit_subjects();
        ToolState::instance().init_subjects(true);

        helix::PrinterDiscovery hw;
        json objects = json::array({"gcode_move"});
        hw.parse_objects(objects);
        ToolState::instance().init_tools(hw);

        helix::zoffset::deinit_save_available_subject();
        helix::zoffset::init_save_available_subject(true);

        panel.init_subjects();
        panel_obj = static_cast<lv_obj_t*>(lv_xml_create(test_screen(), "controls_panel", nullptr));
        REQUIRE(panel_obj != nullptr);
        panel.setup(panel_obj, test_screen());
        lv_obj_update_layout(test_screen());
        process_lvgl(20);
        panel.on_activate();
        settle();
    }

    ~ControlsSaveZOffsetFixture() override {
        helix::zoffset::reset_shared_save();
        get_global_controls_panel().set_api(nullptr);
        set_moonraker_api(previous_api);
        ModalStack::instance().clear();
        if (panel_obj) {
            panel.on_deactivate(DeactivateReason::NavigateAway);
            lv_obj_delete(panel_obj);
            panel_obj = nullptr;
        }
        UpdateQueue::instance().drain();
        panel.deinit_subjects();
        helix::zoffset::deinit_save_available_subject();
        ToolState::instance().deinit_subjects();
        UpdateQueue::instance().drain();
    }

    void settle() {
        UpdateQueue::instance().drain();
        process_lvgl(20);
    }

    lv_obj_t* save_button() {
        lv_obj_t* btn = lv_obj_find_by_name(panel_obj, "btn_save_z_offset");
        REQUIRE(btn != nullptr);
        return btn;
    }

    bool save_button_visible() {
        return !lv_obj_is_hidden(save_button());
    }

    void click_save() {
        lv_obj_send_event(save_button(), LV_EVENT_CLICKED, nullptr);
        settle();
    }

    void dirty_a_tool() {
        ToolState::instance().set_tool_offset_local(0, helix::Axis::Z, 60);
        settle();
    }

    void set_global_offset_mm(double mm) {
        state().update_from_status(
            json{{"gcode_move", json{{"homing_origin", {0.0, 0.0, mm, 0.0}}}}});
        settle();
    }

    /// Confirm the modal the save button raised.
    void confirm_save() {
        lv_obj_t* dialog = ModalStack::instance().top_dialog();
        REQUIRE(dialog != nullptr);
        lv_obj_t* btn = lv_obj_find_by_name(dialog, "btn_primary");
        REQUIRE(btn != nullptr);
        lv_obj_send_event(btn, LV_EVENT_CLICKED, nullptr);
    }

    /// How many times @p command went to the printer.
    int sent(const std::string& command) {
        const auto& history = client.gcode_script_history();
        return static_cast<int>(
            std::count_if(history.begin(), history.end(), [&](const std::string& script) {
                return script.find(command) != std::string::npos;
            }));
    }

    /// Pump until @p command has been sent, or give up after ~2s.
    bool wait_for_sent(const std::string& command) {
        for (int i = 0; i < 200 && sent(command) == 0; ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
            settle();
        }

        for (const auto& script : client.gcode_script_history()) {
            UNSCOPED_INFO("sent: " << script);
        }
        return sent(command) > 0;
    }

    MoonrakerClientMock client;
    MoonrakerAPI api;
    IMoonrakerAPI* previous_api = nullptr;
    ControlsPanel panel;
    lv_obj_t* panel_obj = nullptr;
};

} // namespace

TEST_CASE_METHOD(ControlsSaveZOffsetFixture,
                 "Controls save button shows only while there is an offset to save",
                 "[controls][zoffset][save-rule]") {
    CHECK_FALSE(save_button_visible());
    click_save();
    CHECK(ModalStack::instance().stack_empty());

    set_global_offset_mm(-0.15);
    REQUIRE(save_button_visible());
    set_global_offset_mm(0.0);
    CHECK_FALSE(save_button_visible());
}

TEST_CASE_METHOD(ControlsSaveZOffsetFixture,
                 "Controls save button appears for a dirty tool with the global at zero",
                 "[controls][zoffset][save-rule]") {
    // The case a machine-wide-only binding hides. The handler saves tool offsets,
    // so hiding the button here loses them at the next Klipper restart with
    // nothing on screen to say so.
    dirty_a_tool();

    CHECK(save_button_visible());
    click_save();
    // This firmware persists tool offsets without a restart, so there is
    // nothing to warn about and the save runs on the tap.
    CHECK(ModalStack::instance().stack_empty());
}

TEST_CASE_METHOD(ControlsSaveZOffsetFixture,
                 "Controls save applies the offset and then saves the config once confirmed",
                 "[controls][zoffset][save-flow]") {
    set_global_offset_mm(-0.15);
    click_save();
    REQUIRE(ModalStack::instance().top_dialog() != nullptr);

    // Nothing goes out until the user answers the restart warning.
    CHECK(sent("Z_OFFSET_APPLY_PROBE") == 0);

    confirm_save();
    REQUIRE(wait_for_sent("SAVE_CONFIG"));
    CHECK(sent("Z_OFFSET_APPLY_PROBE") == 1);
    CHECK(sent("SAVE_CONFIG") == 1);
}

TEST_CASE_METHOD(ControlsSaveZOffsetFixture,
                 "Controls save on a probe printer that homes Z on a switch applies to the endstop",
                 "[controls][zoffset][save-flow][zoffset_strategy]") {
    // A stock Voron 2.4: Z0 is the Z switch's position_endstop, so the save
    // writes it; the probe's z_offset would not move Z0.
    helix::PrinterDiscovery hw;
    hw.parse_objects(json::array({"gcode_move", "toolhead", "probe", "quad_gantry_level"}));
    hw.parse_config_keys(json{{"printer", {{"kinematics", "corexy"}}}});
    hw.parse_z_position_endstop(json{{"stepper_z", {{"position_endstop", 0.5}}}});
    state().set_hardware(hw);
    state().set_printer_type_sync("Unknown Printer");

    set_global_offset_mm(-0.15);
    click_save();
    REQUIRE(ModalStack::instance().top_dialog() != nullptr);
    confirm_save();
    REQUIRE(wait_for_sent("SAVE_CONFIG"));
    CHECK(sent("Z_OFFSET_APPLY_ENDSTOP") == 1);
    CHECK(sent("Z_OFFSET_APPLY_PROBE") == 0);

    // The state is process-wide: leave no type for the next case to re-resolve.
    state().set_printer_type_sync("");
    state().set_hardware(helix::PrinterDiscovery{});
}

TEST_CASE_METHOD(ControlsSaveZOffsetFixture, "Controls save cancelled sends nothing",
                 "[controls][zoffset][save-flow]") {
    set_global_offset_mm(-0.15);
    click_save();
    lv_obj_t* dialog = ModalStack::instance().top_dialog();
    REQUIRE(dialog != nullptr);
    lv_obj_t* cancel = lv_obj_find_by_name(dialog, "btn_secondary");
    REQUIRE(cancel != nullptr);
    lv_obj_send_event(cancel, LV_EVENT_CLICKED, nullptr);
    settle();

    CHECK(sent("Z_OFFSET_APPLY_PROBE") == 0);
    CHECK(sent("SAVE_CONFIG") == 0);
}

TEST_CASE_METHOD(ControlsSaveZOffsetFixture,
                 "An adjustment left unsaved on a per-head printer is dropped when a print starts",
                 "[controls][zoffset][save-flow][per_head]") {
    state().set_printer_type_sync("Snapmaker U1");
    set_global_offset_mm(-0.037);
    REQUIRE(helix::zoffset::adjust(&api, &state(), -0.037, -0.037, -0.040).sent);
    settle();
    REQUIRE(state().motion_state().get_pending_z_offset_delta() == -40);
    REQUIRE(save_button_visible());

    state().update_from_status(json{{"print_stats", {{"state", "printing"}}}});
    settle();
    REQUIRE(lv_subject_get_int(state().print_state().get_print_active_subject()) == 1);
    CHECK(state().motion_state().get_pending_z_offset_delta() == 0);

    // An adjustment made during this print is the one a Save after it carries.
    REQUIRE(helix::zoffset::adjust(&api, &state(), -0.037, -0.037, -0.020).sent);
    settle();
    CHECK(state().motion_state().get_pending_z_offset_delta() == -20);

    state().update_from_status(json{{"print_stats", {{"state", "standby"}}}});
    settle();
    CHECK(state().motion_state().get_pending_z_offset_delta() == -20);
    state().set_printer_type_sync("");
}

// QIDI stock firmware and filament workflows (#2234)

namespace {

/// The objects a QIDI Q2 on stock firmware lists that decide its z-offset: the
/// probe, save_variables, and the macros its PRINT_START / PRINT_END call.
json qidi_objects() {
    return json::array({"gcode_move", "toolhead", "probe", "save_variables",
                        "gcode_macro PRINT_START", "gcode_macro PRINT_END",
                        "gcode_macro save_zoffset", "gcode_macro set_zoffset"});
}

/// A QIDI saved_variables frame storing @p mm.
json qidi_store(double mm) {
    return json{
        {"save_variables", json{{"variables", json{{"z_offset", mm}, {"power_resume_z", 0.0}}}}}};
}

/// Hand @p hw to PrinterState the way discovery does: set it, then latch the
/// persistence provider the module matched, if any.
void discover_as(PrinterState& ps, const json& objects) {
    helix::PrinterDiscovery hw;
    hw.parse_objects(objects);
    ps.set_hardware(hw);
    if (helix::zoffset::firmware_persists_z_offset(hw)) {
        ps.set_z_offset_external_persistence_internal(
            helix::zoffset::persistence_provider_name(hw));
    } else {
        ps.clear_z_offset_external_persistence_internal();
    }
    ps.set_printer_type_sync("Unknown Printer");
}

/// Undo discover_as() for the next case, which shares the global PrinterState.
void forget_printer(PrinterState& ps) {
    ps.clear_z_offset_external_persistence_internal();
    ps.set_printer_type_sync("");
    helix::PrinterStateTestAccess::pin_z_offset_strategy(
        ps, ZOffsetCalibrationStrategy::PROBE_CALIBRATE);
}

/// AmsState's subjects exist before the save publisher starts, as they do in
/// the app (SubjectInitializer registers them first), so the publisher
/// observes the filament action.
struct AmsSubjectsFirst {
    AmsSubjectsFirst() {
        helix::AmsState::instance().init_subjects(true);
    }
    ~AmsSubjectsFirst() {
        helix::AmsState::instance().deinit_subjects();
    }
    AmsSubjectsFirst(const AmsSubjectsFirst&) = delete;
    AmsSubjectsFirst& operator=(const AmsSubjectsFirst&) = delete;
};

/// A discovered stock QIDI, forgotten again on the way out.
struct QidiSaveFixture : ControlsSaveZOffsetFixture {
    QidiSaveFixture() {
        discover_as(state(), qidi_objects());
        settle();
    }
    ~QidiSaveFixture() override {
        state().set_klippy_state_sync(helix::KlippyState::READY);
        state().update_from_status(json{{"print_stats", {{"state", "standby"}}}});
        forget_printer(state());
        settle();
    }

    /// The offset its save_variables hold and the live one.
    void offsets(double stored_mm, double live_mm) {
        state().update_from_status(qidi_store(stored_mm));
        set_global_offset_mm(live_mm);
    }

    /// An idle babystep of 0.010 from the 0.090 store.
    void tap_up() {
        REQUIRE(helix::zoffset::adjust(&api, &state(), 0.09, 0.09, 0.010).sent);
        settle();
    }

    void print_state(const char* value) {
        state().update_from_status(json{{"print_stats", {{"state", value}}}});
        settle();
    }
};

} // namespace

TEST_CASE_METHOD(QidiSaveFixture,
                 "QIDI: the offset its PRINT_END leaves standing is never folded into the probe",
                 "[controls][zoffset][qidi][2234]") {
    REQUIRE(state().profile_state().external_persistence());

    // After a print: PRINT_END stored 0.090 and left the live offset at 0.090.
    offsets(0.09, 0.09);

    CHECK_FALSE(save_button_visible());
    CHECK(lv_subject_get_int(helix::zoffset::get_save_available_subject()) == 0);
    // A tap that gets through anyway, and the shared path every Save calls.
    click_save();
    helix::zoffset::save_dirty_offsets_shared();
    settle();
    CHECK(ModalStack::instance().stack_empty());
    CHECK(sent("Z_OFFSET_APPLY_PROBE") == 0);
    CHECK(sent("SAVE_CONFIG") == 0);
}

TEST_CASE_METHOD(QidiSaveFixture,
                 "QIDI: an idle adjustment is stored the way its own macros store it",
                 "[controls][zoffset][qidi][2234]") {
    // After a Klipper restart: the store holds 0.090, the live offset is 0.
    offsets(0.09, 0.0);
    REQUIRE(helix::zoffset::displayed_z_offset_microns(state()) == 90);

    tap_up();
    REQUIRE(wait_for_sent("SAVE_ZOFFSET"));
    // The absolute value from the stored base, then the firmware's own save.
    const auto& history = client.gcode_script_history();
    const auto at = [&](const std::string& command) {
        return std::find_if(history.begin(), history.end(), [&](const std::string& script) {
            return script.find(command) != std::string::npos;
        });
    };
    REQUIRE(at("SET_GCODE_OFFSET Z=0.100") != history.end());
    CHECK(at("SET_GCODE_OFFSET Z=0.100") <= at("SAVE_ZOFFSET"));
    CHECK(sent("SAVE_ZOFFSET") == 1);
    CHECK(sent("Z_OFFSET_APPLY_PROBE") == 0);
    CHECK(sent("SAVE_CONFIG") == 0);
}

TEST_CASE_METHOD(QidiSaveFixture, "QIDI: a run of idle taps is stored once, after the taps settle",
                 "[controls][zoffset][qidi][2234]") {
    offsets(0.09, 0.0);

    for (int tap = 0; tap < 3; ++tap) {
        const double shown = helix::zoffset::displayed_z_offset_microns(state()) / 1000.0;
        REQUIRE(helix::zoffset::adjust(&api, &state(), 0.09, shown, 0.010).sent);
        process_lvgl(300);
        UpdateQueue::instance().drain();
    }
    CHECK(sent("SET_GCODE_OFFSET") == 3);
    // Still inside the settle window: nothing stored yet.
    CHECK(sent("SAVE_ZOFFSET") == 0);

    process_lvgl(2000);
    settle();
    CHECK(sent("SAVE_ZOFFSET") == 1);
}

TEST_CASE_METHOD(QidiSaveFixture,
                 "QIDI: a print that starts before the taps settle cancels the store",
                 "[controls][zoffset][qidi][2234]") {
    offsets(0.09, 0.0);
    tap_up();
    print_state("printing");
    REQUIRE(lv_subject_get_int(state().print_state().get_print_active_subject()) == 1);
    SECTION("still printing when the window ends") {}
    SECTION("already over: only the print-start cancel holds the store back") {
        print_state("standby");
        REQUIRE(lv_subject_get_int(state().print_state().get_print_active_subject()) == 0);
    }

    process_lvgl(2000);
    settle();
    CHECK(sent("SAVE_ZOFFSET") == 0);
}

TEST_CASE_METHOD(QidiSaveFixture, "QIDI: an idle offset its store skips is not shown as stored",
                 "[controls][zoffset][qidi][2234]") {
    // QIDI's save_zoffset stores only offsets below 0.5 mm.
    offsets(0.48, 0.0);
    REQUIRE(helix::zoffset::displayed_z_offset_microns(state()) == 480);

    helix::test::ScopedNoticeCapture notices;
    REQUIRE(helix::zoffset::adjust(&api, &state(), 0.48, 0.48, 0.030).sent);
    settle();
    // The nozzle takes up 0.510 for now, but the stored offset is still 0.480,
    // and that is what the next print applies.
    CHECK(sent("SET_GCODE_OFFSET Z=0.510") == 1);
    CHECK(helix::zoffset::displayed_z_offset_microns(state()) == 480);
    // Said, not silent: one warning.
    REQUIRE(notices.all().size() == 1);
    CHECK(notices.all()[0].severity == helix::NoticeSeverity::WARNING);

    process_lvgl(2000);
    settle();
    CHECK(sent("SAVE_ZOFFSET") == 0);
}

// The Controls panel's "Z-Offset:" row re-picks between the live and the stored
// offset and reformats on a change to either or to the print state. The
// selection rule itself is in test_z_offset_helpers.cpp.

namespace {

class ControlsZOffsetFixture : public ControlsPanelFixture {
  public:
    void set_live_offset(double mm) {
        state().update_from_status(
            json{{"gcode_move", json{{"homing_origin", {0.0, 0.0, mm, 0.0}}}}});
        settle();
    }
    void set_persisted_offset(double mm) {
        state().update_from_status(json{
            {"save_variables", json{{"variables", json{{"gcode_offsets", json{{"z", mm}}}}}}}});
        settle();
    }
    void set_printing(bool printing) {
        state().update_from_status(
            json{{"print_stats", json{{"state", printing ? "printing" : "standby"}}}});
        settle();
    }

    /// The string the "Z-Offset:" row renders.
    std::string row_text() {
        lv_subject_t* subj = lv_xml_get_subject(nullptr, "controls_z_offset");
        if (!subj) {
            return {};
        }
        const char* s = lv_subject_get_string(subj);
        return s ? std::string(s) : std::string();
    }
};

} // namespace

TEST_CASE_METHOD(ControlsZOffsetFixture,
                 "Controls row shows the stored ZMOD offset when idle and the live one printing",
                 "[ui_integration][controls][zoffset][zmod][regression]") {
    // ZMOD's END_PRINT zeroes the live offset; the stored one is what the next
    // print applies.
    set_persisted_offset(-0.15);
    set_live_offset(0.0);
    set_printing(false);
    build_and_activate();
    CHECK(row_text().find("0.150") != std::string::npos);
    CHECK(row_text().find("0.000") == std::string::npos);

    // A mid-print baby step lands in gcode_move before the stored value.
    set_live_offset(-0.15);
    set_printing(true);
    set_live_offset(-0.16);
    CHECK(row_text().find("0.160") != std::string::npos);

    // The print ends: nothing about the offsets changes but print_active.
    set_persisted_offset(-0.16);
    set_live_offset(0.0);
    set_printing(false);
    CHECK(row_text().find("0.160") != std::string::npos);
    CHECK(row_text().find("0.000") == std::string::npos);

    // Changed from Mainsail: save_variables moves with no gcode_move change.
    set_persisted_offset(-0.075);
    CHECK(row_text().find("0.075") != std::string::npos);
}
