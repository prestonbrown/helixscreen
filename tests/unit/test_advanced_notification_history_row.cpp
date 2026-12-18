// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_advanced_notification_history_row.cpp
 * @brief The Advanced panel's Notification History row is the way into
 *        notification history when the home screen carries no bell widget.
 *
 * The row shows only while no notifications widget holds a cell on any home
 * page; an entry that is enabled but unplaced draws no bell, so it counts as
 * absent.
 */

#include "ui_nav_manager.h"
#include "ui_panel_advanced.h"
#include "ui_spoolman_overlay.h"

#include "../lvgl_ui_test_fixture.h"
#include "config.h"
#include "core/static_panel_registry.h"
#include "grid_layout.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "panel_widget_config.h"
#include "panel_widget_manager.h"
#include "panel_widget_registry.h"
#include "settings_manager.h"

#include <string>
#include <utility>

#include "../catch_amalgamated.hpp"

using namespace helix;

namespace {

constexpr int kTpc = GridLayout::TRACKS_PER_CELL;

nlohmann::json bell(bool enabled, int col, int row) {
    return {{"id", "notifications"}, {"enabled", enabled}, {"col", col}, {"row", row},
            {"colspan", kTpc},       {"rowspan", kTpc}};
}

bool bell_placed() {
    return PanelWidgetManager::instance().get_widget_config("home").is_placed("notifications");
}

/// A two-page home layout with @p second_page_widgets on the second page.
nlohmann::json home_layout(nlohmann::json second_page_widgets) {
    return {{"main_page_index", 0},
            {"next_page_id", 2},
            {"pages",
             {{{"id", "main"}, {"widgets", nlohmann::json::array()}},
              {{"id", "second"}, {"widgets", std::move(second_page_widgets)}}}}};
}

/// Holds the active printer's home layout for the test and puts it back after.
struct ScopedHomeLayout {
    Config* cfg = Config::get_instance();
    std::string key = cfg->df() + "panel_widgets/home";
    nlohmann::json saved = cfg->get<nlohmann::json>(key, nlohmann::json());
    ~ScopedHomeLayout() {
        set(saved);
    }
    void set(const nlohmann::json& home) {
        cfg->set<nlohmann::json>(key, home);
        PanelWidgetManager::instance().clear_panel_config("home");
        PanelWidgetManager::instance().get_widget_config("home").mark_dirty();
    }
};

struct NotificationRowFixture : LVGLUITestFixture {
    ScopedHomeLayout home;
    lv_obj_t* root = nullptr;

    NotificationRowFixture() {
        init_widget_registrations();
        init_global_advanced_panel(state(), nullptr);
        get_global_advanced_panel().init_subjects();
        root = static_cast<lv_obj_t*>(lv_xml_create(lv_screen_active(), "advanced_panel", nullptr));
        REQUIRE(root != nullptr);
    }

    ~NotificationRowFixture() override {
        lv_obj_delete(root);
        StaticPanelRegistry::instance().destroy_all();
    }

    bool row_hidden_after_activate() {
        get_global_advanced_panel().on_activate();
        process_lvgl(10);
        lv_obj_t* row = lv_obj_find_by_name(root, "row_notification_history");
        REQUIRE(row != nullptr);
        for (lv_obj_t* obj = row; obj && obj != root; obj = lv_obj_get_parent(obj)) {
            if (lv_obj_is_hidden(obj)) {
                return true;
            }
        }
        return false;
    }
};

} // namespace

TEST_CASE_METHOD(NotificationRowFixture,
                 "Advanced Notification History row shows only without a placed bell",
                 "[advanced][notifications]") {
    SECTION("a bell on a secondary page hides the row") {
        home.set(home_layout(nlohmann::json::array({bell(true, 0, 0)})));
        REQUIRE(bell_placed());
        CHECK(row_hidden_after_activate());
    }

    SECTION("a second bell copy alone hides the row") {
        nlohmann::json copy = bell(true, 0, 0);
        copy["id"] = "notifications:2";
        home.set(home_layout(nlohmann::json::array({bell(false, -1, -1), copy})));
        REQUIRE_FALSE(bell_placed());
        CHECK(row_hidden_after_activate());
    }

    SECTION("a removed bell shows the row") {
        home.set(home_layout(nlohmann::json::array({bell(false, 0, 0)})));
        REQUIRE_FALSE(bell_placed());
        CHECK_FALSE(row_hidden_after_activate());
    }

    SECTION("an enabled but unplaced bell shows the row") {
        home.set(home_layout(nlohmann::json::array({bell(true, -1, -1)})));
        CHECK_FALSE(row_hidden_after_activate());
    }

    SECTION("re-adding the bell hides the row on the next activation") {
        home.set(home_layout(nlohmann::json::array({bell(false, 0, 0)})));
        REQUIRE_FALSE(row_hidden_after_activate());
        home.set(home_layout(nlohmann::json::array({bell(true, 0, 0)})));
        CHECK(row_hidden_after_activate());
    }
}

TEST_CASE_METHOD(NotificationRowFixture,
                 "Host Terminal row shows where it runs once its HOST ACCESS switch is on",
                 "[advanced][host_terminal]") {
    auto& settings = SettingsManager::instance();
    settings.init_subjects();
    settings.set_host_terminal_enabled(false);
    lv_subject_t* supported = lv_xml_get_subject(nullptr, "platform_host_terminal_supported");
    REQUIRE(supported != nullptr);
    const int supported_before = lv_subject_get_int(supported);
    lv_subject_set_int(supported, 1);
    auto* panel =
        static_cast<lv_obj_t*>(lv_xml_create(lv_screen_active(), "advanced_panel", nullptr));
    REQUIRE(panel != nullptr);
    lv_obj_t* row = lv_obj_find_by_name(panel, "row_host_terminal");
    lv_obj_t* opt_in = lv_obj_find_by_name(panel, "row_host_terminal_enabled");
    REQUIRE(row != nullptr);
    REQUIRE(opt_in != nullptr);
    lv_obj_t* sw = lv_obj_find_by_name(opt_in, "toggle");
    REQUIRE(sw != nullptr);
    CHECK(lv_obj_is_hidden(row));

    lv_obj_add_state(sw, LV_STATE_CHECKED);
    lv_obj_send_event(sw, LV_EVENT_VALUE_CHANGED, nullptr);
    CHECK(settings.get_host_terminal_enabled());
    CHECK_FALSE(lv_obj_is_hidden(row));

    lv_subject_set_int(supported, 0);
    CHECK(lv_obj_is_hidden(row));

    lv_obj_delete(panel);
    lv_subject_set_int(supported, supported_before);
    settings.set_host_terminal_enabled(false);
}

namespace {

/// True when @p obj or a descendant runs @p cb on a click.
bool clicks_run(lv_obj_t* obj, lv_event_cb_t cb) {
    for (uint32_t i = 0; i < lv_obj_get_event_count(obj); ++i) {
        lv_event_dsc_t* dsc = lv_obj_get_event_dsc(obj, i);
        if (lv_event_dsc_get_cb(dsc) == cb) {
            return true;
        }
    }
    for (uint32_t i = 0; i < lv_obj_get_child_count(obj); ++i) {
        if (clicks_run(lv_obj_get_child(obj, static_cast<int32_t>(i)), cb)) {
            return true;
        }
    }
    return false;
}

} // namespace

TEST_CASE_METHOD(NotificationRowFixture,
                 "Advanced Shutdown and Reboot rows each run their own intent",
                 "[advanced][power]") {
    for (const auto& [row_name, cb_name] :
         {std::pair<const char*, const char*>{"row_shutdown", "on_advanced_shutdown_clicked"},
          {"row_reboot", "on_advanced_reboot_clicked"}}) {
        CAPTURE(row_name);
        lv_event_cb_t cb = lv_xml_get_event_cb(nullptr, cb_name);
        REQUIRE(cb != nullptr);
        lv_obj_t* row = lv_obj_find_by_name(root, row_name);
        REQUIRE(row != nullptr);
        CHECK(clicks_run(row, cb));
    }
}

TEST_CASE_METHOD(NotificationRowFixture,
                 "The calibration screen's First-layer coach tile has its callback registered",
                 "[advanced][first_layer_coach]") {
    // The tile lives on the calibration hub, whose XML names this callback;
    // the Advanced panel registers it.
    CHECK(lv_xml_get_event_cb(nullptr, "on_first_layer_coach_clicked") != nullptr);
}

TEST_CASE_METHOD(NotificationRowFixture,
                 "Advanced Spoolman Not configured row opens the Spoolman setup",
                 "[advanced][spoolman]") {
    lv_subject_t* has = lv_xml_get_subject(nullptr, "printer_has_spoolman");
    REQUIRE(has != nullptr);
    const int before = lv_subject_get_int(has);
    lv_subject_set_int(has, 0);
    process_lvgl(10);

    lv_obj_t* row = lv_obj_find_by_name(root, "row_no_spoolman");
    REQUIRE(row != nullptr);
    get_global_advanced_panel().setup(root, lv_screen_active());
    CHECK_FALSE(helix::ui::get_spoolman_overlay().is_visible());

    lv_obj_send_event(row, LV_EVENT_CLICKED, nullptr);
    process_lvgl(10);

    CHECK(helix::ui::get_spoolman_overlay().is_visible());
    lv_obj_t* card = lv_obj_find_by_name(lv_screen_active(), "setup_card");
    REQUIRE(card != nullptr);
    CHECK_FALSE(lv_obj_is_hidden(card));

    NavigationManager::instance().go_back();
    process_lvgl(10);
    lv_subject_set_int(has, before);
}
