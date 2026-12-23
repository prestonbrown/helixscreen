// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_wizard_preferences.h"

#include "../../src/ui/wizard/wizard_step_registry.h"
#include "../lvgl_ui_test_fixture.h"
#include "audio_settings_manager.h"
#include "config.h"
#include "display_settings_manager.h"
#include "settings_manager.h"

#include <lvgl/lvgl.h>

#include "../catch_amalgamated.hpp"

using helix::wizard::preference_rows;
using helix::wizard::StepId;

TEST_CASE("Preference rows follow the printer count and what the backends do",
          "[wizard][preferences]") {
    struct Row {
        const char* name;
        bool subsequent, bypass_capable, lane_record_is_identity, sound_backend;
        bool global, bypass_spool, keep_spool_info, sounds;
    };
    const Row rows[] = {
        {"plain first printer", false, false, false, false, true, false, false, false},
        {"added printer", true, false, false, false, false, false, false, false},
        {"bypass backend", false, true, false, false, true, true, false, false},
        {"lane record is the identity", false, false, true, false, true, false, true, false},
        {"sound backend", false, false, false, true, true, false, false, true},
        {"sound backend, added printer", true, false, false, true, false, false, false, false},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        const auto r = preference_rows(row.subsequent, row.bypass_capable,
                                       row.lane_record_is_identity, row.sound_backend);
        CHECK(r.global == row.global);
        CHECK(r.bypass_spool == row.bypass_spool);
        CHECK(r.keep_spool_info == row.keep_spool_info);
        CHECK(r.sounds == row.sounds);
    }
}

TEST_CASE_METHOD(LVGLUITestFixture, "Preference rows write the same setting as their overlay twin",
                 "[wizard][preferences]") {
    auto& settings = SettingsManager::instance();
    settings.init_subjects();

    auto& audio = helix::AudioSettingsManager::instance();
    const int volume = audio.get_volume();
    audio.set_volume(42);
    auto* step = helix::wizard::get_wizard_preferences_step();
    step->register_callbacks();
    lv_obj_t* root = step->create(test_screen());
    REQUIRE(root != nullptr);
    // The slider opens on the saved volume, not its static XML value.
    lv_obj_t* slider = lv_obj_find_by_name(lv_obj_find_by_name(root, "row_volume"), "slider");
    REQUIRE(slider != nullptr);
    CHECK(lv_slider_get_value(slider) == 42);

    // Each row starts unchecked (setting off) and must turn its setting on.
    auto flip_on = [&](const char* row_name, auto set, auto get) {
        set(false);
        REQUIRE_FALSE(get());
        lv_obj_t* row = lv_obj_find_by_name(root, row_name);
        REQUIRE(row != nullptr);
        lv_obj_t* sw = lv_obj_find_by_name(row, "toggle");
        REQUIRE(sw != nullptr);
        lv_obj_add_state(sw, LV_STATE_CHECKED);
        lv_obj_send_event(sw, LV_EVENT_VALUE_CHANGED, nullptr);
        CHECK(get());
    };

    flip_on(
        "row_filament_auto_open_editor", [&](bool v) { settings.set_filament_auto_open_editor(v); },
        [&] { return settings.get_filament_auto_open_editor(); });
    flip_on(
        "row_filament_auto_cooldown", [&](bool v) { settings.set_filament_auto_cooldown(v); },
        [&] { return settings.get_filament_auto_cooldown(); });
    flip_on(
        "row_ams_always_show_bypass_spool",
        [&](bool v) { settings.set_ams_always_show_bypass_spool(v); },
        [&] { return settings.get_ams_always_show_bypass_spool(); });
    flip_on(
        "row_ams_keep_spool_info_on_eject",
        [&](bool v) { settings.set_ams_keep_spool_info_on_eject(v); },
        [&] { return settings.get_ams_keep_spool_info_on_eject(); });
    flip_on(
        "row_widget_labels", [&](bool v) { settings.set_show_widget_labels(v); },
        [&] { return settings.get_show_widget_labels(); });
    auto& display = helix::DisplaySettingsManager::instance();
    flip_on(
        "row_sleep_while_printing", [&](bool v) { display.set_sleep_while_printing(v); },
        [&] { return display.get_sleep_while_printing(); });

    flip_on(
        "row_sounds", [&](bool v) { audio.set_sounds_enabled(v); },
        [&] { return audio.get_sounds_enabled(); });

    // The volume slider previews on drag and saves on release, as in Settings > Sound.
    audio.set_volume(80);
    lv_slider_set_value(slider, 35, LV_ANIM_OFF);
    lv_obj_send_event(slider, LV_EVENT_RELEASED, nullptr);
    CHECK(audio.get_volume() == 35);
    audio.set_volume(volume);

    const auto alert = audio.get_completion_alert_mode();
    audio.set_completion_alert_mode(helix::CompletionAlertMode::ALERT);
    lv_obj_t* dd =
        lv_obj_find_by_name(lv_obj_find_by_name(root, "row_completion_alert"), "dropdown");
    REQUIRE(dd != nullptr);
    lv_dropdown_set_selected(dd, 1);
    lv_obj_send_event(dd, LV_EVENT_VALUE_CHANGED, nullptr);
    CHECK(audio.get_completion_alert_mode() == helix::CompletionAlertMode::NOTIFICATION);
    audio.set_completion_alert_mode(alert);

    step->cleanup();
}

TEST_CASE_METHOD(LVGLUITestFixture,
                 "Preferences page writes per-printer rows to the printer the wizard is adding",
                 "[wizard][preferences]") {
    auto* config = helix::Config::get_instance();
    const std::string previous_df = config->df();

    // The add-printer flow makes the new entry active before it rebuilds into the wizard.
    const std::string new_id = config->next_printer_id();
    config->add_printer(new_id, {{"wizard_completed", false}});
    REQUIRE(config->set_active_printer(new_id));

    auto& settings = SettingsManager::instance();
    settings.init_subjects();
    settings.set_filament_auto_open_editor(false);

    auto* step = helix::wizard::get_wizard_preferences_step();
    step->register_callbacks();
    lv_obj_t* root = step->create(test_screen());
    REQUIRE(root != nullptr);

    lv_obj_t* sw =
        lv_obj_find_by_name(lv_obj_find_by_name(root, "row_filament_auto_open_editor"), "toggle");
    REQUIRE(sw != nullptr);
    lv_obj_add_state(sw, LV_STATE_CHECKED);
    lv_obj_send_event(sw, LV_EVENT_VALUE_CHANGED, nullptr);

    REQUIRE(config->df() != previous_df);
    CHECK(config->get<bool>(config->df() + "filament/auto_open_editor", false));
    CHECK_FALSE(config->get<bool>(previous_df + "filament/auto_open_editor", false));

    step->cleanup();
    config->remove_printer(new_id);
}
