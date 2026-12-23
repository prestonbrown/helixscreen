// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_breakpoint.h"
#include "ui_settings_display.h"
#include "ui_wizard.h"
#include "ui_wizard_appearance.h"
#include "ui_wizard_language_chooser.h"
#include "ui_wizard_preferences.h"
#include "ui_wizard_region_units.h"

#include "../../src/ui/wizard/wizard_step_registry.h"
#include "../lvgl_ui_test_fixture.h"
#include "audio_settings_manager.h"
#include "config.h"
#include "display_metrics.h"
#include "display_settings_manager.h"
#include "settings_manager.h"
#include "system_settings_manager.h"
#include "theme_loader.h"
#include "theme_manager.h"

#include <lvgl/lvgl.h>

#include <algorithm>
#include <cmath>
#include <vector>

#include "../catch_amalgamated.hpp"

using helix::TimeFormat;
using helix::wizard::StepId;

namespace {

lv_obj_t* row_widget(lv_obj_t* root, const char* row_name, const char* widget) {
    lv_obj_t* row = lv_obj_find_by_name(root, row_name);
    REQUIRE(row != nullptr);
    lv_obj_t* w = lv_obj_find_by_name(row, widget);
    REQUIRE(w != nullptr);
    return w;
}

void pick(lv_obj_t* dropdown, uint32_t index) {
    lv_dropdown_set_selected(dropdown, index);
    lv_obj_send_event(dropdown, LV_EVENT_VALUE_CHANGED, nullptr);
}

/// Puts back the stored UI size, however the test ends.
struct UiScaleRestore {
    int stored = helix::DisplaySettingsManager::instance().get_ui_scale_percent();
    ~UiScaleRestore() {
        helix::DisplaySettingsManager::instance().set_ui_scale_percent(stored);
    }
};

/// The wizard's cycling strings, by their widest codepoints: 欢 (welcome) and
/// よ (kana). Latin/Cyrillic coverage is every face's base range.
bool face_draws_welcome_glyphs(const lv_font_t* font) {
    lv_font_glyph_dsc_t dsc{};
    return lv_font_get_glyph_dsc(font, &dsc, 0x6B22, 0) && // 欢
           lv_font_get_glyph_dsc(font, &dsc, 0x3088, 0);   // よ
}

} // namespace

TEST_CASE("Appearance, Region & Units and Screen & Power show on the first printer only",
          "[wizard][appearance][screen_power]") {
    for (const StepId id : {StepId::Appearance, StepId::RegionUnits, StepId::ScreenPower}) {
        CAPTURE(static_cast<int>(id));
        helix::wizard::Step* step = helix::wizard::step_by_id(id);
        REQUIRE(step != nullptr);

        helix::wizard::StepContext first;
        CHECK_FALSE(step->should_skip(first));

        // A preset collapses the hardware steps, never these pages.
        helix::wizard::StepContext preset_first;
        preset_first.preset = {true, true};
        CHECK_FALSE(step->should_skip(preset_first));

        helix::wizard::StepContext later;
        later.is_subsequent_printer = true;
        later.preset = {true, false};
        CHECK(step->should_skip(later));
    }
}

TEST_CASE_METHOD(LVGLUITestFixture, "Appearance page holds UI Scale, Theme and Dark Mode in order",
                 "[wizard][appearance]") {
    SettingsManager::instance().init_subjects();
    auto* step = helix::wizard::get_wizard_appearance_step();
    step->register_callbacks();
    lv_obj_t* root = step->create(test_screen());
    REQUIRE(root != nullptr);

    lv_obj_t* scale = lv_obj_find_by_name(root, "row_ui_scale");
    lv_obj_t* theme = lv_obj_find_by_name(root, "row_theme");
    lv_obj_t* dark = lv_obj_find_by_name(root, "row_dark_mode");
    REQUIRE(scale != nullptr);
    REQUIRE(theme != nullptr);
    REQUIRE(dark != nullptr);
    CHECK(lv_obj_get_index(scale) < lv_obj_get_index(theme));
    CHECK(lv_obj_get_index(theme) < lv_obj_get_index(dark));

    // The region rows live on the next page.
    CHECK(lv_obj_find_by_name(root, "row_timezone") == nullptr);
    CHECK(lv_obj_find_by_name(root, "row_temp_unit") == nullptr);
    step->cleanup();
}

TEST_CASE_METHOD(LVGLUITestFixture, "Appearance: Theme row applies the theme live",
                 "[wizard][appearance]") {
    SettingsManager::instance().init_subjects();
    auto* step = helix::wizard::get_wizard_appearance_step();
    step->register_callbacks();
    lv_obj_t* root = step->create(test_screen());
    REQUIRE(root != nullptr);

    SECTION("theme") {
        const auto themes = helix::discover_themes(helix::get_themes_directory());
        REQUIRE(themes.size() >= 2);
        lv_obj_t* dd = row_widget(root, "row_theme", "dropdown");
        CHECK(lv_dropdown_get_option_count(dd) == themes.size());
        const helix::ThemeData prev_theme = theme_manager_get_active_theme();
        const bool prev_dark = theme_manager_is_dark_mode();
        const uint32_t before = lv_dropdown_get_selected(dd);
        REQUIRE(before != 1);
        pick(dd, 1);
        CHECK(helix::Config::get_instance()->get<std::string>("/display/theme", "") ==
              themes[1].filename);
        // The pick applied the theme live, in the saved dark mode: put back the
        // setting, then the exact theme and mode the case started under.
        pick(dd, before);
        theme_manager_apply_theme(prev_theme, prev_dark);
    }

    step->cleanup();
}

TEST_CASE_METHOD(LVGLUITestFixture,
                 "Appearance: a UI Scale pick that changes the size shows the restart note",
                 "[wizard][appearance][ui_scale]") {
    SettingsManager::instance().init_subjects();
    UiScaleRestore restore;
    auto& display = helix::DisplaySettingsManager::instance();
    display.set_ui_scale_percent(helix::DisplayMetrics::kScaleSettingAutomatic);

    auto* step = helix::wizard::get_wizard_appearance_step();
    step->register_callbacks();
    lv_obj_t* root = step->create(test_screen());
    REQUIRE(root != nullptr);
    lv_obj_t* dd = row_widget(root, "row_ui_scale", "dropdown");
    lv_obj_t* note = lv_obj_find_by_name(root, "ui_scale_restart_note");
    REQUIRE(note != nullptr);
    lv_subject_t* restart = lv_xml_get_subject(nullptr, "wizard_appearance_scale_restart");
    REQUIRE(restart != nullptr);

    // Nothing picked: no restart, and the note is hidden.
    CHECK(lv_subject_get_int(restart) == 0);
    CHECK(lv_obj_is_hidden(note));
    CHECK_FALSE(step->restarts_instead_of_leaving(StepId::RegionUnits));

    const std::vector<int> fitting = helix::settings::ui_scale_percents();
    REQUIRE_FALSE(fitting.empty());
    const double running = helix::DisplayMetrics::active_scale();
    // Pick the first offered size that is not the running one.
    uint32_t other = 0;
    for (size_t i = 0; i < fitting.size(); ++i) {
        if (std::abs(helix::DisplayMetrics::resolve_setting_scale(
                         fitting[i], helix::DisplayMetrics::auto_scale(),
                         helix::DisplayMetrics::layout_factor(), 800, 480) -
                     running) > 1e-6) {
            other = static_cast<uint32_t>(i + 1);
            break;
        }
    }
    REQUIRE(other != 0);
    {
        pick(dd, other);
        CHECK(display.get_ui_scale_percent() == fitting[other - 1]);
        CHECK(lv_subject_get_int(restart) == 1);
        CHECK_FALSE(lv_obj_is_hidden(note));

        // Changed back: the note goes and Next restarts nothing.
        pick(dd, 0);
        CHECK(lv_subject_get_int(restart) == 0);
        CHECK(lv_obj_is_hidden(note));
        CHECK_FALSE(step->restarts_instead_of_leaving(StepId::RegionUnits));
    }
    step->cleanup();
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

TEST_CASE("Region & Units: the timezone row draws attention only on an accidental UTC",
          "[wizard][region_units]") {
    using helix::wizard::timezone_needs_attention;
    CHECK(timezone_needs_attention(true, false));
    CHECK_FALSE(timezone_needs_attention(true, true));
    CHECK_FALSE(timezone_needs_attention(false, false));
    CHECK_FALSE(timezone_needs_attention(false, true));
}

TEST_CASE_METHOD(LVGLUITestFixture, "Region & Units rows write the setting Settings reads",
                 "[wizard][region_units]") {
    SettingsManager::instance().init_subjects();
    auto& display = helix::DisplaySettingsManager::instance();

    auto* step = helix::wizard::get_wizard_region_units_step();
    step->register_callbacks();
    lv_obj_t* root = step->create(test_screen());
    REQUIRE(root != nullptr);

    SECTION("timezone") {
        display.set_timezone_by_index(0);
        lv_obj_t* dd = row_widget(root, "row_timezone", "dropdown");
        // The wizard offers the same list as Settings.
        const std::string options = helix::DisplaySettingsManager::get_timezone_options();
        CHECK(lv_dropdown_get_option_count(dd) ==
              static_cast<uint32_t>(std::count(options.begin(), options.end(), '\n') + 1));
        pick(dd, 3);
        CHECK(display.get_timezone_index() == 3);
        CHECK_FALSE(display.get_timezone().empty());
        // The row binds the setting: a change made elsewhere (the browser) shows here.
        display.set_timezone_by_index(5);
        CHECK(lv_dropdown_get_selected(dd) == 5);
        display.set_timezone_by_index(0);
    }

    SECTION("time format") {
        display.set_time_format(TimeFormat::HOUR_12);
        pick(row_widget(root, "row_time_format", "dropdown"), 1);
        CHECK(display.get_time_format() == TimeFormat::HOUR_24);
        pick(row_widget(root, "row_time_format", "dropdown"), 0);
        CHECK(display.get_time_format() == TimeFormat::HOUR_12);
    }

    SECTION("speed and flow units") {
        display.set_speed_flow_physical_units(false);
        lv_obj_t* sw = row_widget(root, "row_speed_flow_units", "toggle");
        lv_obj_add_state(sw, LV_STATE_CHECKED);
        lv_obj_send_event(sw, LV_EVENT_VALUE_CHANGED, nullptr);
        CHECK(display.get_speed_flow_physical_units());
        display.set_speed_flow_physical_units(false);
    }

    step->cleanup();
}

TEST_CASE_METHOD(LVGLUITestFixture, "Region & Units: an unpicked clock format takes the language's",
                 "[wizard][region_units]") {
    SettingsManager::instance().init_subjects();
    auto& display = helix::DisplaySettingsManager::instance();
    auto* config = helix::Config::get_instance();
    auto& system = helix::SystemSettingsManager::instance();
    const std::string language = system.get_language();

    system.set_language("de");
    if (config->exists("/display")) {
        config->get_json("/display").erase("time_format");
    }
    REQUIRE_FALSE(config->exists("/display/time_format"));

    auto* step = helix::wizard::get_wizard_region_units_step();
    step->register_callbacks();
    REQUIRE(step->create(test_screen()) != nullptr);
    CHECK(display.get_time_format() == TimeFormat::HOUR_24);
    // Shown, not saved: the clock keeps following the language until picked.
    CHECK_FALSE(config->exists("/display/time_format"));
    step->cleanup();

    // A format the user already picked is left alone.
    display.set_time_format(TimeFormat::HOUR_12);
    REQUIRE(step->create(test_screen()) != nullptr);
    CHECK(display.get_time_format() == TimeFormat::HOUR_12);
    step->cleanup();

    system.set_language(language);
}

// The cycling Welcome header's glyphs, and the language rows under it.

TEST_CASE("Every welcome header face can draw the cycling strings", "[wizard][1599][1609][font]") {
    for (int tier = to_int(UiBreakpoint::Micro); tier <= to_int(UiBreakpoint::XXLarge); ++tier) {
        CAPTURE(tier);
        CHECK(face_draws_welcome_glyphs(
            helix::wizard_welcome_header_font(static_cast<UiBreakpoint>(tier))));
    }
}

// Needs the ui_xml/ component tree readable from disk: run from the repo root.

class WizardLanguageUIFixture : public LVGLUITestFixture {
  public:
    WizardLanguageUIFixture() {
        wizard_ = ui_wizard_create(test_screen());
        if (!wizard_) {
            return;
        }
        force_language_chooser_step(true);
        ui_wizard_navigate_to_step(helix::wizard::StepId::Language);
        lv_obj_t* header = lv_obj_find_by_name(wizard_, "welcome_header");
        ready_ = (header != nullptr);
        // Halt the crossfade cycle so the font is asserted on a settled label.
        get_wizard_language_chooser_step()->stop_cycle_timer();
    }

    ~WizardLanguageUIFixture() override {
        get_wizard_language_chooser_step()->cleanup();
        wizard_ = nullptr;
    }

    void require_ready() {
        if (!ready_) {
            SKIP("XML infrastructure not available (ui_integration test)");
        }
    }

    lv_obj_t* wizard_ = nullptr;
    bool ready_ = false;
};

TEST_CASE_METHOD(WizardLanguageUIFixture, "Each language row picks its language and shows a flag",
                 "[wizard][ui]") {
    require_ready();

    const std::pair<const char*, const char*> rows[] = {
        {"lang_item_en_gb", "en-GB"}, {"lang_item_de", "de"}, {"lang_item_fr", "fr"},
        {"lang_item_es", "es"},       {"lang_item_ru", "ru"}, {"lang_item_pt", "pt"},
        {"lang_item_it", "it"},       {"lang_item_en", "en"},
    };
    lv_obj_t* previous = nullptr;
    for (const auto& [name, code] : rows) {
        CAPTURE(name);
        lv_obj_t* row = lv_obj_find_by_name(wizard_, name);
        REQUIRE(row != nullptr);
        CHECK(lv_image_get_src(lv_obj_get_child(row, 0)) != nullptr);
        lv_obj_send_event(row, LV_EVENT_CLICKED, nullptr);
        CHECK(helix::SystemSettingsManager::instance().get_language() == code);
        // The chosen row alone is lit.
        CHECK(lv_obj_get_style_bg_opa(row, LV_PART_MAIN) > LV_OPA_TRANSP);
        if (previous) {
            CHECK(lv_obj_get_style_bg_opa(previous, LV_PART_MAIN) == LV_OPA_TRANSP);
        }
        previous = row;
    }
}

TEST_CASE_METHOD(LVGLUITestFixture, "Appearance rows write the setting Settings reads",
                 "[wizard][appearance]") {
    SettingsManager::instance().init_subjects();
    auto& display = helix::DisplaySettingsManager::instance();

    auto* step = helix::wizard::get_wizard_appearance_step();
    step->register_callbacks();
    lv_obj_t* root = step->create(test_screen());
    REQUIRE(root != nullptr);

    SECTION("timezone") {
        display.set_timezone_by_index(0);
        lv_obj_t* dd = row_widget(root, "row_timezone", "dropdown");
        // The wizard offers the same list as Settings.
        const std::string options = helix::DisplaySettingsManager::get_timezone_options();
        CHECK(lv_dropdown_get_option_count(dd) ==
              static_cast<uint32_t>(std::count(options.begin(), options.end(), '\n') + 1));
        pick(dd, 3);
        CHECK(display.get_timezone_index() == 3);
        CHECK_FALSE(display.get_timezone().empty());
        // The row binds the setting: a change made elsewhere (the browser) shows here.
        display.set_timezone_by_index(5);
        CHECK(lv_dropdown_get_selected(dd) == 5);
        display.set_timezone_by_index(0);
    }

    SECTION("time format") {
        display.set_time_format(TimeFormat::HOUR_12);
        pick(row_widget(root, "row_time_format", "dropdown"), 1);
        CHECK(display.get_time_format() == TimeFormat::HOUR_24);
        pick(row_widget(root, "row_time_format", "dropdown"), 0);
        CHECK(display.get_time_format() == TimeFormat::HOUR_12);
    }

    SECTION("speed and flow units") {
        display.set_speed_flow_physical_units(false);
        lv_obj_t* sw = row_widget(root, "row_speed_flow_units", "toggle");
        lv_obj_add_state(sw, LV_STATE_CHECKED);
        lv_obj_send_event(sw, LV_EVENT_VALUE_CHANGED, nullptr);
        CHECK(display.get_speed_flow_physical_units());
        display.set_speed_flow_physical_units(false);
    }

    SECTION("theme") {
        const auto themes = helix::discover_themes(helix::get_themes_directory());
        REQUIRE(themes.size() >= 2);
        lv_obj_t* dd = row_widget(root, "row_theme", "dropdown");
        CHECK(lv_dropdown_get_option_count(dd) == themes.size());
        const helix::ThemeData prev_theme = theme_manager_get_active_theme();
        const bool prev_dark = theme_manager_is_dark_mode();
        const uint32_t before = lv_dropdown_get_selected(dd);
        REQUIRE(before != 1);
        pick(dd, 1);
        CHECK(helix::Config::get_instance()->get<std::string>("/display/theme", "") ==
              themes[1].filename);
        // The pick applied the theme live, in the saved dark mode: put back the
        // setting, then the exact theme and mode the case started under.
        pick(dd, before);
        theme_manager_apply_theme(prev_theme, prev_dark);
    }

    step->cleanup();
}
