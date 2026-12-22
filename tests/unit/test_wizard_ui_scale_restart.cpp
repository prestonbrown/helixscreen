// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// The Appearance page restarts the app when the UI size picked there differs from the one
// running, and the wizard reopens on the page after it. These cover the two decisions and
// the stored step's read-once rule; the page itself is in test_wizard_appearance.cpp.

#include "ui_settings_display.h"
#include "ui_wizard.h"
#include "ui_wizard_appearance.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/config_test_access.h"
#include "../test_helpers/scoped_runtime_config.h"
#include "../test_helpers/unique_temp_dir.h"
#include "app_globals.h"
#include "config.h"
#include "display_metrics.h"
#include "display_settings_manager.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "platform_info.h"
#include "settings_manager.h"
#include "wizard_step.h"
#include "wizard_step_logic.h"

#include <cmath>
#include <memory>

#include "../catch_amalgamated.hpp"

using helix::DisplayMetrics;
using helix::wizard::StepId;

TEST_CASE("wizard UI scale: a restart is needed only when the pick changes the running size",
          "[wizard][ui_scale]") {
    CHECK(helix::wizard_ui_scale_needs_restart(1.0, 1.5, true));
    CHECK(helix::wizard_ui_scale_needs_restart(1.5, 1.0, true));
    // Changed and changed back, or Automatic that resolves to the running size.
    CHECK_FALSE(helix::wizard_ui_scale_needs_restart(1.0, 1.0, true));
    CHECK_FALSE(helix::wizard_ui_scale_needs_restart(1.25, 1.25, true));
    // A platform that cannot start itself again keeps "applies on next start".
    CHECK_FALSE(helix::wizard_ui_scale_needs_restart(1.0, 1.5, false));
}

TEST_CASE("wizard UI scale: the pending size is what the stored setting resolves to",
          "[wizard][ui_scale]") {
    // Automatic follows the panel; 100% on a factor-1 display is scale 1.0, so an
    // Automatic that resolves to 1.0 and an explicit 100% are the same size.
    const double automatic = DisplayMetrics::resolve_setting_scale(
        DisplayMetrics::kScaleSettingAutomatic, 1.0, 1.0, 800, 480);
    const double hundred = DisplayMetrics::resolve_setting_scale(100, 1.0, 1.0, 800, 480);
    CHECK_FALSE(helix::wizard_ui_scale_needs_restart(automatic, hundred, true));
    CHECK(helix::wizard_ui_scale_needs_restart(
        automatic, DisplayMetrics::resolve_setting_scale(150, 1.0, 1.0, 800, 480), true));
    // A size that does not fit the screen gives way to Automatic, as the app does at start.
    CHECK(DisplayMetrics::resolve_setting_scale(200, 1.0, 1.0, 480, 320) == automatic);
}

TEST_CASE("wizard resume: only a step in the list, and only while the wizard is required",
          "[wizard][resume]") {
    CHECK(helix::wizard_resume_step(static_cast<int>(StepId::RegionUnits), true) ==
          StepId::RegionUnits);
    CHECK(helix::wizard_resume_step(0, true) == StepId::TouchCalibration);
    CHECK(helix::wizard_resume_step(helix::wizard::STEP_COUNT - 1, true) == StepId::Calibration);
    CHECK_FALSE(helix::wizard_resume_step(-1, true).has_value());
    CHECK_FALSE(helix::wizard_resume_step(helix::wizard::STEP_COUNT, true).has_value());
    CHECK_FALSE(
        helix::wizard_resume_step(static_cast<int>(StepId::RegionUnits), false).has_value());
}

namespace {
class ResumeStepFixture : public HelixTestFixture {
  protected:
    helix::Config config;
    ResumeStepFixture() {
        helix::ConfigTestAccess::data(config) = {{"config_version", helix::kCurrentConfigVersion}};
        // In-memory only: an empty path makes save() a no-op.
        helix::ConfigTestAccess::path(config) = "";
    }
};
} // namespace

TEST_CASE_METHOD(ResumeStepFixture, "wizard resume: a stored step is consumed once",
                 "[wizard][resume]") {
    CHECK_FALSE(helix::wizard_take_resume_step(&config, true).has_value());

    helix::wizard_store_resume_step(&config, StepId::RegionUnits);
    CHECK(helix::wizard_take_resume_step(&config, true) == StepId::RegionUnits);
    // Cleared by the read: a crash on the resumed page cannot loop.
    CHECK_FALSE(helix::wizard_take_resume_step(&config, true).has_value());
}

TEST_CASE_METHOD(ResumeStepFixture,
                 "wizard resume: ignored, and still cleared, when the wizard is not required",
                 "[wizard][resume]") {
    helix::wizard_store_resume_step(&config, StepId::RegionUnits);
    CHECK_FALSE(helix::wizard_take_resume_step(&config, false).has_value());
    // A later wizard run does not inherit it.
    CHECK_FALSE(helix::wizard_take_resume_step(&config, true).has_value());
}

TEST_CASE_METHOD(ResumeStepFixture, "wizard resume: a config that cannot save reports it",
                 "[wizard][resume]") {
    helix::ConfigTestAccess::path(config) =
        helix::test::unique_temp_dir("helix_resume_step") + "/settings.json";
    helix::ConfigTestAccess::read_only_mode(config) = true;
    CHECK_FALSE(helix::wizard_store_resume_step(&config, StepId::RegionUnits));
    helix::ConfigTestAccess::read_only_mode(config) = false;
    helix::ConfigTestAccess::path(config) = "";
    CHECK(helix::wizard_store_resume_step(&config, StepId::RegionUnits));
}

TEST_CASE("wizard initial step: --wizard-step, then the stored step, then the first",
          "[wizard][resume]") {
    CHECK(helix::wizard_initial_step(5, StepId::RegionUnits) == 5);
    CHECK(helix::wizard_initial_step(0, StepId::RegionUnits) == 0);
    CHECK(helix::wizard_initial_step(-1, StepId::RegionUnits) ==
          static_cast<int>(StepId::RegionUnits));
    CHECK(helix::wizard_initial_step(-1, std::nullopt) == 0);
}

namespace {

/// A wizard sitting on the Appearance page with a UI size picked that differs from the
/// running one. Puts back everything the case touches, including a quit request.
class AppearanceNextFixture : public LVGLUITestFixture {
  protected:
    AppearanceNextFixture() {
        SettingsManager::instance().init_subjects();
        scoped_config_ = std::make_unique<ScopedRuntimeConfig>();
        get_runtime_config()->test_mode = true;
        get_runtime_config()->use_real_wifi = false;
        stored_scale_ = helix::DisplaySettingsManager::instance().get_ui_scale_percent();
        helix::Config::get_instance()->set<int>(helix::kWizardResumeStep, -1);
        helix::reset_quit_request_for_test();

        ui_wizard_register_event_callbacks();
        wizard_ = ui_wizard_create(test_screen());
        REQUIRE(wizard_ != nullptr);
        ui_wizard_navigate_to_step(StepId::Appearance);
        process_lvgl(150);
        REQUIRE(current_step() == static_cast<int>(StepId::Appearance));
    }

    ~AppearanceNextFixture() {
        helix::reset_quit_request_for_test();
        helix::set_app_platform_override(std::nullopt);
        helix::ConfigTestAccess::read_only_mode(*helix::Config::get_instance()) = false;
        helix::Config::get_instance()->set<int>(helix::kWizardResumeStep, -1);
        helix::DisplaySettingsManager::instance().set_ui_scale_percent(stored_scale_);
    }

    int current_step() const {
        lv_subject_t* s = lv_xml_get_subject(nullptr, "current_step");
        REQUIRE(s != nullptr);
        return lv_subject_get_int(s);
    }

    /// Pick the first offered size that resolves to another scale than the running one.
    void pick_other_size() {
        const std::vector<int> fitting = helix::settings::ui_scale_percents();
        lv_obj_t* row = lv_obj_find_by_name(wizard_, "row_ui_scale");
        REQUIRE(row != nullptr);
        lv_obj_t* dd = lv_obj_find_by_name(row, "dropdown");
        REQUIRE(dd != nullptr);
        for (size_t i = 0; i < fitting.size(); ++i) {
            if (std::abs(helix::DisplayMetrics::resolve_setting_scale(
                             fitting[i], helix::DisplayMetrics::auto_scale(),
                             helix::DisplayMetrics::layout_factor(), 800, 480) -
                         helix::DisplayMetrics::active_scale()) > 1e-6) {
                lv_dropdown_set_selected(dd, static_cast<uint32_t>(i + 1));
                lv_obj_send_event(dd, LV_EVENT_VALUE_CHANGED, nullptr);
                return;
            }
        }
        FAIL("no offered size differs from the running one");
    }

    void press_next() {
        lv_obj_t* next = lv_obj_find_by_name(wizard_, "btn_next");
        REQUIRE(next != nullptr);
        lv_obj_send_event(next, LV_EVENT_CLICKED, nullptr);
        process_lvgl(300);
    }

    int stored_resume() const {
        return helix::Config::get_instance()->get<int>(helix::kWizardResumeStep, -1);
    }

    lv_obj_t* wizard_ = nullptr;
    int stored_scale_ = 0;
    std::unique_ptr<ScopedRuntimeConfig> scoped_config_;
};

} // namespace

TEST_CASE_METHOD(AppearanceNextFixture,
                 "wizard Next on Appearance: a changed UI size stores the next step and restarts",
                 "[wizard][ui_scale][restart]") {
    pick_other_size();
    press_next();

    CHECK(stored_resume() == static_cast<int>(StepId::RegionUnits));
    CHECK(app_quit_requested());
    // The page stays until the restart takes over.
    CHECK(current_step() == static_cast<int>(StepId::Appearance));
}

TEST_CASE_METHOD(AppearanceNextFixture,
                 "wizard Next on Appearance: an unchanged size just moves on",
                 "[wizard][ui_scale][restart]") {
    press_next();

    CHECK(stored_resume() == -1);
    CHECK_FALSE(app_quit_requested());
    CHECK(current_step() == static_cast<int>(StepId::RegionUnits));
}

TEST_CASE_METHOD(AppearanceNextFixture,
                 "wizard Next on Appearance: a sandboxed app neither restarts nor shows the note",
                 "[wizard][ui_scale][restart]") {
    helix::set_app_platform_override(helix::AppPlatform::Android);
    pick_other_size();
    lv_subject_t* restart = lv_xml_get_subject(nullptr, "wizard_appearance_scale_restart");
    REQUIRE(restart != nullptr);
    CHECK(lv_subject_get_int(restart) == 0);

    press_next();
    CHECK(stored_resume() == -1);
    CHECK_FALSE(app_quit_requested());
    CHECK(current_step() == static_cast<int>(StepId::RegionUnits));
}

TEST_CASE_METHOD(AppearanceNextFixture,
                 "wizard Next on Appearance: a resume step that cannot be saved leaves normally",
                 "[wizard][ui_scale][restart]") {
    pick_other_size();
    helix::ConfigTestAccess::read_only_mode(*helix::Config::get_instance()) = true;
    press_next();

    CHECK_FALSE(app_quit_requested());
    CHECK(current_step() == static_cast<int>(StepId::RegionUnits));
}
