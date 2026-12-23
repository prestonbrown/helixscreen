// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "runtime_config.h"

#include "../catch_amalgamated.hpp"

TEST_CASE("TestConfig mocks in test mode everything not asked for real", "[test_config]") {
    const RuntimeConfig fresh;
    CHECK_FALSE(fresh.test_mode);
    CHECK_FALSE((fresh.use_real_wifi || fresh.use_real_ethernet || fresh.use_real_moonraker ||
                 fresh.use_real_files));

    struct Row {
        const char* name;
        bool test_mode, real_wifi, real_ethernet, real_moonraker, real_files;
        bool mock_wifi, mock_ethernet, mock_moonraker, test_files;
    };
    const Row rows[] = {
        {"production", false, false, false, false, false, false, false, false, false},
        {"production ignores real flags", false, true, true, true, true, false, false, false,
         false},
        {"test", true, false, false, false, false, true, true, true, true},
        {"real wifi", true, true, false, false, false, false, true, true, true},
        {"real ethernet", true, false, true, false, false, true, false, true, true},
        {"real moonraker", true, false, false, true, false, true, true, false, true},
        {"real files", true, false, false, false, true, true, true, true, false},
        {"all real", true, true, true, true, true, false, false, false, false},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        RuntimeConfig config;
        config.test_mode = row.test_mode;
        config.use_real_wifi = row.real_wifi;
        config.use_real_ethernet = row.real_ethernet;
        config.use_real_moonraker = row.real_moonraker;
        config.use_real_files = row.real_files;
        CHECK(config.is_test_mode() == row.test_mode);
        CHECK(config.should_mock_wifi() == row.mock_wifi);
        CHECK(config.should_mock_ethernet() == row.mock_ethernet);
        CHECK(config.should_mock_moonraker() == row.mock_moonraker);
        CHECK(config.should_use_test_files() == row.test_files);
    }
}
