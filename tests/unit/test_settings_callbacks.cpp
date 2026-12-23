// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2025-2026 356C LLC

#include "ui_modal.h"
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
#include "config.h"
#include "core/update_queue.h"
#include "display_settings_manager.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "input_settings_manager.h"
#include "input_settings_test_helpers.h"
#include "post_op_cooldown_manager.h"
#include "settings_manager.h"
#include "system_settings_manager.h"

#include <string>

#include "../catch_amalgamated.hpp"

// Every settings row lives on the page the settings tree puts it on.
//
// Rows keep their name= when they move between overlays, so the census builds
// each real overlay and looks each row up by name. A row left on its old page,
// or dropped on the way to its new one, fails here instead of vanishing
// silently from the UI.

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

// The Connection page's API Key row. Row callbacks are checked for every settings
// page in the census case of this file.

namespace {

struct ConnectionCallbacksFixture : LVGLUITestFixture {
    lv_obj_t* root_ = nullptr;
    lv_obj_t* panel_stub_ = nullptr;
    helix::Config* config_ = helix::Config::get_instance();

    ConnectionCallbacksFixture() {
        SettingsManager::instance().init_subjects();
        auto& panel = get_global_settings_panel();
        panel.init_subjects();
        panel_stub_ = lv_obj_create(test_screen());
        panel.setup(panel_stub_, test_screen());

        auto& overlay = helix::settings::get_connection_settings_overlay();
        overlay.init_subjects();
        overlay.register_callbacks();
        root_ = static_cast<lv_obj_t*>(
            lv_xml_create(test_screen(), "settings_connection_overlay", nullptr));
        REQUIRE(root_ != nullptr);
        overlay.on_activate();
        process_lvgl(5);
    }

    ~ConnectionCallbacksFixture() override {
        if (root_ && helix::test::widget_in_tree(root_)) {
            lv_obj_delete(root_);
        }
        if (panel_stub_ && helix::test::widget_in_tree(panel_stub_)) {
            lv_obj_delete(panel_stub_);
        }
        helix::ui::UpdateQueue::instance().drain();
        get_global_settings_panel().deinit_subjects();
        helix::ui::UpdateQueue::instance().drain();
    }
};

} // namespace

TEST_CASE_METHOD(ConnectionCallbacksFixture,
                 "Connection page: the API Key row says whether a key is set, never the key",
                 "[settings][connection_callbacks][api-key]") {
    const std::string key_path = config_->df() + "moonraker_api_key";
    const nlohmann::json* before = config_->try_get_json(key_path);
    const nlohmann::json saved = before ? *before : nlohmann::json(false);
    lv_obj_t* row = lv_obj_find_by_name(root_, "row_printer_api_key");
    REQUIRE(row != nullptr);
    lv_obj_t* description = lv_obj_find_by_name(row, "status");
    REQUIRE(description != nullptr);

    config_->set(key_path, false);
    helix::settings::get_connection_settings_overlay().on_activate();
    const std::string unset_text = lv_label_get_text(description);
    CHECK_FALSE(unset_text.empty());

    const std::string key = "0123456789abcdef0123456789abcdef";
    config_->set(key_path, key);
    helix::settings::get_connection_settings_overlay().on_activate();
    const std::string set_text = lv_label_get_text(description);
    CHECK_FALSE(set_text.empty());
    CHECK(set_text != unset_text);
    CHECK(set_text.find(key) == std::string::npos);
    CHECK(set_text.find(key.substr(0, 8)) == std::string::npos);

    config_->set(key_path, saved);
}

// The System page's controls act on what they show. These tests build the page the
// way the overlay does (callbacks registered, then the XML) and drive them.

namespace {

struct SystemCallbacksFixture : LVGLUITestFixture {
    lv_obj_t* root_ = nullptr;

    SystemCallbacksFixture() {
        SettingsManager::instance().init_subjects();
        get_global_settings_panel().init_subjects();
        helix::settings::get_system_settings_overlay().init_subjects();
        helix::settings::get_system_settings_overlay().register_callbacks();
        root_ = static_cast<lv_obj_t*>(
            lv_xml_create(test_screen(), "settings_system_overlay", nullptr));
        REQUIRE(root_ != nullptr);
        process_lvgl(5);
    }

    ~SystemCallbacksFixture() override {
        if (root_ && helix::test::widget_in_tree(root_)) {
            lv_obj_delete(root_);
        }
        helix::ui::UpdateQueue::instance().drain();
        get_global_settings_panel().deinit_subjects();
        helix::ui::UpdateQueue::instance().drain();
    }

    lv_obj_t* part(const char* row, const char* name) {
        lv_obj_t* r = lv_obj_find_by_name(root_, row);
        REQUIRE(r != nullptr);
        lv_obj_t* p = lv_obj_find_by_name(r, name);
        REQUIRE(p != nullptr);
        return p;
    }
};

} // namespace

TEST_CASE_METHOD(SystemCallbacksFixture, "System page: the telemetry toggle drives the setting",
                 "[settings][system_callbacks]") {
    auto& sys = SystemSettingsManager::instance();
    const bool before = sys.get_telemetry_enabled();

    lv_obj_t* toggle = part("row_telemetry", "toggle");
    lv_obj_add_state(toggle, LV_STATE_CHECKED);
    lv_obj_send_event(toggle, LV_EVENT_VALUE_CHANGED, nullptr);
    CHECK(sys.get_telemetry_enabled());

    lv_obj_remove_state(toggle, LV_STATE_CHECKED);
    lv_obj_send_event(toggle, LV_EVENT_VALUE_CHANGED, nullptr);
    CHECK_FALSE(sys.get_telemetry_enabled());

    sys.set_telemetry_enabled(before);
    helix::ui::UpdateQueue::instance().drain();
}

TEST_CASE_METHOD(SystemCallbacksFixture, "System page: the log-level dropdown applies its choice",
                 "[settings][system_callbacks]") {
    auto& sys = SystemSettingsManager::instance();
    const int before = sys.get_log_level_index();
    const int target = before == 2 ? 1 : 2;

    lv_obj_t* dropdown = part("row_log_level", "dropdown");
    lv_dropdown_set_selected(dropdown, static_cast<uint32_t>(target));
    lv_obj_send_event(dropdown, LV_EVENT_VALUE_CHANGED, nullptr);
    CHECK(sys.get_log_level_index() == target);

    sys.set_log_level_by_index(before);
}

// The Touch & Input page's controls act on the setting they show. These tests build
// the page the way the overlay does (callbacks registered, then the XML) and drive
// each one.

namespace {

struct TouchCallbacksFixture : LVGLUITestFixture {
    lv_obj_t* root_ = nullptr;

    TouchCallbacksFixture() {
        SettingsManager::instance().init_subjects();
        helix_test::reset_input_settings_to_defaults();
        get_global_settings_panel().init_subjects();
        helix::settings::get_touch_settings_overlay().init_subjects();
        helix::settings::get_touch_settings_overlay().register_callbacks();
        root_ =
            static_cast<lv_obj_t*>(lv_xml_create(test_screen(), "settings_touch_overlay", nullptr));
        REQUIRE(root_ != nullptr);
        process_lvgl(5);
    }

    ~TouchCallbacksFixture() override {
        dismiss_restart_prompt();
        if (root_ && helix::test::widget_in_tree(root_)) {
            lv_obj_delete(root_);
        }
        helix::ui::UpdateQueue::instance().drain();
        helix::settings::get_touch_settings_overlay().deinit_subjects();
        get_global_settings_panel().deinit_subjects();
        helix::ui::UpdateQueue::instance().drain();
    }

    lv_obj_t* part(const char* row, const char* name) {
        lv_obj_t* r = lv_obj_find_by_name(root_, row);
        REQUIRE(r != nullptr);
        lv_obj_t* p = lv_obj_find_by_name(r, name);
        REQUIRE(p != nullptr);
        return p;
    }

    void set_toggle(const char* row, bool on) {
        lv_obj_t* toggle = part(row, "toggle");
        if (on) {
            lv_obj_add_state(toggle, LV_STATE_CHECKED);
        } else {
            lv_obj_remove_state(toggle, LV_STATE_CHECKED);
        }
        lv_obj_send_event(toggle, LV_EVENT_VALUE_CHANGED, nullptr);
        helix::ui::UpdateQueue::instance().drain();
    }

    /// Drag a slider row to @p value and release it, which is when it commits.
    void release_slider(const char* row, int value) {
        lv_obj_t* slider = part(row, "slider");
        lv_slider_set_value(slider, value, LV_ANIM_OFF);
        lv_obj_send_event(slider, LV_EVENT_RELEASED, nullptr);
        helix::ui::UpdateQueue::instance().drain();
    }

    std::string slider_label(const char* row) {
        return lv_label_get_text(part(row, "value_label"));
    }

    bool restart_prompt_up() {
        return ModalStack::instance().top_dialog() != nullptr;
    }

    /// Answer the restart prompt with "Later" so the panel's handle is released.
    void dismiss_restart_prompt() {
        lv_obj_t* dialog = ModalStack::instance().top_dialog();
        if (!dialog) {
            return;
        }
        if (lv_obj_t* later = lv_obj_find_by_name(dialog, "btn_secondary")) {
            lv_obj_send_event(later, LV_EVENT_CLICKED, nullptr);
        }
        helix::ui::UpdateQueue::instance().drain();
        ModalStack::instance().clear();
    }
};

} // namespace

TEST_CASE_METHOD(TouchCallbacksFixture, "Touch page: each toggle drives its setting",
                 "[settings][touch_callbacks]") {
    struct Toggle {
        const char* row;
        bool (*get)();
        bool asks_restart;
    };
    static constexpr Toggle kToggles[] = {
        {"row_debug_touches",
         [] { return helix::InputSettingsManager::instance().get_debug_touches(); }, false},
        {"row_home_edit_mode",
         [] { return helix::InputSettingsManager::instance().get_home_edit_mode_enabled(); },
         false},
        {"row_scroll_guard",
         [] { return helix::InputSettingsManager::instance().get_scroll_guard(); }, true},
        {"row_page_scroll_buttons",
         [] { return DisplaySettingsManager::instance().get_page_scroll_buttons(); }, false},
        {"row_hide_keyboard_with_hardware",
         [] { return DisplaySettingsManager::instance().get_hide_keyboard_with_hardware(); },
         false},
    };
    for (const Toggle& t : kToggles) {
        CAPTURE(t.row);
        const bool before = t.get();
        for (bool on : {!before, before}) {
            set_toggle(t.row, on);
            CHECK(t.get() == on);
            CHECK(restart_prompt_up() == t.asks_restart);
            dismiss_restart_prompt();
        }
    }
}

TEST_CASE_METHOD(TouchCallbacksFixture, "Touch page: each slider applies live without a restart",
                 "[settings][touch_callbacks]") {
    struct Slider {
        const char* row;
        int released;
        int set_elsewhere;
        int (*get)();
        void (*set)(int);
    };
    static constexpr Slider kSliders[] = {
        {"row_scroll_limit", 15, 4,
         [] { return helix::InputSettingsManager::instance().get_scroll_limit(); },
         [](int v) { helix::InputSettingsManager::instance().set_scroll_limit(v); }},
        {"row_long_press_time", 700, 500,
         [] { return helix::InputSettingsManager::instance().get_long_press_time(); },
         [](int v) { helix::InputSettingsManager::instance().set_long_press_time(v); }},
    };
    for (const Slider& sl : kSliders) {
        CAPTURE(sl.row);
        release_slider(sl.row, sl.released);
        CHECK(sl.get() == sl.released);
        CHECK(slider_label(sl.row) == std::to_string(sl.released));
        CHECK_FALSE(restart_prompt_up());

        // The readout binds the setting, so a change made anywhere else shows too.
        sl.set(sl.set_elsewhere);
        CHECK(slider_label(sl.row) == std::to_string(sl.set_elsewhere));
    }
}
