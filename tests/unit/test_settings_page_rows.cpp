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
#include "ui_settings_display.h"
#include "ui_settings_hardware.h"
#include "ui_settings_printing.h"
#include "ui_settings_safety.h"
#include "ui_settings_sound.h"
#include "ui_settings_touch.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/widget_in_tree.h"
#include "audio_settings_manager.h"
#include "core/update_queue.h"
#include "display_settings_manager.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "post_op_cooldown_manager.h"
#include "settings_manager.h"
#include "storage_report.h"

#include <array>
#include <string>
#include <vector>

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

lv_subject_t* named_subject(const char* name) {
    lv_subject_t* subject = lv_xml_get_subject(nullptr, name);
    REQUIRE(subject != nullptr);
    return subject;
}

std::string options_of(lv_obj_t* dd) {
    return lv_dropdown_get_options(dd);
}

struct Placement {
    const char* view;
    std::vector<const char*> rows;
    std::vector<const char*> absent = {}; ///< rows that live on another page
};

} // namespace

TEST_CASE_METHOD(PageRowsFixture, "settings pages: every row lives on its page, and only there",
                 "[settings][settings_pages][plugin_feature]") {
    const std::vector<Placement> placements = {
        {"settings_display_overlay",
         {"row_display_rotation", "row_ui_scale", "row_brightness", "row_display_dim",
          "row_display_sleep", "row_screensaver", "btn_test_screensaver",
          "row_screensaver_print_progress", "row_sleep_while_printing", "row_chamber_light_sleep",
          "row_chamber_light_sleep_delay"},
         {"row_sounds", "row_dark_mode", "row_page_scroll_buttons"}},
        {"settings_appearance_overlay",
         {"row_dark_mode", "row_theme_settings", "row_animations", "row_widget_labels",
          "row_speed_flow_units", "row_bed_mesh_mode"},
         {"row_language", "row_system_keyboard", "row_brightness"}},
        {"settings_sound_overlay",
         {"row_sounds", "row_volume", "row_ui_sounds", "row_sound_theme", "row_audio_device",
          "row_preview_sounds", "row_test_tracker"}},
        {"settings_language_time_overlay", {"row_language", "row_timezone", "row_time_format"}},
        {"settings_touch_overlay",
         {"row_system_keyboard", "row_keep_navbar", "row_page_scroll_buttons"}},
        {"settings_connection_overlay",
         {"row_network", "row_printer_host", "row_printers", "row_screen_sharing"}},
        {"settings_screen_sharing_overlay",
         {"row_remote_screen", "row_remote_webcam", "row_remote_control", "row_remote_pair_code",
          "row_remote_forget"}},
        {"settings_updates_overlay",
         {"row_update_channel", "row_check_updates", "row_install_update",
          "row_updates_unavailable"}},
        {"about_settings_overlay", {"row_version"}, {"row_check_updates"}},
        // Each plugin feature's switch is on the page its PluginFeatureHome opens:
        // Devices, Safety, System > Storage.
        {"settings_hardware_overlay",
         {"row_print_photos"},
         {"row_printers", "row_spoolman_settings"}},
        // Spoolman sits with the other filament rows on Printing.
        {"settings_printing_overlay", {"row_spoolman_settings", "row_material_temps"}},
        {"settings_safety_overlay", {"row_fit_check_blocks_autostart"}},
        {"settings_system_overlay",
         {"row_storage"},
         {"row_network", "row_printer_host", "row_touch_input"}},
        {"settings_storage_overlay", {"row_storage_auto_cleanup"}},
    };
    for (const auto& p : placements) {
        build(p.view);
        for (const char* row : p.rows) {
            CAPTURE(p.view, row);
            CHECK(has(row));
        }
        for (const char* row : p.absent) {
            CAPTURE(p.view, row);
            CHECK_FALSE(has(row));
        }
    }
}

TEST_CASE_METHOD(PageRowsFixture, "settings pages: Storage has a row for every consumer",
                 "[settings][settings_pages][plugin_storage]") {
    build("settings_storage_overlay");
    for (const auto& consumer : helix::storage::kConsumers) {
        const std::string clean = std::string("storage_clean_") + consumer.key;
        CAPTURE(clean);
        CHECK(has(clean.c_str()));
    }
}

TEST_CASE_METHOD(PageRowsFixture, "settings pages: speaker chip path opens Sound",
                 "[settings][settings_pages]") {
    // Slot 0 of the navigation stack is the active main panel; an overlay pushed
    // over nothing would sit there and read as the base.
    std::array<lv_obj_t*, kUiPanelCount> panels{};
    for (auto& p : panels) {
        p = lv_obj_create(test_screen());
    }
    NavigationManager::instance().set_panels(panels.data());

    // The printer manager's speaker chip opens the page this way.
    auto& sound = helix::settings::get_sound_settings_overlay();
    sound.show(test_screen());
    helix::ui::UpdateQueue::instance().drain();
    process_lvgl(5);

    const auto names = NavigationManager::instance().overlay_stack_names();
    REQUIRE_FALSE(names.empty());
    CAPTURE(names.back());
    CHECK(names.back().find("sound") != std::string::npos);

    // The volume readout binds settings_volume, so a drag tick's preview shows.
    lv_obj_t* volume = lv_obj_find_by_name(lv_screen_active(), "row_volume");
    REQUIRE(volume != nullptr);
    lv_obj_t* readout = lv_obj_find_by_name(volume, "value_label");
    REQUIRE(readout != nullptr);
    const int before = AudioSettingsManager::instance().get_volume();
    CHECK(std::string(lv_label_get_text(readout)) == std::to_string(before) + "%");
    AudioSettingsManager::instance().preview_volume(37);
    CHECK(std::string(lv_label_get_text(readout)) == "37%");
    AudioSettingsManager::instance().preview_volume(before);

    NavigationManager::instance().go_back();
    helix::ui::UpdateQueue::instance().drain();
    process_lvgl(5);
    lv_obj_t* cached = nullptr;
    sound.destroy_overlay_ui(cached);
    helix::ui::UpdateQueue::instance().drain();
    process_lvgl(5);
}

TEST_CASE_METHOD(PageRowsFixture,
                 "settings pages: printer visuals live in Appearance, filament rows in Printing",
                 "[settings][settings_pages]") {
    build("settings_appearance_overlay");
    CHECK(has("row_toolhead_style"));
    CHECK(has("row_gcode_mode"));
    CHECK_FALSE(has("row_z_movement_style"));
    build("motion_settings_overlay");
    CHECK(has("row_z_movement_style"));
    build("settings_printing_overlay");
    CHECK_FALSE(has("row_toolhead_style"));
    CHECK(has("row_allow_cold_extrude"));
    CHECK(has("row_filament_auto_cooldown"));
    CHECK(has("row_filament_auto_open_editor"));
    CHECK(has("row_number_lanes_from_zero"));
    CHECK(has("row_ams_settings"));
    build("settings_safety_overlay");
    CHECK_FALSE(has("row_allow_cold_extrude"));
    build("settings_hardware_overlay");
    CHECK_FALSE(has("row_ams_settings"));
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

TEST_CASE_METHOD(PageRowsFixture, "Appearance fills the printer-visual dropdowns on activate",
                 "[settings][settings_pages]") {
    auto& page = helix::settings::get_appearance_settings_overlay();
    page.show(test_screen());
    process_lvgl(5);
    lv_obj_t* row = lv_obj_find_by_name(lv_screen_active(), "row_toolhead_style");
    REQUIRE(row != nullptr);
    lv_obj_t* dd = lv_obj_find_by_name(row, "dropdown");
    REQUIRE(dd != nullptr);
    CHECK(lv_dropdown_get_option_count(dd) > 1); // XML ships a lone "Auto" placeholder
    NavigationManager::instance().go_back();
    process_lvgl(5);
}

TEST_CASE("settings pages: renamed page titles", "[settings][settings_pages]") {
    CHECK(std::string(helix::settings::get_hardware_settings_overlay().get_name()) == "Devices");
    CHECK(std::string(helix::settings::get_safety_settings_overlay().get_name()) ==
          "Safety & Alerts");
}

TEST_CASE_METHOD(PageRowsFixture, "settings pages: touch calibration row shows calibration status",
                 "[settings][settings_pages]") {
    helix::settings::get_touch_settings_overlay().init_subjects();
    lv_subject_t* status = lv_xml_get_subject(nullptr, "touch_cal_status");
    REQUIRE(status != nullptr);

    build("settings_touch_overlay");
    lv_obj_t* row = lv_obj_find_by_name(root_, "row_touch_calibration");
    REQUIRE(row != nullptr);
    lv_obj_t* status_label = lv_obj_find_by_name(row, "status");
    REQUIRE(status_label != nullptr);

    lv_subject_set_string(status, "Not calibrated");
    process_lvgl(5);
    CHECK(std::string(lv_label_get_text(status_label)) == "Not calibrated");
    lv_subject_set_string(status, "Calibrated");
    process_lvgl(5);
    CHECK(std::string(lv_label_get_text(status_label)) == "Calibrated");

    lv_obj_delete(root_);
    root_ = nullptr;
    helix::settings::get_touch_settings_overlay().deinit_subjects();
}

// Each of these rows binds its list and its selection to subjects its settings manager
// publishes, so the page shows what the manager offers and follows a pick made anywhere.
TEST_CASE_METHOD(PageRowsFixture, "settings dropdowns show the lists and picks their subjects hold",
                 "[settings][settings_pages]") {
    SECTION("G-code Preview") {
        auto& display = DisplaySettingsManager::instance();
        const int saved = display.get_gcode_render_mode();
        build("settings_appearance_overlay");
        lv_obj_t* dd = dropdown("row_gcode_mode");
        CHECK(options_of(dd) ==
              lv_subject_get_string(named_subject("settings_gcode_mode_options")));
        display.set_gcode_render_mode(3); // Thumbnail Only: in every build, never first
        process_lvgl(5);
        const auto picked = lv_dropdown_get_selected(dd);
        display.set_gcode_render_mode(saved);
        CHECK(picked == static_cast<uint32_t>(DisplaySettingsManager::gcode_index_for_mode(3)));
    }
    SECTION("Language and Timezone") {
        build("settings_language_time_overlay");
        CHECK(options_of(dropdown("row_language")) ==
              lv_subject_get_string(named_subject("settings_language_options")));
        CHECK(lv_dropdown_get_selected(dropdown("row_language")) ==
              static_cast<uint32_t>(lv_subject_get_int(named_subject("settings_language"))));
        CHECK(options_of(dropdown("row_timezone")) ==
              lv_subject_get_string(named_subject("settings_timezone_options")));
        CHECK(lv_dropdown_get_option_count(dropdown("row_timezone")) > 1);
    }
    SECTION("Sound Theme and Output Device") {
        AudioSettingsManager::instance().refresh_sound_lists();
        build("settings_sound_overlay");
        CHECK(options_of(dropdown("row_sound_theme")) ==
              lv_subject_get_string(named_subject("settings_sound_theme_options")));
        CHECK(lv_dropdown_get_option_count(dropdown("row_sound_theme")) > 1);
        lv_subject_t* locked = named_subject("settings_audio_device_locked");
        lv_subject_set_int(locked, 1); // HELIX_ALSA_DEVICE pins the device
        process_lvgl(5);
        const bool disabled = lv_obj_has_state(dropdown("row_audio_device"), LV_STATE_DISABLED);
        lv_subject_set_int(locked, 0);
        CHECK(disabled);
    }
    SECTION("Screensaver") {
        helix::settings::publish_screensaver_choices();
        build("settings_display_overlay");
        lv_obj_t* dd = dropdown("row_screensaver");
        CHECK(options_of(dd) ==
              lv_subject_get_string(named_subject("settings_screensaver_options")));
        lv_subject_t* index = named_subject("settings_screensaver_index");
        const int count = static_cast<int>(lv_dropdown_get_option_count(dd));
        // The test build has screensavers: Off plus at least one saver.
        REQUIRE(count > 1);
        const int saved = lv_subject_get_int(index);
        const int other = saved == count - 1 ? 0 : count - 1;
        lv_subject_set_int(index, other);
        process_lvgl(5);
        const auto picked = lv_dropdown_get_selected(dd);
        lv_subject_set_int(index, saved);
        CHECK(picked == static_cast<uint32_t>(other));
    }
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

// Themes can be added while the app runs, so opening the page lists them again.
TEST_CASE_METHOD(PageRowsFixture, "opening Sound lists the sound themes afresh",
                 "[settings][settings_pages]") {
    lv_subject_set_string(named_subject("settings_sound_theme_options"), "");
    auto& page = helix::settings::get_sound_settings_overlay();
    page.show(test_screen());
    process_lvgl(5);
    const std::string listed = lv_subject_get_string(named_subject("settings_sound_theme_options"));
    NavigationManager::instance().go_back();
    process_lvgl(5);
    CHECK(listed.find('\n') != std::string::npos);
}
