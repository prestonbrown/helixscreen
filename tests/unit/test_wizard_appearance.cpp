// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_settings_display.h"
#include "ui_wizard_appearance.h"

#include "../../src/ui/wizard/wizard_step_registry.h"
#include "../lvgl_ui_test_fixture.h"
#include "config.h"
#include "display_metrics.h"
#include "display_settings_manager.h"
#include "settings_manager.h"
#include "theme_loader.h"
#include "theme_manager.h"

#include <lvgl/lvgl.h>

#include <cmath>
#include <vector>

#include "../catch_amalgamated.hpp"

using helix::TimeFormat;
using helix::wizard::StepId;

TEST_CASE("Appearance step follows Language and precedes Region & Units", "[wizard][appearance]") {
    CHECK(static_cast<int>(StepId::Appearance) == static_cast<int>(StepId::Language) + 1);
    CHECK(static_cast<int>(StepId::RegionUnits) == static_cast<int>(StepId::Appearance) + 1);

    helix::wizard::Step* step = helix::wizard::step_by_id(StepId::Appearance);
    REQUIRE(step != nullptr);
    CHECK(step->id() == StepId::Appearance);
    CHECK(std::string(step->component_name()) == "wizard_appearance");
    CHECK(std::string(helix::wizard::to_string(StepId::Appearance)) == "Appearance");
}

TEST_CASE("Appearance step shows on the first printer only", "[wizard][appearance]") {
    helix::wizard::Step* step = helix::wizard::step_by_id(StepId::Appearance);
    REQUIRE(step != nullptr);

    helix::wizard::StepContext first;
    CHECK_FALSE(step->should_skip(first));

    // A preset collapses the hardware steps, never this page.
    helix::wizard::StepContext preset_first;
    preset_first.preset = {true, true};
    CHECK_FALSE(step->should_skip(preset_first));

    helix::wizard::StepContext later;
    later.is_subsequent_printer = true;
    later.preset = {true, false};
    CHECK(step->should_skip(later));
}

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

} // namespace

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
