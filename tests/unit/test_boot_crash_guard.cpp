// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_boot_crash_guard.cpp
 * @brief A run of crash resets stops boot from reconnecting to the printer behind them.
 */

#include "../test_helpers/config_test_access.h"
#include "boot_crash_guard.h"
#include "config.h"

#include "../catch_amalgamated.hpp"

using helix::choose_boot_printer;
using helix::kBootCrashFallbackThreshold;

namespace {
const std::vector<std::string> kPrinters = {"voron", "ender"};
}

TEST_CASE("A run of crashes falls back to the previous printer, or holds the connection",
          "[boot_crash_guard]") {
    constexpr int kAt = kBootCrashFallbackThreshold - 1; // the next crash reaches it
    struct Row {
        const char* name;
        bool crashed;
        int streak;
        bool held;
        const char* previous; // the boot's printer is "ender"
        int streak_out;
        const char* fallback;
        bool auto_connect, tripped;
    };
    const Row row = GENERATE_COPY(
        Row{"restart or power-on", false, kAt, false, "voron", kAt, "", true, false},
        Row{"first crash", true, 0, false, "voron", 1, "", true, false},
        Row{"one below", true, kAt - 1, false, "voron", kAt, "", true, false},
        Row{"threshold", true, kAt, false, "voron", 0, "voron", true, true},
        Row{"past the threshold", true, kAt + 5, false, "voron", 0, "voron", true, true},
        Row{"no previous printer", true, kAt, false, "", 0, "", false, true},
        Row{"previous was removed", true, kAt, false, "prusa", 0, "", false, true},
        Row{"previous is the crasher", true, kAt, false, "ender", 0, "", false, true},
        // The hold is read back from config on the next boot.
        Row{"held, power-cycled", false, 0, true, "", 0, "", false, false},
        Row{"held, crashed below", true, 0, true, "", 1, "", false, false},
        Row{"held, falls back", true, kAt, true, "voron", 0, "voron", true, true});
    INFO(row.name);
    const auto choice =
        choose_boot_printer(row.crashed, row.streak, row.held, "ender", row.previous, kPrinters);
    CHECK(choice.crash_streak == row.streak_out);
    CHECK(choice.fallback_id == row.fallback);
    CHECK(choice.auto_connect == row.auto_connect);
    CHECK(choice.tripped == row.tripped);
}

TEST_CASE("A healthy session ends the crash run and the connection hold", "[boot_crash_guard]") {
    helix::Config* cfg = helix::Config::get_instance();
    const nlohmann::json saved = helix::ConfigTestAccess::data(*cfg);
    helix::ConfigTestAccess::data(*cfg) = nlohmann::json{{"config_version", 3}};

    SECTION("a held connection made outside a pick") {
        cfg->set<bool>(helix::kBootConnectHoldKey, true);
        cfg->set<int>(helix::kBootCrashStreakKey, 2);
        cfg->set<int>(helix::kSwitchRestartStreakKey, 1);

        CHECK(helix::end_boot_crash_run(*cfg));
        CHECK_FALSE(cfg->get<bool>(helix::kBootConnectHoldKey, true));
        CHECK(cfg->get<int>(helix::kBootCrashStreakKey, -1) == 0);
        CHECK(cfg->get<int>(helix::kSwitchRestartStreakKey, -1) == 0);
    }
    SECTION("only the hold is set") {
        cfg->set<bool>(helix::kBootConnectHoldKey, true);
        CHECK(helix::end_boot_crash_run(*cfg));
        CHECK_FALSE(cfg->get<bool>(helix::kBootConnectHoldKey, true));
    }
    SECTION("nothing to clear asks for no save") {
        CHECK_FALSE(helix::end_boot_crash_run(*cfg));
    }

    helix::ConfigTestAccess::data(*cfg) = saved;
}
