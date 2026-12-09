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

TEST_CASE("Wizard run time: a wall clock jump during setup does not count",
          "[telemetry][wizard_run]") {
    UsageHistory history;
    history.wizard_step("language", 1, WizardTime{100, 5000, "a"});
    // Wi-Fi brings NTP: the wall clock leaps by weeks, the monotonic one by 30 s.
    history.wizard_step("wifi", 4, WizardTime{100 + 30 * 86400, 5030, "a"});
    const auto reports = history.wizard_finish(WizardTime{100 + 30 * 86400 + 60, 5090, "a"});
    REQUIRE(reports.size() == 1);
    CHECK(reports[0]["duration_sec"] == 90);
}

TEST_CASE("Wizard run time: a restart is bridged by the wall clock, capped",
          "[telemetry][wizard_run]") {
    UsageHistory history;
    history.wizard_step("language", 1, WizardTime{1000, 50, "a"});
    history.wizard_step("wifi", 4, WizardTime{1020, 70, "a"});

    SECTION("a short restart counts its wall time") {
        history.wizard_step("connection", 5, WizardTime{1100, 3, "b"});
        const auto reports = history.wizard_finish(WizardTime{1110, 13, "b"});
        REQUIRE(reports.size() == 1);
        CHECK(reports[0]["duration_sec"] == 20 + 80 + 10);
    }
    SECTION("a restart across a clock jump counts at most the cap") {
        history.wizard_step("connection", 5, WizardTime{1020 + 400 * 86400, 3, "b"});
        const auto reports = history.wizard_finish(WizardTime{1030 + 400 * 86400, 13, "b"});
        REQUIRE(reports.size() == 1);
        CHECK(reports[0]["duration_sec"] == 20 + UsageHistory::kWizardRestartBridgeSec + 10);
    }
    SECTION("a clock set backward across a restart adds nothing") {
        history.wizard_step("connection", 5, WizardTime{10, 3, "b"});
        const auto reports = history.wizard_finish(WizardTime{20, 13, "b"});
        REQUIRE(reports.size() == 1);
        CHECK(reports[0]["duration_sec"] == 20 + 0 + 10);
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
