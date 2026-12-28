// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// The main-loop hang report against the platform's background state: a loop
// that is parked because the app is in the background is not a hang. And what
// a report written by another thread says the main thread was waiting on.

#include "application.h"
#include "freeze_report.h"
#include "memory_utils.h"
#include "system/telemetry_manager.h"
#include "test_helpers/application_test_access.h"
#include "test_helpers/log_capture.h"
#include "test_helpers/scoped_env.h"
#include "test_helpers/telemetry_test_fixture.h"
#include "test_helpers/unique_temp_dir.h"

#include <vector>

#include "../../catch_amalgamated.hpp"
#include "hv/json.hpp"

// The SDL event handler's bridges into Application.
extern "C" void helix_notify_app_backgrounded();
extern "C" void helix_notify_app_foregrounded();

TEST_CASE_METHOD(TelemetryTestFixture,
                 "A main-loop stall is reported as a hang only while the app is in the foreground",
                 "[application][2163]") {
    auto& tm = TelemetryManager::instance();
    tm.set_enabled(true);

    helix_notify_app_backgrounded();
    REQUIRE(ApplicationTestAccess::app_backgrounded());
    ApplicationTestAccess::report_main_loop_stall(60000);
    CHECK(tm.get_queue_snapshot().empty());

    helix_notify_app_foregrounded();
    REQUIRE_FALSE(ApplicationTestAccess::app_backgrounded());
    helix::LogCapture capture;
    helix::test::ScopedTempDir dir("hang_report");
    helix::ScopedEnv config_dir("HELIX_CONFIG_DIR", dir.path().c_str());
    ApplicationTestAccess::report_main_loop_stall(60000);
    CHECK(helix::freeze_report::load().find("main loop stopped for 60000 ms") != std::string::npos);
    CHECK(helix::freeze_report::unasked());
    const auto snapshot = tm.get_queue_snapshot();
    REQUIRE(snapshot.size() == 1);
    CHECK(snapshot[0].at("event") == "error_encountered");
    CHECK(snapshot[0].at("code") == "main_loop_hang");
#ifdef __linux__
    // The report reads /proc/self/stat once: the fault count and the state letter both
    // come from that one record.
    REQUIRE(snapshot[0].contains("main_state"));
    CHECK(snapshot[0]["main_state"] == "R");
    REQUIRE(snapshot[0].contains("major_faults"));
    CHECK(snapshot[0]["major_faults"].is_number_unsigned());
    // This case runs on the process's main thread, which is running: it waits in no channel,
    // and the log line for a debug bundle says so rather than printing an empty field.
    CHECK(capture.has_line_with({"[Application] main loop stalled 60000ms: state=R wchan=none"}));
    CHECK(capture.levels_for("[Application] main loop stalled") ==
          std::vector{spdlog::level::warn});
#endif
}

#ifdef __linux__
#endif
