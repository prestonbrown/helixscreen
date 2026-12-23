// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// The ControlsPanel quick-action buttons: the guard around a dispatch, the macro
// and leveling buttons, and the held-job confirmation.

#include "ui_modal.h"
#include "ui_panel_controls.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_fixtures.h"
#include "../test_helpers/controls_panel_test_access.h"
#include "app_globals.h"
#include "core/update_queue.h"
#include "home_macro_run.h"
#include "led/led_controller.h"
#include "macro_param_cache.h"
#include "macro_param_defaults.h"
#include "moonraker_api.h"
#include "moonraker_client_mock.h"
#include "printer_discovery.h"
#include "printer_state.h"
#include "safety_settings_manager.h"
#include "standard_macros.h"

#include <string>
#include <utility>

#include "../catch_amalgamated.hpp"

using helix::ui::ControlsPanelTestAccess;

namespace {

/// A QuickActionText whose fields are distinguishable but otherwise uninteresting.
ControlsPanelTestAccess::QuickActionText probe_text() {
    return {"started", "completed", "guard timed out", "rpc timed out", "failed: {}"};
}

void drain() {
    helix::ui::UpdateQueue::instance().drain_until_empty();
}

} // namespace

TEST_CASE_METHOD(XMLTestFixture, "Quick action refuses to dispatch with no API",
                 "[controls][quick_action]") {
    ControlsPanel panel(state(), nullptr);

    bool dispatched = false;
    ControlsPanelTestAccess::run_quick_action(
        panel, 1000, probe_text(),
        [&dispatched](IMoonrakerAPI::SuccessCallback, IMoonrakerAPI::ErrorCallback) {
            dispatched = true;
        });

    REQUIRE_FALSE(dispatched);
    // The guard must stay clear, or the button is dead until the timeout fires.
    REQUIRE_FALSE(ControlsPanelTestAccess::guard_active(panel));
}

TEST_CASE_METHOD(XMLTestFixture, "Quick action refuses a second dispatch while one is live",
                 "[controls][quick_action]") {
    ControlsPanel panel(state(), &api());

    int dispatches = 0;
    // Hold the first tap's callbacks instead of completing them, so the guard
    // stays armed across the second tap.
    IMoonrakerAPI::SuccessCallback held_ok;
    ControlsPanelTestAccess::run_quick_action(
        panel, 1000, probe_text(),
        [&](IMoonrakerAPI::SuccessCallback ok, IMoonrakerAPI::ErrorCallback) {
            ++dispatches;
            held_ok = std::move(ok);
        });
    REQUIRE(dispatches == 1);
    REQUIRE(ControlsPanelTestAccess::guard_active(panel));

    ControlsPanelTestAccess::run_quick_action(
        panel, 1000, probe_text(),
        [&](IMoonrakerAPI::SuccessCallback, IMoonrakerAPI::ErrorCallback) { ++dispatches; });

    REQUIRE(dispatches == 1);
}

TEST_CASE_METHOD(XMLTestFixture, "Quick action releases the guard on either outcome",
                 "[controls][quick_action]") {
    const bool succeeds = GENERATE(true, false);
    CAPTURE(succeeds);
    ControlsPanel panel(state(), &api());

    ControlsPanelTestAccess::run_quick_action(
        panel, 1000, probe_text(),
        [succeeds](IMoonrakerAPI::SuccessCallback ok, IMoonrakerAPI::ErrorCallback err) {
            if (succeeds) {
                ok();
            } else {
                err(MoonrakerError::validation_error("test", "boom"));
            }
        });
    drain();

    REQUIRE_FALSE(ControlsPanelTestAccess::guard_active(panel));
}

TEST_CASE_METHOD(XMLTestFixture,
                 "Nozzle offset calibration releases the guard when its macro has gone",
                 "[controls][quick_action][nozzle_offset_cal]") {
    ControlsPanel panel(state(), &api());
    StandardMacros::instance().set_macro(StandardMacroSlot::NozzleOffsetCal, "");

    ControlsPanelTestAccess::run_nozzle_offset_cal(panel);
    drain();

    REQUIRE_FALSE(ControlsPanelTestAccess::guard_active(panel));
}

namespace {

/// True when the mock client ran a script containing @p needle.
bool script_sent_containing(const MoonrakerClientMock& client, const std::string& needle) {
    for (const auto& script : client.gcode_script_history()) {
        if (script.find(needle) != std::string::npos) {
            return true;
        }
    }
    return false;
}

/// A ControlsPanel built the way production builds it (XML object, setup,
/// activate), running against a mock client so the dispatched gcode is
/// observable. The macro slot must be configured before build_and_activate():
/// refresh_macro_buttons() reads it during setup().
class QuickButtonMacroFixture : public LVGLUITestFixture {
  public:
    MoonrakerClientMock mock_client{MoonrakerClientMock::PrinterType::VORON_24};
    MoonrakerAPI mock_api{mock_client, state()};
    ControlsPanel panel{state(), &mock_api};
    lv_obj_t* panel_obj = nullptr;

    QuickButtonMacroFixture() {
        state().init_subjects(false);
        state().set_klippy_state_sync(helix::KlippyState::READY);
        mock_client.connect("ws://mock/websocket", []() {}, []() {});
        helix::SafetySettingsManager::instance().set_macro_require_confirmation(false);
    }

    ~QuickButtonMacroFixture() override {
        if (panel_obj) {
            panel.on_deactivate(DeactivateReason::NavigateAway);
            lv_obj_delete(panel_obj);
            panel_obj = nullptr;
        }
        helix::ui::UpdateQueue::instance().drain();
        helix::SafetySettingsManager::instance().set_macro_require_confirmation(true);
        StandardMacros::instance().reset();
        helix::MacroParamCache::instance().clear();
        mock_client.disconnect();
    }

    void build_and_activate() {
        panel.init_subjects();
        panel_obj = static_cast<lv_obj_t*>(lv_xml_create(test_screen(), "controls_panel", nullptr));
        REQUIRE(panel_obj != nullptr);
        panel.setup(panel_obj, test_screen());
        lv_obj_update_layout(test_screen());
        process_lvgl(20);
        panel.on_activate();
        helix::ui::UpdateQueue::instance().drain();
        process_lvgl(20);
    }

    /// Point quick button 1 at a macro that declares TEMP.
    void configure_macro(const char* name) {
        nlohmann::json config;
        config[std::string("gcode_macro ") + name]["gcode"] =
            "{% set TEMP = params.TEMP|default(200)|int %}\nG1 E10";
        helix::MacroParamCache::instance().populate_from_configfile(config, {name});
        REQUIRE(helix::MacroParamCache::instance().get(name).knowledge ==
                helix::MacroParamKnowledge::KNOWN_PARAMS);

        StandardMacros::instance().reset();
        StandardMacros::instance().set_macro(StandardMacroSlot::CleanNozzle, name);
    }
};

} // namespace

// The quick button raises no param modal, so a saved ask-off record is what the
// run sends; without one the macro runs bare.
TEST_CASE_METHOD(QuickButtonMacroFixture,
                 "Quick button runs a macro with its saved parameter defaults, if any",
                 "[controls][quick_action][macro]") {
    const bool saved = GENERATE(true, false);
    CAPTURE(saved);
    configure_macro("MY_MACRO");
    if (saved) {
        helix::MacroParamDefaultRecord record;
        record.values = {{"TEMP", "210"}};
        record.ask_for_params = false;
        helix::MacroParamDefaults::instance().set("MY_MACRO", record);
    }
    build_and_activate();

    ControlsPanelTestAccess::execute_macro(panel, 0);
    helix::ui::UpdateQueue::instance().drain();

    REQUIRE(script_sent_containing(mock_client, "MY_MACRO"));
    CHECK(script_sent_containing(mock_client, "MY_MACRO TEMP=210") == saved);
    CHECK(script_sent_containing(mock_client, "MY_MACRO TEMP") == saved);
}

// The leveling buttons run the macro assigned to Bed Level, never one that is only
// detected or that the printer no longer has.
TEST_CASE_METHOD(QuickButtonMacroFixture, "Leveling buttons send the assigned macro or their own",
                 "[controls][quick_action][leveling_macro]") {
    struct Row {
        const char* name;
        const char* assigned;      // or null
        const char* printer_macro; // what discovery reports, or null
        bool qgl;
        const char* sent;
    };
    const Row row =
        GENERATE(Row{"assigned, Z-Tilt", "Z_TILT_LEVEL", nullptr, false, "Z_TILT_LEVEL"},
                 Row{"assigned, QGL", "Z_TILT_LEVEL", nullptr, true, "Z_TILT_LEVEL"},
                 Row{"only detected", nullptr, "gcode_macro QGL", false, "Z_TILT_ADJUST"},
                 Row{"assigned but gone", "GONE_MACRO", "extruder", false, "Z_TILT_ADJUST"},
                 Row{"QGL's own command", nullptr, nullptr, true, "QUAD_GANTRY_LEVEL"});
    INFO(row.name);
    auto& macros = StandardMacros::instance();
    macros.reset();
    if (row.assigned) {
        macros.set_macro(StandardMacroSlot::BedLevel, row.assigned);
    }
    if (row.printer_macro) {
        helix::PrinterDiscovery hardware;
        hardware.parse_objects(nlohmann::json{"extruder", row.printer_macro});
        macros.init(hardware);
    }

    if (row.qgl) {
        panel.handle_qgl();
    } else {
        panel.handle_z_tilt();
    }
    helix::ui::UpdateQueue::instance().drain();

    for (const char* command :
         {"Z_TILT_LEVEL", "GONE_MACRO", "Z_TILT_ADJUST", "QUAD_GANTRY_LEVEL"}) {
        CAPTURE(command);
        CHECK(script_sent_containing(mock_client, command) == (std::string(command) == row.sent));
    }
}

namespace helix {
void register_led_widget();
} // namespace helix

TEST_CASE_METHOD(QuickButtonMacroFixture,
                 "Quick Actions: each light slot's tap toggles the chamber light",
                 "[controls][quick_action][led]") {
    const int slot = GENERATE(1, 4);
    INFO("quick action slot " << slot);

    auto& ctrl = helix::led::LedController::instance();
    ctrl.deinit();
    ctrl.init(&mock_api, &mock_client);
    for (const char* id : {"neopixel chamber_light", "neopixel sb_leds"}) {
        helix::led::LedStripInfo s{};
        s.id = id;
        s.name = id;
        s.backend = helix::led::LedBackendType::NATIVE;
        s.supports_color = true;
        s.supports_white = true;
        ctrl.native().add_strip(s);
    }
    struct LedGuard {
        ~LedGuard() {
            helix::led::LedController::instance().deinit();
        }
    } led_guard;
    helix::register_led_widget(); // the widget registry runs this before any XML is built
    build_and_activate();

    const std::string cell_name = "macro_" + std::to_string(slot) + "_light_cell";
    lv_obj_t* cell = lv_obj_find_by_name(panel_obj, cell_name.c_str());
    REQUIRE(cell != nullptr);
    lv_obj_t* button = lv_obj_find_by_name(cell, "light_button");
    REQUIRE(button != nullptr);

    mock_client.clear_gcode_script_history();
    lv_obj_send_event(button, LV_EVENT_CLICKED, nullptr);
    helix::ui::UpdateQueue::instance().drain();

    CHECK(script_sent_containing(mock_client, "chamber_light"));
    CHECK_FALSE(script_sent_containing(mock_client, "sb_leds"));
}

// A print on the bed: every surface that runs a user macro asks first.

namespace {

void job_is(const char* print_state) {
    get_printer_state().update_from_status(
        {{"print_stats", {{"state", print_state}, {"filename", "part.gcode"}}}});
    helix::ui::UpdateQueue::instance().drain();
}

/// Taps the top dialog's Run button.
void accept_top_dialog(LVGLUITestFixture& fx) {
    lv_obj_t* dialog = ModalStack::instance().top_dialog();
    REQUIRE(dialog != nullptr);
    lv_obj_t* run = lv_obj_find_by_name(dialog, "btn_primary");
    REQUIRE(run != nullptr);
    lv_obj_send_event(run, LV_EVENT_CLICKED, nullptr);
    fx.process_lvgl(50);
    helix::ui::UpdateQueue::instance().drain();
}

} // namespace

TEST_CASE_METHOD(QuickButtonMacroFixture,
                 "Quick button asks once before a macro while a print is paused",
                 "[controls][quick_action][macro][held_job]") {
    configure_macro("MY_MACRO");
    build_and_activate();
    job_is("paused");

    ControlsPanelTestAccess::execute_macro(panel, 0);
    helix::ui::UpdateQueue::instance().drain();
    CHECK_FALSE(script_sent_containing(mock_client, "MY_MACRO"));
    REQUIRE(ModalStack::instance().top_dialog() != nullptr);

    accept_top_dialog(*this);
    CHECK(script_sent_containing(mock_client, "MY_MACRO"));
    CHECK(ModalStack::instance().top_dialog() == nullptr);
    job_is("standby");
}

TEST_CASE_METHOD(QuickButtonMacroFixture,
                 "A home macro control asks before a macro while a print is paused, "
                 "even with its own confirmation off",
                 "[home_macro][macro][held_job]") {
    configure_macro("MY_MACRO");
    helix::MacroParamDefaultRecord record;
    record.ask_for_params = false;
    helix::MacroParamDefaults::instance().set("MY_MACRO", record);

    const helix::HomeMacroRun run{"MY_MACRO", /*require_confirmation=*/false, test_screen(),
                                  "Test"};
    helix::run_home_macro(&mock_api, run);
    helix::ui::UpdateQueue::instance().drain();
    REQUIRE(script_sent_containing(mock_client, "MY_MACRO"));
    mock_client.clear_gcode_script_history();

    job_is("paused");
    helix::run_home_macro(&mock_api, run);
    helix::ui::UpdateQueue::instance().drain();
    CHECK_FALSE(script_sent_containing(mock_client, "MY_MACRO"));
    REQUIRE(ModalStack::instance().top_dialog() != nullptr);

    accept_top_dialog(*this);
    CHECK(script_sent_containing(mock_client, "MY_MACRO"));
    CHECK(ModalStack::instance().top_dialog() == nullptr);
    job_is("standby");
}

TEST_CASE_METHOD(QuickButtonMacroFixture,
                 "Print-control macros, by name or by the cancel/pause/resume slots, skip the "
                 "held-job dialog",
                 "[home_macro][macro][held_job]") {
    auto& macros = StandardMacros::instance();
    macros.reset();
    CHECK(macros.is_print_control_macro("CANCEL_PRINT"));
    CHECK(macros.is_print_control_macro("pause"));
    CHECK(macros.is_print_control_macro("RESUME"));
    CHECK_FALSE(macros.is_print_control_macro("CLEAN_NOZZLE"));
    CHECK_FALSE(macros.is_print_control_macro("VENDOR_STOP_JOB"));
    CHECK_FALSE(macros.is_print_control_macro(""));

    // A firmware's own cancel macro, assigned to the slot, counts too.
    macros.set_macro(StandardMacroSlot::Cancel, "VENDOR_STOP_JOB");
    CHECK(macros.is_print_control_macro("VENDOR_STOP_JOB"));

    job_is("paused");
    helix::run_home_macro(
        &mock_api, {"VENDOR_STOP_JOB", /*require_confirmation=*/false, test_screen(), "Test"});
    helix::ui::UpdateQueue::instance().drain();
    CHECK(script_sent_containing(mock_client, "VENDOR_STOP_JOB"));
    CHECK(ModalStack::instance().top_dialog() == nullptr);
    job_is("standby");
}
