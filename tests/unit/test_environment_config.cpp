// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../test_helpers/scoped_env.h"
#include "environment_config.h"

#include <optional>

#include "../catch_amalgamated.hpp"

using namespace helix;
using namespace helix::config;

TEST_CASE("EnvironmentConfig::get_int basic parsing", "[environment][config]") {
    struct Row {
        const char* text; ///< nullptr = unset
        int min;
        int max;
        std::optional<int> expected;
    };
    const Row rows[] = {
        {"42", 0, 100, 42},
        {"0", 0, 100, 0},
        {"100", 0, 100, 100},
        {"-1", 0, 100, std::nullopt},
        {"101", 0, 100, std::nullopt},
        {nullptr, 0, 100, std::nullopt},
        {"abc", 0, 100, std::nullopt},
        {"42abc", 0, 100, std::nullopt},
        {"", 0, 100, std::nullopt},
        {"-50", -100, 0, -50},
    };
    for (const Row& row : rows) {
        CAPTURE(row.text ? row.text : "(unset)");
        ScopedEnv guard("TEST_INT_VAR", row.text);
        CHECK(EnvironmentConfig::get_int("TEST_INT_VAR", row.min, row.max) == row.expected);
    }
}
