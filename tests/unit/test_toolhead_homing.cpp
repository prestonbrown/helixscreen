// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#include "../test_helpers/printer_state_test_access.h"
#include "app_globals.h"
#include "async_lifetime_guard.h"
#include "core/update_queue.h"
#include "lvgl_test_fixture.h"
#include "moonraker_api.h"
#include "moonraker_client_mock.h"
#include "moonraker_error.h"
#include "printer_calibration_state.h"
#include "printer_discovery.h"
#include "printer_motion_state.h"
#include "printer_print_state.h"
#include "printer_state.h"
#include "toolhead_homing.h"

#include <chrono>
#include <functional>
#include <optional>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

TEST_CASE("ensure_homed_then without an API never runs then()", "[homing][toolhead]") {
    LVGLTestFixture fixture;
    helix::PrinterState& state = get_printer_state();
    state.init_subjects(false);
    struct Row {
        const char* axes;
        helix::HomingPolicy policy;
        bool takes_error;
    };
    const Row rows[] = {
        // Nothing to send G28 with, and no error callback to call.
        {"", helix::HomingPolicy::IfNeeded, false},
        // The error proves Always asked for a G28 on a homed toolhead.
        {"xyz", helix::HomingPolicy::Always, true},
    };
    for (const Row& row : rows) {
        CAPTURE(row.axes);
        lv_subject_set_string(state.motion_state().get_homed_axes_subject(), row.axes);
        helix::AsyncLifetimeGuard guard;
        bool ran = false;
        std::optional<MoonrakerErrorType> error;
        std::function<void(const MoonrakerError&)> on_error;
        if (row.takes_error) {
            on_error = [&error](const MoonrakerError& err) { error = err.type; };
        }
        helix::ensure_homed_then(nullptr, guard, [&ran] { ran = true; }, on_error, row.policy);
        CHECK_FALSE(ran);
        if (row.takes_error) {
            REQUIRE(error);
            CHECK(*error == MoonrakerErrorType::CONNECTION_LOST);
        }
    }
}

TEST_CASE("a Z home position is declared by safe_z_home or homing_override only",
          "[homing][toolhead]") {
    const auto declared = [](std::initializer_list<const char*> names) {
        nlohmann::json objects = nlohmann::json::array();
        for (const char* n : names) {
            objects.push_back(n);
        }
        helix::PrinterDiscovery hw;
        hw.parse_objects(objects);
        return helix::declares_z_home_position(hw);
    };
    CHECK(declared({"toolhead", "safe_z_home"}));
    CHECK(declared({"toolhead", "homing_override"}));
    CHECK_FALSE(declared({"toolhead", "probe", "bed_mesh"}));
}

TEST_CASE("ensure_homed_then's continuation is not refused as someone else's busy",
          "[homing][toolhead][busy_guard]") {
    LVGLTestFixture fixture;
    helix::PrinterState& state = get_printer_state();
    state.init_subjects(false);
    state.set_klippy_state_sync(helix::KlippyState::READY);
    lv_subject_set_int(state.print_state().get_print_state_enum_subject(),
                       static_cast<int>(helix::PrintJobState::STANDBY));
    lv_subject_set_string(state.motion_state().get_homed_axes_subject(), "");

    MoonrakerClientMock client{MoonrakerClientMock::PrinterType::VORON_24};
    client.connect("ws://mock/websocket", []() {}, []() {});
    MoonrakerAPI api{client, state};

    helix::AsyncLifetimeGuard guard;
    bool ran = false;
    bool refused_as_external = true;
    helix::ensure_homed_then(
        &api, guard,
        [&] {
            ran = true;
            refused_as_external = state.is_external_blocking_operation_active();
        },
        nullptr);
    // The G28 is seen holding idle_timeout "Printing", and the homing macro is
    // still moving the bed past SETTLE when G28 acks. Ownership needs the send
    // to precede the episode, so the episode is observed now and allowed to
    // settle.
    lv_subject_set_int(state.calibration_state().get_idle_timeout_printing_subject(), 1);
    state.calibration_state().idle_timeout_busy().set_printing(true);
    helix::BusyClock::advance_for_test(helix::IdleTimeoutBusy::kSettle +
                                       std::chrono::milliseconds(100));
    REQUIRE(state.is_blocking_operation_active());
    helix::ui::UpdateQueue::instance().drain();

    REQUIRE(ran);
    CHECK_FALSE(refused_as_external);

    PrinterStateTestAccess::set_sustained_idle_timeout_printing(state, false);
    client.stop_temperature_simulation();
    client.disconnect();
}
