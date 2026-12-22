// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../../lvgl_test_fixture.h"
#include "../../test_helpers/ams_state_test_access.h"
#include "ams_state.h"
#include "core/static_subject_registry.h"
#include "filament_sensor_manager.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "runtime_config.h"
#include "settings_manager.h"
#include "subject_initializer.h"

#include "../../catch_amalgamated.hpp"

TEST_CASE("RuntimeConfig mocks only in test mode, and each real flag turns one mock off",
          "[application][subjects][config]") {
    struct Row {
        const char* what;
        bool (RuntimeConfig::*mocks)() const;
        bool RuntimeConfig::*real; // null: nothing turns it off
    };
    const Row rows[] = {
        {"wifi", &RuntimeConfig::should_mock_wifi, &RuntimeConfig::use_real_wifi},
        {"ethernet", &RuntimeConfig::should_mock_ethernet, &RuntimeConfig::use_real_ethernet},
        {"moonraker", &RuntimeConfig::should_mock_moonraker, &RuntimeConfig::use_real_moonraker},
        {"ams", &RuntimeConfig::should_mock_ams, &RuntimeConfig::use_real_ams},
        {"test files", &RuntimeConfig::should_use_test_files, &RuntimeConfig::use_real_files},
        {"usb", &RuntimeConfig::should_mock_usb, nullptr},
    };
    for (const Row& row : rows) {
        INFO(row.what);
        RuntimeConfig config;
        CHECK_FALSE((config.*row.mocks)()); // production
        config.test_mode = true;
        CHECK((config.*row.mocks)());
        if (row.real) {
            config.*row.real = true;
            CHECK_FALSE((config.*row.mocks)());
            config.test_mode = false;
            CHECK_FALSE((config.*row.mocks)());
        }
    }

    RuntimeConfig config;
    CHECK_FALSE(config.is_test_mode());
    CHECK_FALSE(config.should_skip_splash());
    config.skip_splash = true;
    CHECK(config.should_skip_splash());
    config.skip_splash = false;
    config.test_mode = true;
    CHECK(config.should_skip_splash());
}

// Panels built by init_panels() observe the language subject from their
// constructors, and LVGL refuses an observer on a subject not yet initialised.
TEST_CASE_METHOD(LVGLTestFixture, "Settings subjects are live once core and state subjects are",
                 "[application][subjects][i18n]") {
    auto& settings = helix::SettingsManager::instance();
    settings.deinit_subjects();
    REQUIRE_FALSE(settings.are_subjects_initialized());

    SubjectInitializer subjects;
    subjects.init_core_and_state();

    CHECK(settings.are_subjects_initialized());
}

// The clog meter's motion-sensor fallback re-syncs on FilamentSensorManager's
// motion signature, whose subject only exists once the sensor managers have
// initialised, so the wiring belongs to the initializer (#1823).
TEST_CASE_METHOD(LVGLTestFixture, "Core and state init wires the clog meter to the motion sensors",
                 "[application][subjects][motion][1823]") {
    auto& ams = helix::AmsState::instance();
    auto& sensors = helix::FilamentSensorManager::instance();
    sensors.init_subjects();
    lv_subject_t* signature = sensors.get_motion_signature_subject();
    helix::AmsStateTestAccess::remove_motion_sensor_observer(ams);
    const uint32_t before = lv_ll_get_len(&signature->subs_ll);

    SubjectInitializer subjects;
    subjects.init_core_and_state();

    CHECK(lv_ll_get_len(&signature->subs_ll) == before + 1);
}

// Settings > Display and the setup wizard create the screensaver row from XML that binds
// these subjects by name, before anything has published this board's saver list.
TEST_CASE_METHOD(LVGLTestFixture, "Core and state init registers the screensaver row's subjects",
                 "[application][subjects][screensaver]") {
    StaticSubjectRegistry::instance().deinit_one("ScreensaverRow");
    REQUIRE(lv_xml_get_subject(nullptr, "settings_screensaver_options") == nullptr);

    SubjectInitializer subjects;
    subjects.init_core_and_state();

    CHECK(lv_xml_get_subject(nullptr, "settings_screensaver_options") != nullptr);
    CHECK(lv_xml_get_subject(nullptr, "settings_screensaver_index") != nullptr);
}
