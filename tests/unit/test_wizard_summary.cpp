// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_modal.h"
#include "ui_wizard_summary.h"
#include "ui_wizard_telemetry.h"

#include "../lvgl_ui_test_fixture.h"
#include "config.h"
#include "core/update_queue.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "system_settings_manager.h"

#include <string>

#include "../catch_amalgamated.hpp"

using namespace helix;

TEST_CASE_METHOD(LVGLUITestFixture, "Summary asks for telemetry only on the first printer",
                 "[wizard][summary]") {
    auto* cfg = Config::get_instance();
    const nlohmann::json printers_before = cfg->get<nlohmann::json>("/printers", nlohmann::json());
    auto* step = get_wizard_summary_step();
    step->register_callbacks();

    auto row_shown = [&](const char* name) {
        lv_obj_t* root = step->create(test_screen());
        REQUIRE(root != nullptr);
        lv_obj_t* obj = lv_obj_find_by_name(root, name);
        REQUIRE(obj != nullptr);
        const bool shown = !lv_obj_is_hidden(obj);
        step->cleanup();
        lv_obj_delete(root);
        return shown;
    };

    nlohmann::json one = nlohmann::json::object();
    one["default"] = nlohmann::json::object();
    cfg->set<nlohmann::json>("/printers", one);
    CHECK(row_shown("telemetry_opt_in_rows"));
    CHECK(row_shown("telemetry_divider"));

    nlohmann::json two = one;
    two["second"] = nlohmann::json::object();
    cfg->set<nlohmann::json>("/printers", two);
    CHECK_FALSE(row_shown("telemetry_opt_in_rows"));
    CHECK_FALSE(row_shown("telemetry_divider"));

    cfg->set<nlohmann::json>("/printers", printers_before);
}

TEST_CASE_METHOD(LVGLUITestFixture,
                 "The wizard's update channel row opens on the stored channel, wired to Settings'",
                 "[wizard][summary][update_channel]") {
    auto* cfg = Config::get_instance();
    const nlohmann::json printers_before = cfg->get<nlohmann::json>("/printers", nlohmann::json());
    nlohmann::json one = nlohmann::json::object();
    one["default"] = nlohmann::json::object();
    cfg->set<nlohmann::json>("/printers", one);
    auto& system = helix::SystemSettingsManager::instance();
    const int channel_before = system.get_update_channel();
    system.set_update_channel(1); // Beta

    auto check_step = [&](helix::wizard::Step* step, const char* holder) {
        CAPTURE(holder != nullptr);
        // Each step registers the row's callback itself, whichever page opened first.
        lv_xml_register_event_cb(nullptr, "on_about_update_channel_changed", nullptr);
        REQUIRE(lv_xml_get_event_cb(nullptr, "on_about_update_channel_changed") == nullptr);
        step->register_callbacks();
        CHECK(lv_xml_get_event_cb(nullptr, "on_about_update_channel_changed") != nullptr);
        lv_obj_t* root = step->create(test_screen());
        REQUIRE(root != nullptr);
        if (holder) {
            // Asked beside the telemetry opt-in, which the first printer shows.
            lv_obj_t* box = lv_obj_find_by_name(root, holder);
            REQUIRE(box != nullptr);
            CHECK_FALSE(lv_obj_is_hidden(box));
        }
        lv_obj_t* row = lv_obj_find_by_name(root, "row_update_channel");
        REQUIRE(row != nullptr);
        CHECK(lv_dropdown_get_selected(lv_obj_find_by_name(row, "dropdown")) == 1);
        step->cleanup();
        lv_obj_delete(root);
    };
    check_step(get_wizard_summary_step(), "telemetry_opt_in_rows");
    check_step(get_wizard_telemetry_step(), nullptr);

    system.set_update_channel(channel_before);
    cfg->set<nlohmann::json>("/printers", printers_before);
}

TEST_CASE_METHOD(LVGLUITestFixture,
                 "Updates & Data and Review show statistics, and its (i) explains them",
                 "[xml][settings][setting_toggle_row][wizard][telemetry]") {
    auto* cfg = Config::get_instance();
    const nlohmann::json printers_before = cfg->get<nlohmann::json>("/printers", nlohmann::json());
    cfg->set<nlohmann::json>("/printers", nlohmann::json{{"default", nlohmann::json::object()}});

    helix::wizard::Step* steps[] = {get_wizard_telemetry_step(), get_wizard_summary_step()};
    for (helix::wizard::Step* step : steps) {
        CAPTURE(step->component_name());
        step->register_callbacks();
        lv_obj_t* root = step->create(test_screen());
        REQUIRE(root != nullptr);
        lv_obj_t* telemetry = lv_obj_find_by_name(root, "row_telemetry");
        REQUIRE(telemetry != nullptr);
        for (lv_obj_t* o = telemetry; o && o != root; o = lv_obj_get_parent(o)) {
            CHECK_FALSE(lv_obj_is_hidden(o));
        }

        lv_obj_send_event(lv_obj_find_by_name(telemetry, "info_modal_btn"), LV_EVENT_CLICKED,
                          nullptr);
        CHECK(ModalStack::instance().dialog_for_component("telemetry_info_modal") != nullptr);
        Modal::hide(ModalStack::instance().top_dialog());
        process_lvgl(5);
        step->cleanup();
        lv_obj_delete(root);
    }
    cfg->set<nlohmann::json>("/printers", printers_before);
    helix::ui::UpdateQueue::instance().drain();
}
