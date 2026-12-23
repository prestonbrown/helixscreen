// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_settings_page_rows.cpp
 * @brief Every settings row lives on the page the settings tree puts it on.
 *
 * Rows keep their name= when they move between overlays, so the census builds
 * each real overlay and looks each row up by name. A row left on its old page,
 * or dropped on the way to its new one, fails here instead of vanishing
 * silently from the UI.
 */

#include "ui_nav_manager.h"
#include "ui_panel_settings.h"
#include "ui_settings_appearance.h"
#include "ui_settings_connection.h"
#include "ui_settings_display.h"
#include "ui_settings_printing.h"
#include "ui_settings_system.h"
#include "ui_settings_touch.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/widget_in_tree.h"
#include "core/update_queue.h"
#include "display_settings_manager.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "post_op_cooldown_manager.h"
#include "settings_manager.h"

#include "../catch_amalgamated.hpp"

namespace {

struct PageRowsFixture : LVGLUITestFixture {
    lv_obj_t* root_ = nullptr;

    PageRowsFixture() {
        SettingsManager::instance().init_subjects();
        get_global_settings_panel().init_subjects();
    }

    ~PageRowsFixture() override {
        if (root_ && helix::test::widget_in_tree(root_)) {
            lv_obj_delete(root_);
        }
        helix::ui::UpdateQueue::instance().drain();
        get_global_settings_panel().deinit_subjects();
        helix::ui::UpdateQueue::instance().drain();
    }

    void build(const char* view) {
        if (root_ && helix::test::widget_in_tree(root_)) {
            lv_obj_delete(root_);
        }
        root_ = static_cast<lv_obj_t*>(lv_xml_create(test_screen(), view, nullptr));
        REQUIRE(root_ != nullptr);
        process_lvgl(5);
    }

    bool has(const char* row) const {
        return lv_obj_find_by_name(root_, row) != nullptr;
    }

    lv_obj_t* dropdown(const char* row) const {
        lv_obj_t* row_obj = lv_obj_find_by_name(root_, row);
        REQUIRE(row_obj != nullptr);
        lv_obj_t* dd = lv_obj_find_by_name(row_obj, "dropdown");
        REQUIRE(dd != nullptr);
        return dd;
    }
};

} // namespace

// An unregistered callback is skipped when the XML is built, so the row stays on
// screen and does nothing.
TEST_CASE_METHOD(PageRowsFixture, "settings pages: every action row runs its callback",
                 "[settings][settings_pages][connection_callbacks][system_callbacks]"
                 "[touch_callbacks]") {
    helix::settings::get_connection_settings_overlay().register_callbacks();
    helix::settings::get_system_settings_overlay().register_callbacks();
    helix::settings::get_touch_settings_overlay().register_callbacks();

    struct Binding {
        const char* view;
        const char* row;
        const char* callback;
    };
    static constexpr Binding kBindings[] = {
        {"settings_connection_overlay", "row_network", "on_network_clicked"},
        {"settings_connection_overlay", "row_printers", "on_printers_clicked"},
        {"settings_connection_overlay", "row_printer_host", "on_change_host_clicked"},
        // The key is edited beside the host, in the same dialog.
        {"settings_connection_overlay", "row_printer_api_key", "on_change_host_clicked"},
        {"settings_connection_overlay", "row_screen_sharing", "on_screen_sharing_clicked"},
        {"settings_system_overlay", "row_security", "on_security_clicked"},
        {"settings_system_overlay", "row_performance", "on_system_performance_clicked"},
        {"settings_system_overlay", "row_telemetry_view_data", "on_telemetry_view_data"},
        {"settings_system_overlay", "row_restart_helix", "on_restart_helix_settings_clicked"},
        {"settings_system_overlay", "row_factory_reset", "on_factory_reset_clicked"},
        {"settings_touch_overlay", "row_touch_calibration", "on_touch_calibration_clicked"},
    };
    for (const Binding& b : kBindings) {
        CAPTURE(b.view, b.row, b.callback);
        build(b.view);
        lv_obj_t* row = lv_obj_find_by_name(root_, b.row);
        REQUIRE(row != nullptr);
        lv_event_cb_t cb = lv_xml_get_event_cb(nullptr, b.callback);
        REQUIRE(cb != nullptr);
        bool attached = false;
        for (uint32_t i = 0; i < lv_obj_get_event_count(row); ++i) {
            attached = attached || lv_event_dsc_get_cb(lv_obj_get_event_dsc(row, i)) == cb;
        }
        CHECK(attached);
    }
}

TEST_CASE_METHOD(PageRowsFixture, "Number slots from 0 row writes the setting",
                 "[settings][settings_pages][numbering]") {
    auto& page = helix::settings::get_printing_settings_overlay();
    page.show(test_screen());
    process_lvgl(5);
    lv_obj_t* row = lv_obj_find_by_name(lv_screen_active(), "row_number_lanes_from_zero");
    REQUIRE(row != nullptr);
    lv_obj_t* toggle = lv_obj_find_by_name(row, "toggle");
    REQUIRE(toggle != nullptr);

    auto& settings = SettingsManager::instance();
    settings.set_number_lanes_from_zero(false);
    process_lvgl(5);
    lv_obj_add_state(toggle, LV_STATE_CHECKED);
    lv_obj_send_event(toggle, LV_EVENT_VALUE_CHANGED, nullptr);
    CHECK(settings.get_number_lanes_from_zero());

    settings.set_number_lanes_from_zero(false);
    NavigationManager::instance().go_back();
    process_lvgl(5);
}

// The page callbacks and Web Setup both act through these helpers.
TEST_CASE_METHOD(PageRowsFixture, "settings helpers do what the page's controls promise",
                 "[settings][settings_pages]") {
    SECTION("dark mode saves the choice") {
        auto& display = DisplaySettingsManager::instance();
        const bool saved = display.get_dark_mode();
        helix::settings::apply_dark_mode(!saved);
        const bool stored = display.get_dark_mode();
        helix::settings::apply_dark_mode(saved);
        CHECK(stored == !saved);
    }
    SECTION("turning auto cooldown off stops a countdown already running") {
        auto& cooldown = PostOpCooldownManager::instance();
        cooldown.init();
        helix::settings::apply_filament_auto_cooldown(true);
        cooldown.schedule();
        helix::ui::UpdateQueue::instance().drain();
        process_lvgl(10);
        REQUIRE(cooldown.has_pending_timer());

        helix::settings::apply_filament_auto_cooldown(false);
        helix::ui::UpdateQueue::instance().drain();
        process_lvgl(10);
        const bool still_pending = cooldown.has_pending_timer();
        helix::settings::apply_filament_auto_cooldown(true);
        cooldown.cancel();
        helix::ui::UpdateQueue::instance().drain();
        CHECK_FALSE(still_pending);
    }
    SECTION("the sleep row reads the saved timeout's position") {
        auto& display = DisplaySettingsManager::instance();
        const int saved = display.get_display_sleep_sec();
        display.set_display_sleep_sec(600);
        const int index = helix::settings::display_sleep_index();
        display.set_display_sleep_sec(saved);
        REQUIRE(DisplaySettingsManager::sleep_seconds_to_index(600) != 0);
        CHECK(index == DisplaySettingsManager::sleep_seconds_to_index(600));
    }
}
