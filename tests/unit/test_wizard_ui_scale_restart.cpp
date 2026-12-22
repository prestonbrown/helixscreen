// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// The Appearance page restarts the app when the UI size picked there differs from the one
// running, and the wizard reopens on the page after it. These cover the two decisions and
// the stored step's read-once rule; the page itself is in test_wizard_appearance.cpp.

#include "../helix_test_fixture.h"
#include "../test_helpers/config_test_access.h"
#include "config.h"
#include "display_metrics.h"
#include "wizard_step.h"
#include "wizard_step_logic.h"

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
