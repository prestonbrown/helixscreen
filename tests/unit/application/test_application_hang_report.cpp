// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// The main-loop hang report against the platform's background state: a loop
// that is parked because the app is in the background is not a hang. And what
// a report written by another thread says the main thread was waiting on.

#include "application.h"
#include "memory_utils.h"
#include "system/telemetry_manager.h"
#include "test_helpers/application_test_access.h"
#include "test_helpers/log_capture.h"
#include "test_helpers/telemetry_test_fixture.h"

#include <chrono>
#include <optional>
#include <string>
#include <thread>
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
    ApplicationTestAccess::report_main_loop_stall(60000);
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
TEST_CASE_METHOD(TelemetryTestFixture,
                 "A hang reported from another thread names what the main thread waits on",
                 "[application][2163]") {
    auto& tm = TelemetryManager::instance();
    tm.set_enabled(true);
    helix_notify_app_foregrounded();
    REQUIRE_FALSE(ApplicationTestAccess::app_backgrounded());
    helix::LogCapture capture;

    // The main thread blocks in join() below, on a futex, as a UI thread waiting
    // for another thread's lock does. The reporter reports once the main thread is
    // off the CPU, giving up after about a second. Its stat line reads S from the
    // moment it sets its sleeping state, while it is still on the run queue, and
    // the kernel names a wait channel only once it has left that queue: so the
    // reporter waits for both. A kernel without symbol names, or a sandbox, never
    // names a channel, and there the reporter settles for S when it gives up.
    bool main_waiting = false;
    bool kernel_names_wait_channels = false;
    std::thread reporter([&] {
        for (int i = 0; i < 500 && !kernel_names_wait_channels; ++i) {
            const auto main = helix::read_proc_stat();
            main_waiting = main && main->state == "S";
            kernel_names_wait_channels =
                main_waiting && helix::read_main_thread_wchan().has_value();
            if (!kernel_names_wait_channels) {
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
            }
        }
        ApplicationTestAccess::report_main_loop_stall(60000);
    });
    reporter.join();

    REQUIRE(main_waiting);
    const auto snapshot = tm.get_queue_snapshot();
    REQUIRE(snapshot.size() == 1);
    const auto& e = snapshot[0];
    REQUIRE(e.at("code") == "main_loop_hang");
    REQUIRE(e.contains("main_state"));
    CHECK(e["main_state"] == "S");
    CHECK(capture.has_line_with({"[Application] main loop stalled 60000ms: state=S"}));
    if (!kernel_names_wait_channels) {
        CHECK(
            capture.has_line_with({"[Application] main loop stalled 60000ms: state=S wchan=none"}));
        SKIP("this kernel names no wait channel");
    }
    REQUIRE(e.contains("main_wchan"));
    CHECK(e["main_wchan"].get<std::string>().rfind("futex", 0) == 0);
    CHECK(capture.has_line_with({"[Application] main loop stalled 60000ms: state=S wchan=futex"}));
}
#endif
