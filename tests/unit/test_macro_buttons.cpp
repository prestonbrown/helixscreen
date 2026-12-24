// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_nav_manager.h"
#include "ui_panel_controls.h"
#include "ui_panel_settings.h"
#include "ui_settings_macro_buttons.h"

#include "../lvgl_test_fixture.h"
#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/controls_panel_subjects.h"
#include "../test_helpers/printer_state_test_access.h"
#include "app_globals.h"
#include "config.h"
#include "core/static_panel_registry.h"
#include "core/update_queue.h"
#include "led/led_controller.h"
#include "moonraker_api.h"
#include "moonraker_client_mock.h"
#include "printer_discovery.h"
#include "printer_state.h"
#include "quick_action_slots.h"
#include "standard_macros.h"
#include "temperature_sensor_manager.h"
#include "tool_state.h"
#include "web_setup_settings.h"

#include <array>
#include <memory>
#include <string>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

// Interaction tests for the Macro Buttons settings overlay: what a dropdown pick stores for
// the quick-action slots and the standard macro slots, and that a reopened overlay shows it.

using namespace helix;

namespace {

struct MacroButtonsInteractionFixture : LVGLUITestFixture {
    std::array<lv_obj_t*, kUiPanelCount> panels{};
    PrinterState state;
    MoonrakerClientMock client{MoonrakerClientMock::PrinterType::GENERIC_COREXY};
    std::unique_ptr<MoonrakerAPI> api;
    IMoonrakerAPI* previous_api = nullptr;

    MacroButtonsInteractionFixture() {
        for (auto& p : panels) {
            p = lv_obj_create(lv_screen_active());
        }
        NavigationManager::instance().set_panels(panels.data());
        state.init_subjects(false);
        api = std::make_unique<MoonrakerAPI>(client, state);
        // The picker lists the macros this printer reports, sorted by name.
        helix::writable_hardware(*api).parse_objects(
            nlohmann::json{"extruder", "gcode_macro ZZ_PURGE", "gcode_macro AA_PARK"});
        StandardMacros::instance().reset();
        StandardMacros::instance().init(api->hardware());
        previous_api = get_moonraker_api();
        set_moonraker_api(api.get());
        open();
    }

    ~MacroButtonsInteractionFixture() {
        set_moonraker_api(previous_api);
        StaticPanelRegistry::instance().destroy_all();
        StandardMacros::instance().reset();
        helix::ui::UpdateQueue::instance().drain();
        process_lvgl(20);
    }

    void open() {
        REQUIRE(helix::settings::get_macro_buttons_overlay().show(lv_screen_active()));
        pump();
    }

    void close() {
        NavigationManager::instance().go_back();
        pump();
    }

    void pump() {
        for (int i = 0; i < 5; ++i) {
            helix::ui::UpdateQueue::instance().drain();
            process_lvgl(100);
        }
    }

    lv_obj_t* dropdown_in(const char* row_name) {
        lv_obj_t* row = lv_obj_find_by_name(lv_screen_active(), row_name);
        REQUIRE(row != nullptr);
        lv_obj_t* dd = lv_obj_find_by_name(row, "dropdown");
        REQUIRE(dd != nullptr);
        return dd;
    }

    /// Picks the entry the way a tap on the list does: selection, then the change event.
    void pick(const char* row_name, uint32_t index) {
        lv_obj_t* dd = dropdown_in(row_name);
        REQUIRE(index < lv_dropdown_get_option_count(dd));
        lv_dropdown_set_selected(dd, index);
        lv_obj_send_event(dd, LV_EVENT_VALUE_CHANGED, nullptr);
        helix::ui::UpdateQueue::instance().drain();
    }

    static std::string stored(const char* path) {
        return Config::get_instance()->get<std::string>(path, "<unset>");
    }
};

} // namespace

TEST_CASE_METHOD(MacroButtonsInteractionFixture,
                 "Macro Buttons: picking a standard macro stores it for that slot only",
                 "[macro_buttons][ui_interaction]") {
    // Entry 0 is the automatic choice; the printer's macros follow in sorted order.
    lv_obj_t* dd = dropdown_in("row_purge");
    char buf[64];
    lv_dropdown_set_selected(dd, 2);
    lv_dropdown_get_selected_str(dd, buf, sizeof(buf));
    REQUIRE(std::string(buf) == "ZZ_PURGE");

    pick("row_purge", 2);

    CHECK(StandardMacros::instance().get(StandardMacroSlot::Purge).configured_macro == "ZZ_PURGE");
    CHECK(stored("/standard_macros/purge") == "ZZ_PURGE");
    // Another slot is untouched.
    CHECK(StandardMacros::instance().get(StandardMacroSlot::Pause).configured_macro.empty());
}

TEST_CASE_METHOD(MacroButtonsInteractionFixture,
                 "Macro Buttons: each quick button dropdown writes its own slot key",
                 "[macro_buttons][ui_interaction]") {
    const auto& slots = StandardMacros::instance().all();
    const auto clean = static_cast<int>(StandardMacroSlot::CleanNozzle);
    pick("row_quick_button_2", clean + 1);
    CHECK(stored(kQuickButtonKeys[1]) == "clean_nozzle");
    // Button 1's default is the same action, so it gives way.
    CHECK(lv_dropdown_get_selected(dropdown_in("row_quick_button_1")) == 0);
    // The neighbors were never written.
    CHECK(stored(kQuickButtonKeys[0]) == "<unset>");
    CHECK(stored(kQuickButtonKeys[2]) == "<unset>");

    pick("row_quick_button_4", 1);
    CHECK(stored(kQuickButtonKeys[3]) == slots[0].slot_name);
}

TEST_CASE_METHOD(MacroButtonsInteractionFixture,
                 "Macro Buttons: the last quick button entry is the light and entry zero empties "
                 "the slot",
                 "[macro_buttons][ui_interaction]") {
    lv_obj_t* dd = dropdown_in("row_quick_button_1");
    const uint32_t last = lv_dropdown_get_option_count(dd) - 1;

    pick("row_quick_button_1", last);
    CHECK(stored(kQuickButtonKeys[0]) == std::string(kQuickSlotLight));

    pick("row_quick_button_1", 0);
    CHECK(stored(kQuickButtonKeys[0]).empty());
}

TEST_CASE_METHOD(MacroButtonsInteractionFixture,
                 "Macro Buttons: a pick made off the screen shows in the open picker",
                 "[macro_buttons][ui_interaction]") {
    helix::settings::apply_standard_macro_pick(StandardMacroSlot::Purge, 2);
    pump();

    CHECK(stored("/standard_macros/purge") == "ZZ_PURGE");
    CHECK(lv_dropdown_get_selected(dropdown_in("row_purge")) == 2);
}

TEST_CASE_METHOD(MacroButtonsInteractionFixture,
                 "Macro Buttons: a printer with 300 long macro names lists them all",
                 "[macro_buttons][ui_interaction]") {
    nlohmann::json objects{"extruder"};
    for (int i = 0; i < 300; ++i) {
        objects.push_back(fmt::format("gcode_macro LONG_MACRO_NAME_FOR_A_PICKER_{:03d}", i));
    }
    helix::writable_hardware(*api).parse_objects(objects);
    StandardMacros::instance().set_macro(StandardMacroSlot::Purge,
                                         "LONG_MACRO_NAME_FOR_A_PICKER_299");
    helix::settings::publish_macro_choices();
    pump();

    lv_obj_t* dd = dropdown_in("row_purge");
    REQUIRE(lv_dropdown_get_option_count(dd) == 301);
    CHECK(lv_dropdown_get_selected(dd) == 300);
    pick("row_pause", 300);
    CHECK(StandardMacros::instance().get(StandardMacroSlot::Pause).configured_macro ==
          "LONG_MACRO_NAME_FOR_A_PICKER_299");
}

TEST_CASE_METHOD(MacroButtonsInteractionFixture,
                 "Macro Buttons: restoring a quick button never set removes its key again",
                 "[macro_buttons][ui_interaction]") {
    const auto restore_unset = helix::settings::save_quick_button(2);
    pick("row_quick_button_3", 1);
    REQUIRE(stored(kQuickButtonKeys[2]) != "<unset>");

    REQUIRE(restore_unset());
    CHECK(stored(kQuickButtonKeys[2]) == "<unset>");

    pick("row_quick_button_3", 2);
    const std::string set_value = stored(kQuickButtonKeys[2]);
    const auto restore_set = helix::settings::save_quick_button(2);
    pick("row_quick_button_3", 0);
    REQUIRE(restore_set());
    CHECK(stored(kQuickButtonKeys[2]) == set_value);
}

TEST_CASE_METHOD(MacroButtonsInteractionFixture,
                 "Macro Buttons: a standard macro restore skips a macro the printer dropped",
                 "[macro_buttons][ui_interaction]") {
    pick("row_purge", 2);
    const auto restore = helix::settings::save_standard_macro(StandardMacroSlot::Purge);
    pick("row_purge", 0);
    helix::writable_hardware(*api).parse_objects(nlohmann::json{"extruder", "gcode_macro AA_PARK"});

    CHECK_FALSE(restore());
    CHECK(StandardMacros::instance().get(StandardMacroSlot::Purge).configured_macro.empty());
}

TEST_CASE_METHOD(MacroButtonsInteractionFixture,
                 "Macro Buttons: Web Setup offers the pickers, sets one and reverts it",
                 "[macro_buttons][web_settings]") {
    get_global_settings_panel().init_subjects();
    helix::web_setup::SettingsEndpoint endpoint(helix::web_setup::app_settings_env());

    const auto got = endpoint.handle(SetupRoute::GetSettings, "");
    REQUIRE(got.status == 200);
    const auto body = nlohmann::json::parse(got.body, nullptr, false);
    const nlohmann::json* purge = nullptr;
    std::string section;
    for (const auto& group : body["groups"]) {
        for (const auto& sec : group["sections"]) {
            for (const auto& setting : sec["settings"]) {
                if (setting["key"] == "/standard_macros/purge") {
                    purge = &setting;
                    section = sec["name"].get<std::string>();
                }
            }
        }
    }
    REQUIRE(purge != nullptr);
    CHECK(section == "Macro Buttons");
    REQUIRE((*purge)["options"].size() == 3);
    CHECK((*purge)["options"][2]["label"] == "ZZ_PURGE");

    const auto set =
        endpoint.handle(SetupRoute::ApplySettings, R"({"values":{"/standard_macros/purge":2}})");
    CHECK(set.status == 200);
    pump();
    CHECK(stored("/standard_macros/purge") == "ZZ_PURGE");
    CHECK(lv_dropdown_get_selected(dropdown_in("row_purge")) == 2);

    CHECK(endpoint.handle(SetupRoute::RevertSettings, "").status == 200);
    pump();
    CHECK(StandardMacros::instance().get(StandardMacroSlot::Purge).configured_macro.empty());
    CHECK(lv_dropdown_get_selected(dropdown_in("row_purge")) == 0);
}

// A configured macro button is usable only if the printer defines the macro. Printer presets seed
// /standard_macros/<slot> from a template machine, so a tap could otherwise only be rejected.

using json = nlohmann::json;

namespace {

/// Build a PrinterDiscovery whose macro list is exactly `macros`.
helix::PrinterDiscovery discovery_with(const std::vector<std::string>& macros) {
    helix::PrinterDiscovery hw;
    json objects = json::array({"extruder", "heater_bed"});
    for (const auto& m : macros) {
        objects.push_back("gcode_macro " + m);
    }
    hw.parse_objects(objects);
    return hw;
}

/// Point a slot at `macro` the way Settings > Macro Buttons persists it.
void configure_slot(const std::string& slot_name, const std::string& macro) {
    helix::Config::get_instance()->set<std::string>("/standard_macros/" + slot_name, macro);
}

} // namespace

TEST_CASE_METHOD(HelixTestFixture, "Demoted macro survives a save of another slot",
                 "[standard_macros][macro_availability]") {
    // save_to_config() writes every slot. Persisting the resolved value instead
    // of the requested one would delete the user's clean_nozzle assignment the
    // first time they touched any other slot.
    configure_slot("clean_nozzle", "CLEAR_NOZZLE");

    auto& macros = StandardMacros::instance();
    macros.reset();
    auto hw = discovery_with({"PURGE"});
    macros.init(hw);
    REQUIRE(macros.get(StandardMacroSlot::CleanNozzle).has_missing_macro());

    macros.set_macro(StandardMacroSlot::Purge, "PURGE");

    REQUIRE(helix::Config::get_instance()->get<std::string>("/standard_macros/clean_nozzle", "") ==
            "CLEAR_NOZZLE");
}

namespace {

/// Builds the real Controls panel from XML so the assertions land on the
/// widget's own state, i.e. on the XML bindings as well as the C++ subjects.
class ControlsMacroFixture : public LVGLUITestFixture {
  public:
    ControlsMacroFixture() : panel(helix::test::init_controls_panel_subjects(state()), nullptr) {}

    ~ControlsMacroFixture() override {
        if (panel_obj) {
            panel.on_deactivate(DeactivateReason::NavigateAway);
            lv_obj_delete(panel_obj);
            panel_obj = nullptr;
        }
        helix::ui::UpdateQueue::instance().drain();
        panel.deinit_subjects();
        helix::ui::UpdateQueue::instance().drain();
    }

    /// Re-run printer discovery with exactly `macros` defined.
    void connect_printer_with(const std::vector<std::string>& macros) {
        auto hw = discovery_with(macros);
        StandardMacros::instance().init(hw);
        settle();
    }

    void build_and_activate() {
        StandardMacros::instance().init_subjects(true);
        panel.init_subjects();
        panel_obj = static_cast<lv_obj_t*>(lv_xml_create(test_screen(), "controls_panel", nullptr));
        REQUIRE(panel_obj != nullptr);
        panel.setup(panel_obj, test_screen());
        lv_obj_update_layout(test_screen());
        process_lvgl(20);
        panel.on_activate();
        settle();
    }

    void settle() {
        helix::ui::UpdateQueue::instance().drain();
        process_lvgl(10);
    }

    lv_obj_t* macro_button(const char* name) {
        lv_obj_t* btn = lv_obj_find_by_name(panel_obj, name);
        REQUIRE(btn != nullptr);
        return btn;
    }

    static bool hidden(lv_obj_t* o) {
        return lv_obj_is_hidden(o);
    }
    static bool disabled(lv_obj_t* o) {
        return lv_obj_has_state(o, LV_STATE_DISABLED);
    }

    ControlsPanel panel;
    lv_obj_t* panel_obj = nullptr;
};

} // namespace

TEST_CASE_METHOD(ControlsMacroFixture, "Quick macro button the printer lacks still shows",
                 "[ui_integration][controls][macro_availability]") {
    configure_slot("clean_nozzle", "CLEAR_NOZZLE");
    StandardMacros::instance().reset();
    connect_printer_with({"PRINT_START"});
    build_and_activate();
    CHECK_FALSE(hidden(macro_button("btn_macro_1")));
    CHECK(disabled(macro_button("btn_macro_1")));
}

TEST_CASE_METHOD(ControlsMacroFixture,
                 "Quick macro button state follows a mid-session macro list change",
                 "[ui_integration][controls][macro_availability][reactive]") {
    configure_slot("clean_nozzle", "CLEAR_NOZZLE");
    StandardMacros::instance().reset();
    connect_printer_with({"CLEAR_NOZZLE"});

    build_and_activate();

    lv_obj_t* btn = macro_button("btn_macro_1");
    REQUIRE_FALSE(disabled(btn));
    CHECK_FALSE(hidden(btn));

    // Klipper restarts without the macro. The panel is still on screen and is
    // never rebuilt or reactivated — only discovery re-runs.
    connect_printer_with({"PRINT_START"});
    CHECK(disabled(btn));
    CHECK_FALSE(hidden(btn));

    // ...and back again.
    connect_printer_with({"CLEAR_NOZZLE"});
    CHECK_FALSE(disabled(btn));
}
