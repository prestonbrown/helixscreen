// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// The mock's own LVGL timers, run for real: the capture-replay timer firing
// into the mock that armed it, and a mock destroyed while it is busy
// (simulation thread running, a calibration's console timer armed and a
// restart in flight), whose destructor has to stop all three before the state
// they touch goes away.

#include "../lvgl_test_fixture.h"
#include "../test_helpers/moonraker_client_mock_test_access.h"
#include "lvgl/lvgl.h"
#include "moonraker_client_mock.h"

#include <atomic>
#include <chrono>
#include <cstddef>
#include <fstream>
#include <string>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

namespace {

size_t live_lv_timers() {
    size_t n = 0;
    for (lv_timer_t* t = lv_timer_get_next(nullptr); t != nullptr; t = lv_timer_get_next(t)) {
        ++n;
    }
    return n;
}

} // namespace

TEST_CASE_METHOD(LVGLTestFixture,
                 "MoonrakerClientMock: destroying a busy mock leaves no timer or thread behind",
                 "[mock][lifetime]") {
    const size_t timers_before = live_lv_timers();
    {
        MoonrakerClientMock mock(MoonrakerClientMock::PrinterType::VORON_24, 50.0);
        mock.connect("ws://127.0.0.1:7125/websocket", []() {}, []() {});
        mock.gcode_script("PID_CALIBRATE HEATER=extruder TARGET=200");
        REQUIRE(live_lv_timers() > timers_before);
        mock.gcode_script("FIRMWARE_RESTART");
    }
    CHECK(live_lv_timers() == timers_before);
    // A timer the destructor left armed would fire here into freed state.
    process_lvgl(2000);
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "MoonrakerClientMock: an armed capture replay plays through its own timer",
                 "[mock][replay][replay_timer]") {
    const std::string script_path = helix::test::config_sandbox_dir() + "/replay_timer.json";
    {
        std::ofstream out(script_path);
        out << R"({"events":[{"t":0,"type":"gcode_response","line":"replayed line"}]})";
    }
    MoonrakerClientMock mock(MoonrakerClientMock::PrinterType::VORON_24, 1.0);
    std::atomic<bool> replayed{false};
    mock.register_method_callback("notify_gcode_response", "replay_timer_test",
                                  [&replayed](const nlohmann::json& msg) {
                                      if (msg["params"][0].get<std::string>() == "replayed line") {
                                          replayed = true;
                                      }
                                  });
    REQUIRE(mock.arm_event_replay(script_path));
    mock.connect("ws://127.0.0.1:7125/websocket", []() {}, []() {});
    // connect() starts the timer with a grace period before the first event;
    // moving the origin to now lets the timer's first tick reach it.
    helix::MoonrakerClientMockTestAccess::set_replay_start(mock, std::chrono::steady_clock::now());

    // The replay timer repeats, and the fixture's pump only fires one-shot
    // timers, so LVGL's own handler runs it here.
    for (int i = 0; i < 50 && !replayed; ++i) {
        lv_tick_inc(20);
        lv_timer_handler();
    }
    CHECK(replayed);
    mock.stop_temperature_simulation();
    mock.disconnect();
}
