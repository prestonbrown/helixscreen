// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_runtime_config.cpp
 * @brief Unit tests for RuntimeConfig mock selection logic
 *
 * Tests the should_mock_* methods that control which components use
 * mock implementations vs real hardware.
 */

#include "runtime_config.h"

#include "../catch_amalgamated.hpp"

TEST_CASE("RuntimeConfig: a service is mocked only in test mode without its --real flag",
          "[runtime_config]") {
    struct Row {
        const char* service;
        bool (RuntimeConfig::*mocked)() const;
        bool RuntimeConfig::*use_real; // null: no --real flag
    };
    const Row rows[] = {
        {"wifi", &RuntimeConfig::should_mock_wifi, &RuntimeConfig::use_real_wifi},
        {"ethernet", &RuntimeConfig::should_mock_ethernet, &RuntimeConfig::use_real_ethernet},
        {"moonraker", &RuntimeConfig::should_mock_moonraker, &RuntimeConfig::use_real_moonraker},
        {"files", &RuntimeConfig::should_use_test_files, &RuntimeConfig::use_real_files},
        {"ams", &RuntimeConfig::should_mock_ams, &RuntimeConfig::use_real_ams},
        {"sensors", &RuntimeConfig::should_mock_sensors, &RuntimeConfig::use_real_sensors},
        {"usb", &RuntimeConfig::should_mock_usb, nullptr},
        {"mdns", &RuntimeConfig::should_mock_mdns, nullptr},
    };
    for (const Row& row : rows) {
        INFO(row.service);
        RuntimeConfig config;
        CHECK_FALSE((config.*row.mocked)()); // production
        config.test_mode = true;
        CHECK((config.*row.mocked)());
        if (row.use_real) {
            config.*row.use_real = true;
            CHECK_FALSE((config.*row.mocked)());
        }
    }

    RuntimeConfig no_ams;
    no_ams.test_mode = true;
    no_ams.disable_mock_ams = true;
    CHECK_FALSE(no_ams.should_mock_ams());
    no_ams.use_real_ams = true;
    CHECK_FALSE(no_ams.should_mock_ams());
}

TEST_CASE("RuntimeConfig: the splash is skipped by --skip-splash or test mode",
          "[runtime_config]") {
    struct Row {
        bool test_mode, skip_splash, skipped;
    };
    for (const Row& row :
         {Row{false, false, false}, Row{false, true, true}, Row{true, false, true}}) {
        CAPTURE(row.test_mode, row.skip_splash);
        RuntimeConfig config;
        config.test_mode = row.test_mode;
        config.skip_splash = row.skip_splash;
        CHECK(config.should_skip_splash() == row.skipped);
        CHECK(config.is_test_mode() == row.test_mode);
    }
}
