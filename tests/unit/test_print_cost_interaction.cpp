// SPDX-License-Identifier: GPL-3.0-or-later
// Interaction tests for the Print Cost overlay: what a price, power or electricity entry on
// the keypad stores for its own row only, and what a currency pick stores.

#include "ui_component_keypad.h"
#include "ui_nav_manager.h"
#include "ui_settings_print_cost.h"

#include "../lvgl_ui_test_fixture.h"
#include "core/static_panel_registry.h"
#include "core/update_queue.h"
#include "settings_manager.h"

#include <array>
#include <string>

#include "../catch_amalgamated.hpp"

using namespace helix;

namespace {

struct PrintCostInteractionFixture : LVGLUITestFixture {
    std::array<lv_obj_t*, kUiPanelCount> panels{};

    PrintCostInteractionFixture() {
        for (auto& p : panels) {
            p = lv_obj_create(lv_screen_active());
        }
        NavigationManager::instance().set_panels(panels.data());
        // Every row starts unset so a stored value can only come from the click under test.
        auto& settings = SettingsManager::instance();
        settings.set_cost_price_per_kg("", 0.0);
        for (const char* m : SettingsManager::kCostMaterials) {
            settings.set_cost_price_per_kg(m, 0.0);
        }
        settings.set_cost_watts(0.0);
        settings.set_cost_price_per_kwh(0.0);
        settings.set_cost_currency("USD");

        REQUIRE(helix::settings::get_print_cost_overlay().show(lv_screen_active()));
        pump();
        ui_keypad_init(lv_screen_active());
    }

    ~PrintCostInteractionFixture() {
        ui_keypad_hide();
        StaticPanelRegistry::instance().destroy_all();
        helix::ui::UpdateQueue::instance().drain();
        process_lvgl(20);
    }

    void pump() {
        for (int i = 0; i < 4; ++i) {
            helix::ui::UpdateQueue::instance().drain();
            process_lvgl(50);
        }
    }

    lv_obj_t* named(const char* name) {
        lv_obj_t* o = lv_obj_find_by_name(lv_screen_active(), name);
        REQUIRE(o != nullptr);
        return o;
    }

    /// Taps the row's value field, which opens the keypad for that row's setting.
    void open_keypad_from(const char* row) {
        ui_keypad_hide();
        helix::ui::UpdateQueue::instance().drain();
        lv_obj_t* field = lv_obj_find_by_name(named(row), "value_field");
        REQUIRE(field != nullptr);
        lv_obj_send_event(field, LV_EVENT_CLICKED, nullptr);
        helix::ui::UpdateQueue::instance().drain();
        REQUIRE(ui_keypad_is_visible());
    }

    /// Taps the row, types the keys on the open keypad, and presses confirm.
    void enter(const char* row, std::initializer_list<const char*> keys) {
        open_keypad_from(row);
        lv_obj_t* keypad = named("keypad_panel");
        for (const char* key : keys) {
            lv_obj_t* k = lv_obj_find_by_name(keypad, key);
            REQUIRE(k != nullptr);
            lv_obj_send_event(k, LV_EVENT_CLICKED, nullptr);
        }
        lv_xml_get_event_cb(nullptr, "on_keypad_confirm")(nullptr);
        pump();
    }

    static const char* shown(const char* subject) {
        lv_subject_t* s = lv_xml_get_subject(nullptr, subject);
        REQUIRE(s != nullptr);
        return lv_subject_get_string(s);
    }
};

} // namespace

TEST_CASE_METHOD(PrintCostInteractionFixture,
                 "Print Cost: each keypad entry stores its own row's setting and no other",
                 "[print_cost][ui_interaction][panel_interaction]") {
    struct Row {
        const char* row;
        std::initializer_list<const char*> keys;
        double pla, petg, fallback, watts, kwh; ///< stored after this entry
    };
    const Row rows[] = {
        {"row_cost_price_PLA", {"btn_2", "btn_4", "btn_dot", "btn_9", "btn_9"}, 24.99, 0, 0, 0, 0},
        {"row_cost_price_default", {"btn_3", "btn_0"}, 24.99, 0, 30, 0, 0},
        {"row_cost_watts", {"btn_2", "btn_5", "btn_0"}, 24.99, 0, 30, 250, 0},
        {"row_cost_kwh", {"btn_0", "btn_dot", "btn_1", "btn_5"}, 24.99, 0, 30, 250, 0.15},
    };
    auto& settings = SettingsManager::instance();
    for (const Row& row : rows) {
        INFO(row.row);
        enter(row.row, row.keys);
        CHECK(settings.get_cost_price_per_kg("PLA") == Catch::Approx(row.pla));
        CHECK(settings.get_cost_price_per_kg("PETG") == row.petg);
        CHECK(settings.get_cost_price_per_kg("") == Catch::Approx(row.fallback));
        CHECK(settings.get_cost_watts() == Catch::Approx(row.watts));
        CHECK(settings.get_cost_price_per_kwh() == Catch::Approx(row.kwh));
    }
    CHECK(std::string(shown("print_cost_price_PLA")) == "24.99");
}

TEST_CASE_METHOD(PrintCostInteractionFixture, "Print Cost: picking a currency stores its code",
                 "[print_cost][ui_interaction][panel_interaction]") {
    lv_obj_t* dd = lv_obj_find_by_name(named("row_cost_currency"), "dropdown");
    REQUIRE(dd != nullptr);
    REQUIRE(SettingsManager::instance().get_cost_currency() == "USD");

    lv_dropdown_set_selected(dd, 1);
    lv_obj_send_event(dd, LV_EVENT_VALUE_CHANGED, nullptr);
    helix::ui::UpdateQueue::instance().drain();

    CHECK(SettingsManager::instance().get_cost_currency() == "EUR");
}
