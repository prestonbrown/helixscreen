// SPDX-License-Identifier: GPL-3.0-or-later
// Interaction tests for the Macro Buttons settings overlay: what a dropdown pick stores for
// the quick-action slots and the standard macro slots, and that a reopened overlay shows it.

#include "ui_nav_manager.h"
#include "ui_panel_settings.h"
#include "ui_settings_macro_buttons.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/printer_state_test_access.h"
#include "../test_helpers/scoped_language.h"
#include "app_globals.h"
#include "config.h"
#include "core/static_panel_registry.h"
#include "core/update_queue.h"
#include "moonraker_api.h"
#include "moonraker_client_mock.h"
#include "printer_discovery.h"
#include "printer_state.h"
#include "quick_action_slots.h"
#include "standard_macros.h"
#include "web_setup_settings.h"

#include <array>
#include <memory>
#include <string>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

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
                 "Macro Buttons: choosing the automatic entry clears a configured macro",
                 "[macro_buttons][ui_interaction]") {
    pick("row_purge", 1);
    REQUIRE(StandardMacros::instance().get(StandardMacroSlot::Purge).configured_macro == "AA_PARK");

    pick("row_purge", 0);

    CHECK(StandardMacros::instance().get(StandardMacroSlot::Purge).configured_macro.empty());
    CHECK(stored("/standard_macros/purge").empty());
}

TEST_CASE_METHOD(MacroButtonsInteractionFixture,
                 "Macro Buttons: a pick survives closing and reopening the overlay",
                 "[macro_buttons][ui_interaction]") {
    pick("row_park_toolhead", 2);
    REQUIRE(StandardMacros::instance().get(StandardMacroSlot::ParkToolhead).configured_macro ==
            "ZZ_PURGE");

    close();
    open();

    CHECK(lv_dropdown_get_selected(dropdown_in("row_park_toolhead")) == 2);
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
                 "Macro Buttons: the automatic and empty entries take their brackets from the "
                 "language",
                 "[macro_buttons][i18n]") {
    // Japanese writes a note in full-width brackets. An entry assembled from a
    // translated word between English brackets would keep the English ones.
    const helix::ScopedLanguage japanese("ja");
    REQUIRE(std::string(lv_tr("Empty")) != "Empty");
    // A slot whose automatic entry names something: the printer carries the
    // macro the unload slot falls back to.
    helix::writable_hardware(*api).parse_objects(
        nlohmann::json{"extruder", "gcode_macro HELIX_UNLOAD_FILAMENT"});
    StandardMacros::instance().reset();
    StandardMacros::instance().init(api->hardware());
    close();
    open();

    char buf[96];
    lv_obj_t* quick = dropdown_in("row_quick_button_1");
    lv_dropdown_set_selected(quick, 0);
    lv_dropdown_get_selected_str(quick, buf, sizeof(buf));
    CHECK(std::string(buf) == "（空）");

    lv_obj_t* unload = dropdown_in("row_unload_filament");
    lv_dropdown_set_selected(unload, 0);
    lv_dropdown_get_selected_str(unload, buf, sizeof(buf));
    const std::string automatic(buf);
    INFO("automatic entry: " << automatic);
    // The setup reached the entry: it is the automatic one, in Japanese brackets.
    REQUIRE(automatic.size() >= 6);
    CHECK(automatic.substr(0, 9) == "（自動");
    CHECK(automatic.substr(automatic.size() - 3) == "）");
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
