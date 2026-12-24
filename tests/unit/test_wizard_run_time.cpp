// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_wizard_run_time.cpp
 * @brief A setup wizard run's duration counts monotonic time, so a wall clock
 *        that setup itself sets (NTP after Wi-Fi) cannot stretch it, and the
 *        wall clock only bridges a restart, capped.
 */

#include "system/usage_history.h"

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using helix::telemetry::UsageHistory;
using WizardTime = UsageHistory::WizardTime;

TEST_CASE("Wizard run time counts monotonic time and bridges a restart by the capped wall clock",
          "[telemetry][wizard_run]") {
    // Each run steps at wall 1000 / mono 50, then 1020 / 70, then `third`, and finishes 10 s
    // later. A process other than "a" is a restart.
    struct Row {
        const char* name;
        WizardTime third;
        int duration;
    };
    const Row rows[] = {
        // Wi-Fi brings NTP: the wall clock leaps by weeks, the monotonic one by 30 s.
        {"clock jump during setup", {1020 + 30 * 86400, 100, "a"}, 20 + 30 + 10},
        {"short restart", {1100, 3, "b"}, 20 + 80 + 10},
        {"restart across a clock jump",
         {1020 + 400 * 86400, 3, "b"},
         20 + UsageHistory::kWizardRestartBridgeSec + 10},
        {"clock set backward across a restart", {10, 3, "b"}, 20 + 0 + 10},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        UsageHistory history;
        history.wizard_step("language", 1, WizardTime{1000, 50, "a"});
        history.wizard_step("wifi", 4, WizardTime{1020, 70, "a"});
        history.wizard_step("connection", 5, row.third);
        const auto reports = history.wizard_finish(
            WizardTime{row.third.wall_sec + 10, row.third.mono_sec + 10, row.third.process});
        REQUIRE(reports.size() == 1);
        CHECK(reports[0]["duration_sec"] == row.duration);
    }
}

TEST_CASE("Wizard run time: an abandoned run reports the time to its last step",
          "[telemetry][wizard_run]") {
    UsageHistory history;
    history.wizard_step("language", 1, WizardTime{1000, 50, "a"});
    history.wizard_step("wifi", 4, WizardTime{1040, 90, "a"});
    history.wizard_abandon_open();
    const auto reports = history.take_wizard_reports();
    REQUIRE(reports.size() == 1);
    CHECK(reports[0]["duration_sec"] == 40);
    CHECK(reports[0]["completed"] == false);
}
