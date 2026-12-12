// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../lvgl_test_fixture.h"
#include "../ui_test_utils.h"
#include "app_globals.h"
#include "calibration_abort.h"
#include "core/update_queue.h"
#include "moonraker_api_mock.h"
#include "moonraker_client_mock.h"
#include "printer_network_state.h"
#include "printer_state.h"

#include <algorithm>
#include <chrono>
#include <lvgl.h>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "../catch_amalgamated.hpp"

// The mock routes the two halves of the sequence to different objects:
// printer.emergency_stop queues helix::ui::queue_update(SHUTDOWN) onto the
// process-global PrinterState (fires when the queue is drained), while
// printer.firmware_restart delivers notify_klippy_disconnected synchronously,
// sets THIS client's klippy_state to STARTUP, and returns it to READY on a
// background thread after 3 s divided by the speedup. So M112 is proven by the
// global state's subject, the restart by the client leaving and re-entering READY.
//
// Order is proven by the final print phase: emergency_stop_internal() sets
// the mock's phase to ERROR and trigger_restart() clears it to IDLE, so a
// restart that ran BEFORE the stop leaves the client in ERROR.
TEST_CASE_METHOD(LVGLTestFixture, "emergency_stop_and_restart sends M112 then a firmware restart",
                 "[calibration][abort]") {
    helix::PrinterState state;
    state.init_subjects(false);
    // Speedup 1000: the mock's 3 s firmware restart takes ~10 ms of real time.
    MoonrakerClientMock client(MoonrakerClientMock::PrinterType::VORON_24, 1000.0);
    MoonrakerAPIMock api(client, state);
    REQUIRE(client.get_klippy_state() == MoonrakerClientMock::KlippyState::READY);
    REQUIRE(client.get_print_phase() == MoonrakerClientMock::MockPrintPhase::IDLE);
    // The mock's M112 lands on the global state; its subjects must exist, and
    // READY is 0, so an uninitialised subject would pass the check below.
    get_printer_state().init_subjects(false);
    get_printer_state().set_klippy_state_sync(helix::KlippyState::READY);
    REQUIRE(static_cast<helix::KlippyState>(lv_subject_get_int(
                get_printer_state().network_state().get_klippy_state_subject())) ==
            helix::KlippyState::READY);

    // Every webhooks state the client announces and its klippy disconnect, in
    // order. The return to READY is announced from the mock's restart thread, so
    // the record is shared and locked, and outlives this frame for a thread that
    // reports late.
    struct WebhookStates {
        std::mutex mutex;
        std::vector<std::string> seen;
    };
    auto states = std::make_shared<WebhookStates>();
    client.register_notify_update([states](const nlohmann::json& notification) {
        const auto params = notification.find("params");
        if (params == notification.end() || !params->is_array() || params->empty()) {
            return;
        }
        const auto webhooks = (*params)[0].find("webhooks");
        if (webhooks == (*params)[0].end() || !webhooks->contains("state")) {
            return;
        }
        std::lock_guard<std::mutex> lock(states->mutex);
        states->seen.push_back((*webhooks)["state"].get<std::string>());
    });
    client.register_method_callback("notify_klippy_disconnected", "calibration_abort_test",
                                    [states](const nlohmann::json&) {
                                        std::lock_guard<std::mutex> lock(states->mutex);
                                        states->seen.emplace_back("disconnected");
                                    });
    const auto announced = [&states] {
        std::lock_guard<std::mutex> lock(states->mutex);
        return states->seen;
    };

    helix::emergency_stop_and_restart(&api, "Test");

    // restart_firmware ran inside M112's success callback, synchronously: the
    // restart had begun by the time the helper returned. The client's own state
    // cannot say so, since its restart thread may already have returned it to
    // READY on a slow runner.
    const auto at_return = announced();
    const auto restart = std::find(at_return.begin(), at_return.end(), "disconnected");
    REQUIRE(restart != at_return.end());
    // The mock announces M112's shutdown to this client too, ahead of the restart.
    CHECK(std::find(at_return.begin(), restart, "shutdown") != restart);

    bool saw_shutdown = false;
    bool back_to_ready = false;
    for (int i = 0; i < 400 && !back_to_ready; ++i) {
        helix::ui::UpdateQueue::instance().drain_until_empty();
        lv_tick_inc(5);
        lv_timer_handler_safe();
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
        saw_shutdown =
            saw_shutdown || static_cast<helix::KlippyState>(lv_subject_get_int(
                                get_printer_state().network_state().get_klippy_state_subject())) ==
                                helix::KlippyState::SHUTDOWN;
        back_to_ready =
            saw_shutdown && client.get_klippy_state() == MoonrakerClientMock::KlippyState::READY;
    }
    CHECK(saw_shutdown);
    CHECK(back_to_ready);
    CHECK(client.get_print_phase() == MoonrakerClientMock::MockPrintPhase::IDLE);
}

TEST_CASE("emergency_stop_and_restart with no API does nothing", "[calibration][abort]") {
    helix::emergency_stop_and_restart(nullptr, "Test"); // must not crash
    SUCCEED();
}
