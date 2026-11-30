// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// A mock destroyed while it is busy: simulation thread running, a calibration's
// console timer armed and a restart in flight. The destructor has to stop all
// three before the state they touch goes away.

#include "../lvgl_test_fixture.h"
#include "lvgl/lvgl.h"
#include "moonraker_client_mock.h"

#include <cstddef>

#include "../catch_amalgamated.hpp"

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
