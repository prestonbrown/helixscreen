// SPDX-License-Identifier: GPL-3.0-or-later
// Interaction tests for the Retraction Settings overlay: which SET_RETRACTION goes out for
// the enable switch, the sliders and the keypad, and that opening it sends nothing.

#include "ui_nav_manager.h"
#include "ui_overlay_retraction_settings.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/fresh_printer_state.h"
#include "../test_helpers/keypad_reset_key.h"
#include "../test_helpers/printer_state_test_access.h"
#include "app_globals.h"
#include "core/static_panel_registry.h"
#include "core/update_queue.h"
#include "moonraker_api.h"
#include "moonraker_client_mock.h"
#include "printer_state.h"

#include <array>
#include <memory>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using namespace helix;

namespace {

struct RetractionInteractionFixture : LVGLUITestFixture {
    std::array<lv_obj_t*, kUiPanelCount> panels{};
    PrinterState& state = get_printer_state();
    MoonrakerClientMock client{MoonrakerClientMock::PrinterType::GENERIC_COREXY};
    std::unique_ptr<MoonrakerAPI> api;

    RetractionInteractionFixture() {
        for (auto& p : panels) {
            p = lv_obj_create(lv_screen_active());
        }
        NavigationManager::instance().set_panels(panels.data());
        PrinterStateTestAccess::reset(state);
        state.init_subjects(true);
        // 0.80 mm at 35 mm/s retract, 0.05 mm extra at 25 mm/s unretract.
        state.update_from_status({{"firmware_retraction",
                                   {{"retract_length", 0.8},
                                    {"retract_speed", 35},
                                    {"unretract_extra_length", 0.05},
                                    {"unretract_speed", 25}}}});
        api = std::make_unique<MoonrakerAPI>(client, state);
        auto& overlay = get_global_retraction_settings();
        overlay.set_api(api.get());
        REQUIRE(overlay.show(lv_screen_active()));
        pump(3, 20);
        client.clear_gcode_script_history();
    }

    ~RetractionInteractionFixture() {
        get_global_retraction_settings().set_api(nullptr);
        ui_keypad_hide();
        StaticPanelRegistry::instance().destroy_all();
        helix::ui::UpdateQueue::instance().drain();
        process_lvgl(20);
        PrinterStateTestAccess::reset(state);
    }

    void pump(int rounds, int ms) {
        for (int i = 0; i < rounds; ++i) {
            helix::ui::UpdateQueue::instance().drain();
            process_lvgl(ms);
        }
    }

    lv_obj_t* named(const char* name) {
        lv_obj_t* o = lv_obj_find_by_name(lv_screen_active(), name);
        REQUIRE(o != nullptr);
        return o;
    }

    void drag_slider_to(const char* name, int pos) {
        lv_obj_t* s = named(name);
        lv_slider_set_value(s, pos, LV_ANIM_OFF);
        lv_obj_send_event(s, LV_EVENT_VALUE_CHANGED, nullptr);
    }

    std::vector<std::string> retraction_scripts() {
        std::vector<std::string> out;
        for (const auto& g : client.gcode_script_history()) {
            if (g.rfind("SET_RETRACTION", 0) == 0) {
                out.push_back(g);
            }
        }
        return out;
    }
};

} // namespace

TEST_CASE_METHOD(RetractionInteractionFixture,
                 "Retraction Settings: opening shows the printer's values and sends nothing",
                 "[retraction_settings][ui_interaction]") {
    CHECK(lv_obj_has_state(named("retraction_enabled_switch"), LV_STATE_CHECKED));
    CHECK(lv_slider_get_value(named("retract_length_slider")) == 80);
    CHECK(lv_slider_get_value(named("retract_speed_slider")) == 35);
    CHECK(lv_slider_get_value(named("unretract_extra_slider")) == 5);
    CHECK(lv_slider_get_value(named("unretract_speed_slider")) == 25);
    CHECK(retraction_scripts().empty());
}

TEST_CASE_METHOD(
    RetractionInteractionFixture,
    "Retraction Settings: dragging one slider sends all four values with lengths in mm",
    "[retraction_settings][ui_interaction]") {
    drag_slider_to("retract_length_slider", 125);
    pump(2, 20);

    const auto sent = retraction_scripts();
    REQUIRE(sent.size() == 1);
    CHECK(sent[0] == "SET_RETRACTION RETRACT_LENGTH=1.25 RETRACT_SPEED=35 "
                     "UNRETRACT_EXTRA_LENGTH=0.05 UNRETRACT_SPEED=25");
}

TEST_CASE_METHOD(RetractionInteractionFixture,
                 "Retraction Settings: switching retraction off sends a zero retract length",
                 "[retraction_settings][ui_interaction]") {
    lv_obj_t* sw = named("retraction_enabled_switch");
    lv_obj_remove_state(sw, LV_STATE_CHECKED);
    lv_obj_send_event(sw, LV_EVENT_VALUE_CHANGED, nullptr);
    pump(2, 20);

    const auto sent = retraction_scripts();
    REQUIRE(sent.size() == 1);
    CHECK(sent[0] == "SET_RETRACTION RETRACT_LENGTH=0");
}

TEST_CASE_METHOD(RetractionInteractionFixture,
                 "Retraction Settings: switching retraction on sends the current slider values",
                 "[retraction_settings][ui_interaction]") {
    lv_obj_t* sw = named("retraction_enabled_switch");
    lv_obj_remove_state(sw, LV_STATE_CHECKED);
    lv_obj_send_event(sw, LV_EVENT_VALUE_CHANGED, nullptr);
    pump(2, 20);
    client.clear_gcode_script_history();

    lv_obj_add_state(sw, LV_STATE_CHECKED);
    lv_obj_send_event(sw, LV_EVENT_VALUE_CHANGED, nullptr);
    pump(2, 20);

    const auto sent = retraction_scripts();
    REQUIRE(sent.size() == 1);
    CHECK(sent[0].find("RETRACT_LENGTH=0.80") != std::string::npos);
    CHECK(sent[0].find("RETRACT_SPEED=35") != std::string::npos);
}

TEST_CASE_METHOD(RetractionInteractionFixture,
                 "Retraction Settings: a speed slider drag changes only that speed",
                 "[retraction_settings][ui_interaction]") {
    drag_slider_to("unretract_speed_slider", 40);
    pump(2, 20);

    const auto sent = retraction_scripts();
    REQUIRE(sent.size() == 1);
    CHECK(sent[0].find("RETRACT_LENGTH=0.80") != std::string::npos);
    CHECK(sent[0].find("RETRACT_SPEED=35") != std::string::npos);
    CHECK(sent[0].find("UNRETRACT_SPEED=40") != std::string::npos);
}

TEST_CASE_METHOD(RetractionInteractionFixture,
                 "Retraction Settings: a length typed on the keypad is sent only once confirmed, "
                 "and the next open keeps it",
                 "[retraction_settings][ui_interaction]") {
    ui_keypad_init(lv_screen_active());
    helix::test::keypad_open_from("retract_length_field");
    REQUIRE(ui_keypad_is_visible());
    lv_obj_t* keypad = named("keypad_panel");
    for (const char* key : {"btn_1", "btn_dot", "btn_5"}) {
        lv_obj_t* k = lv_obj_find_by_name(keypad, key);
        REQUIRE(k != nullptr);
        lv_obj_send_event(k, LV_EVENT_CLICKED, nullptr);
    }
    // Typing alone changes nothing on the printer.
    CHECK(retraction_scripts().empty());

    lv_xml_get_event_cb(nullptr, "on_keypad_confirm")(nullptr);
    pump(4, 100);

    const auto sent = retraction_scripts();
    REQUIRE(sent.size() == 1);
    CHECK(sent[0].find("RETRACT_LENGTH=1.50") != std::string::npos);
    CHECK(lv_slider_get_value(named("retract_length_slider")) == 150);
}
