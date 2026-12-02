// SPDX-License-Identifier: GPL-3.0-or-later
//
// The Controls panel's Save Z-Offset button, end to end: the XML binding that
// shows it and the handler that runs when it is clicked both ask
// helix::zoffset::save_available().
//
// The pair is the point. A button shown over a state the handler refuses is a
// dead tap; a handler that saves a state the button hides is an offset the user
// was never told about. Either half asking its own question reintroduces that.

#include "ui_modal.h"
#include "ui_panel_controls.h"
#include "ui_update_queue.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/moonraker_client_test_access.h"
#include "../test_helpers/printer_state_test_access.h"
#include "../ui_test_utils.h"
#include "ams_state.h"
#include "app_globals.h"
#include "moonraker_api.h"
#include "moonraker_client_mock.h"
#include "printer_discovery.h"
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
        return !lv_obj_has_flag(save_button(), LV_OBJ_FLAG_HIDDEN);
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

TEST_CASE_METHOD(ControlsSaveZOffsetFixture, "Controls save button is hidden with nothing dirty",
                 "[controls][zoffset][save-rule]") {
    CHECK_FALSE(save_button_visible());

    click_save();
    CHECK(ModalStack::instance().stack_empty());
}

TEST_CASE_METHOD(ControlsSaveZOffsetFixture,
                 "Controls save button appears for the machine-wide offset",
                 "[controls][zoffset][save-rule]") {
    set_global_offset_mm(-0.15);

    CHECK(save_button_visible());
    click_save();
    CHECK(ModalStack::instance().top_dialog() != nullptr);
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
                 "Controls save button hides again once the offset is back to zero",
                 "[controls][zoffset][save-rule]") {
    set_global_offset_mm(-0.15);
    REQUIRE(save_button_visible());

    set_global_offset_mm(0.0);
    CHECK_FALSE(save_button_visible());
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

TEST_CASE_METHOD(ControlsSaveZOffsetFixture,
                 "Controls save honours saving turned off while the confirm is open",
                 "[controls][zoffset][save-flow][save-toggle]") {
    // The positive control is the case above: the same flow, left on, sends
    // Z_OFFSET_APPLY_PROBE once confirmed.
    auto& settings = helix::SettingsManager::instance();
    settings.init_subjects();
    settings.set_z_offset_save_mode(static_cast<int>(helix::zoffset::SaveMode::Show));
    set_global_offset_mm(-0.15);
    click_save();
    REQUIRE(ModalStack::instance().top_dialog() != nullptr);

    settings.set_z_offset_save_mode(static_cast<int>(helix::zoffset::SaveMode::Hide));
    confirm_save();
    for (int i = 0; i < 50; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        settle();
    }
    CHECK(sent("Z_OFFSET_APPLY_PROBE") == 0);
    CHECK(sent("SAVE_CONFIG") == 0);
    settings.set_z_offset_save_mode(static_cast<int>(helix::zoffset::SaveMode::Auto));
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
                 "Controls save ignores a second click while one is in flight",
                 "[controls][zoffset][save-flow]") {
    set_global_offset_mm(-0.15);
    click_save();
    confirm_save();

    // The first save is still running: a second tap, and its confirmation if a
    // dialog appears at all, must not start another apply.
    lv_obj_send_event(save_button(), LV_EVENT_CLICKED, nullptr);
    if (ModalStack::instance().top_dialog() != nullptr) {
        confirm_save();
    }
    REQUIRE(wait_for_sent("SAVE_CONFIG"));
    settle();

    CHECK(sent("Z_OFFSET_APPLY_PROBE") == 1);
}

TEST_CASE_METHOD(ControlsSaveZOffsetFixture,
                 "Controls save on a printer that re-applies each head's offset folds only the "
                 "adjustment",
                 "[controls][zoffset][save-flow][per_head]") {
    // The U1: each pickup sets the mounted head's own offset absolutely, and the
    // probe's z_offset is the one every head shares. Head 3 is mounted, carrying
    // its own -0.037.
    state().set_printer_type_sync("Snapmaker U1");
    REQUIRE(state().profile_state().z_offset_reapplied_per_head());
    set_global_offset_mm(-0.037);

    // The head's own offset is the firmware's, not an unsaved adjustment.
    CHECK_FALSE(save_button_visible());

    // A babystep down 0.040 on that head.
    const auto result = helix::zoffset::adjust(&api, &state(), -0.037, -0.037, -0.040);
    REQUIRE(result.sent);
    settle();
    REQUIRE(save_button_visible());

    click_save();
    REQUIRE(ModalStack::instance().top_dialog() != nullptr);
    confirm_save();
    REQUIRE(wait_for_sent("SAVE_CONFIG"));

    // The apply folds the adjustment alone, so every head moves by it and no head
    // inherits head 3's calibration. The mock records a script line by line.
    const auto& history = client.gcode_script_history();
    const auto apply = std::find(history.begin(), history.end(), "Z_OFFSET_APPLY_PROBE");
    REQUIRE(apply != history.end());
    REQUIRE(apply != history.begin());
    CHECK(*(apply - 1) == "SET_GCODE_OFFSET Z=-0.040");
    CHECK(sent("Z_OFFSET_APPLY_PROBE") == 1);
    CHECK(sent("Z_OFFSET_APPLY_ENDSTOP") == 0);

    // The apply has staged the delta in the probe. Klipper is not back yet, so a
    // SAVE_CONFIG reported failed from here on must not leave a Save that folds
    // the same delta again.
    CHECK(state().motion_state().get_pending_z_offset_delta() == 0);
    CHECK_FALSE(save_button_visible());

    state().set_printer_type_sync("");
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

TEST_CASE_METHOD(ControlsSaveZOffsetFixture,
                 "A print start leaves an unsaved machine-wide offset alone",
                 "[controls][zoffset][save-flow][per_head]") {
    // A probe printer keeps its babystep across a print start: the live offset
    // still carries it, and a Save after the print folds it.
    REQUIRE_FALSE(state().profile_state().z_offset_reapplied_per_head());
    REQUIRE(helix::zoffset::adjust(&api, &state(), 0.0, 0.0, -0.040).sent);
    settle();
    REQUIRE(state().motion_state().get_pending_z_offset_delta() == -40);

    state().update_from_status(json{{"print_stats", {{"state", "printing"}}}});
    settle();
    REQUIRE(lv_subject_get_int(state().print_state().get_print_active_subject()) == 1);
    CHECK(state().motion_state().get_pending_z_offset_delta() == -40);

    state().update_from_status(json{{"print_stats", {{"state", "standby"}}}});
    settle();
}

// ============================================================================
// QIDI stock firmware and filament workflows (prestonbrown/helixscreen#2234)
// ============================================================================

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

struct FilamentSaveFixture : AmsSubjectsFirst, ControlsSaveZOffsetFixture {};

} // namespace

TEST_CASE_METHOD(ControlsSaveZOffsetFixture,
                 "QIDI: the offset its PRINT_END leaves standing is never folded into the probe",
                 "[controls][zoffset][qidi][2234]") {
    discover_as(state(), qidi_objects());
    settle();
    REQUIRE(state().profile_state().external_persistence());

    // After a print: PRINT_END stored 0.090 and left the live offset at 0.090.
    state().update_from_status(qidi_store(0.09));
    set_global_offset_mm(0.09);

    CHECK_FALSE(save_button_visible());
    CHECK(lv_subject_get_int(helix::zoffset::get_save_available_subject()) == 0);
    // A tap that gets through anyway, and the shared path every Save calls.
    click_save();
    helix::zoffset::save_dirty_offsets_shared();
    settle();
    CHECK(ModalStack::instance().stack_empty());
    CHECK(sent("Z_OFFSET_APPLY_PROBE") == 0);
    CHECK(sent("SAVE_CONFIG") == 0);

    forget_printer(state());
    settle();
}

TEST_CASE_METHOD(ControlsSaveZOffsetFixture,
                 "QIDI: an idle adjustment is stored the way its own macros store it",
                 "[controls][zoffset][qidi][2234]") {
    discover_as(state(), qidi_objects());
    settle();
    // After a Klipper restart: the store holds 0.090, the live offset is 0.
    state().update_from_status(qidi_store(0.09));
    set_global_offset_mm(0.0);
    REQUIRE(helix::zoffset::displayed_z_offset_microns(state()) == 90);

    REQUIRE(helix::zoffset::adjust(&api, &state(), 0.09, 0.09, 0.010).sent);
    settle();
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

    forget_printer(state());
    settle();
}

TEST_CASE_METHOD(ControlsSaveZOffsetFixture,
                 "QIDI: a run of idle taps is stored once, after the taps settle",
                 "[controls][zoffset][qidi][2234]") {
    discover_as(state(), qidi_objects());
    settle();
    state().update_from_status(qidi_store(0.09));
    set_global_offset_mm(0.0);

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

    forget_printer(state());
    settle();
}

TEST_CASE_METHOD(ControlsSaveZOffsetFixture,
                 "QIDI: a print that starts before the taps settle cancels the store",
                 "[controls][zoffset][qidi][2234]") {
    discover_as(state(), qidi_objects());
    settle();
    state().update_from_status(qidi_store(0.09));
    set_global_offset_mm(0.0);

    REQUIRE(helix::zoffset::adjust(&api, &state(), 0.09, 0.09, 0.010).sent);
    settle();
    state().update_from_status(json{{"print_stats", {{"state", "printing"}}}});
    settle();
    REQUIRE(lv_subject_get_int(state().print_state().get_print_active_subject()) == 1);

    process_lvgl(2000);
    settle();
    CHECK(sent("SAVE_ZOFFSET") == 0);

    state().update_from_status(json{{"print_stats", {{"state", "standby"}}}});
    forget_printer(state());
    settle();
}

TEST_CASE_METHOD(ControlsSaveZOffsetFixture,
                 "QIDI: a print that starts and ends inside the window still cancels the store",
                 "[controls][zoffset][qidi][2234]") {
    // When the timer fires no print is running, so only the print-start cancel
    // keeps the store from going out over whatever that print left.
    discover_as(state(), qidi_objects());
    settle();
    state().update_from_status(qidi_store(0.09));
    set_global_offset_mm(0.0);

    REQUIRE(helix::zoffset::adjust(&api, &state(), 0.09, 0.09, 0.010).sent);
    settle();
    state().update_from_status(json{{"print_stats", {{"state", "printing"}}}});
    settle();
    state().update_from_status(json{{"print_stats", {{"state", "standby"}}}});
    settle();
    REQUIRE(lv_subject_get_int(state().print_state().get_print_active_subject()) == 0);

    process_lvgl(2000);
    settle();
    CHECK(sent("SAVE_ZOFFSET") == 0);

    forget_printer(state());
    settle();
}

TEST_CASE_METHOD(ControlsSaveZOffsetFixture,
                 "QIDI: a Klipper restart inside the window stores nothing",
                 "[controls][zoffset][qidi][2234]") {
    discover_as(state(), qidi_objects());
    settle();
    state().update_from_status(qidi_store(0.09));
    set_global_offset_mm(0.0);
    REQUIRE(helix::zoffset::adjust(&api, &state(), 0.09, 0.09, 0.010).sent);
    settle();

    SECTION("still restarting when the window ends") {
        state().set_klippy_state_sync(helix::KlippyState::STARTUP);
        process_lvgl(2000);
        settle();
        CHECK(sent("SAVE_ZOFFSET") == 0);
    }
    SECTION("back up, with the live offset reset by the restart") {
        state().set_klippy_state_sync(helix::KlippyState::STARTUP);
        settle();
        state().set_klippy_state_sync(helix::KlippyState::READY);
        set_global_offset_mm(0.0);
        process_lvgl(2000);
        settle();
        CHECK(sent("SAVE_ZOFFSET") == 0);
    }

    state().set_klippy_state_sync(helix::KlippyState::READY);
    forget_printer(state());
    settle();
}

TEST_CASE_METHOD(ControlsSaveZOffsetFixture,
                 "QIDI: an idle offset its store skips is not shown as stored",
                 "[controls][zoffset][qidi][2234]") {
    // QIDI's save_zoffset stores only offsets below 0.5 mm.
    discover_as(state(), qidi_objects());
    settle();
    state().update_from_status(qidi_store(0.48));
    set_global_offset_mm(0.0);
    REQUIRE(helix::zoffset::displayed_z_offset_microns(state()) == 480);

    std::vector<std::string> warnings;
    helix::ui::set_test_notification_warning_hook(
        [&warnings](const std::string& message) { warnings.push_back(message); });
    // A failed REQUIRE must not leave the hook pointing at this frame.
    struct HookReset {
        ~HookReset() {
            helix::ui::set_test_notification_warning_hook(nullptr);
        }
    } hook_reset;
    REQUIRE(helix::zoffset::adjust(&api, &state(), 0.48, 0.48, 0.030).sent);
    settle();
    // The nozzle takes up 0.510 for now, but the stored offset is still 0.480,
    // and that is what the next print applies.
    CHECK(sent("SET_GCODE_OFFSET Z=0.510") == 1);
    CHECK(helix::zoffset::displayed_z_offset_microns(state()) == 480);
    // Said, not silent: one warning.
    CHECK(warnings.size() == 1);

    process_lvgl(2000);
    settle();
    CHECK(sent("SAVE_ZOFFSET") == 0);

    forget_printer(state());
    settle();
}

TEST_CASE_METHOD(ControlsSaveZOffsetFixture,
                 "A probe printer that is not QIDI still saves into the probe",
                 "[controls][zoffset][qidi][2234]") {
    // A z_offset save-variable of its own, and no QIDI macros.
    discover_as(state(), json::array({"gcode_move", "toolhead", "probe", "save_variables"}));
    settle();
    REQUIRE_FALSE(state().profile_state().external_persistence());
    state().update_from_status(
        json{{"save_variables", json{{"variables", json{{"z_offset", 0.25}}}}}});
    set_global_offset_mm(-0.15);
    // The live offset, not the save-variable.
    CHECK(helix::zoffset::displayed_z_offset_microns(state()) == -150);

    REQUIRE(save_button_visible());
    click_save();
    REQUIRE(ModalStack::instance().top_dialog() != nullptr);
    confirm_save();
    REQUIRE(wait_for_sent("SAVE_CONFIG"));
    CHECK(sent("Z_OFFSET_APPLY_PROBE") == 1);
    CHECK(sent("SAVE_ZOFFSET") == 0);

    forget_printer(state());
    settle();
}

TEST_CASE_METHOD(FilamentSaveFixture,
                 "A filament operation hides every Z-offset Save and raises no dialog",
                 "[controls][zoffset][filament][ams][2234]") {
    auto& ams = helix::AmsState::instance();
    set_global_offset_mm(-0.15);
    REQUIRE(save_button_visible());
    lv_subject_t* available = helix::zoffset::get_save_available_subject();
    REQUIRE(available != nullptr);

    for (const auto action :
         {helix::AmsAction::LOADING, helix::AmsAction::UNLOADING, helix::AmsAction::SELECTING}) {
        INFO("action " << static_cast<int>(action));
        lv_subject_set_int(ams.get_ams_action_subject(), static_cast<int>(action));
        settle();
        CHECK(lv_subject_get_int(available) == 0);
        CHECK_FALSE(save_button_visible());
        CHECK_FALSE(helix::zoffset::save_available());
        click_save();
        helix::zoffset::save_dirty_offsets_shared();
        settle();
        CHECK(ModalStack::instance().stack_empty());
    }
    CHECK(sent("Z_OFFSET_APPLY_PROBE") == 0);
    CHECK(sent("SAVE_CONFIG") == 0);

    // Once the system is idle again the Save is back.
    lv_subject_set_int(ams.get_ams_action_subject(), static_cast<int>(helix::AmsAction::IDLE));
    settle();
    CHECK(save_button_visible());
    click_save();
    CHECK(ModalStack::instance().top_dialog() != nullptr);
    ModalStack::instance().clear();
}
