// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../lvgl_test_fixture.h"
#include "../test_helpers/holding_motion_api.h"
#include "../test_helpers/mock_client_subclass.h"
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
#include "toolhead_move_sender.h"

#include <chrono>
#include <optional>
#include <string>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using helix::AxisBounds;
using helix::AxisMove;
using helix::AxisTarget;
using helix::HoldingAPI;
using helix::ToolheadMoveSender;

namespace {

AxisBounds bounds_xyz() {
    AxisBounds b;
    b.has_x = b.has_y = b.has_z = true;
    b.x_min = 0.0f;
    b.x_max = 300.0f;
    b.y_min = 0.0f;
    b.y_max = 300.0f;
    b.z_min = 0.0f;
    b.z_max = 250.0f;
    return b;
}

AxisTarget xy(double x, double y) {
    AxisTarget t;
    t.x = x;
    t.y = y;
    return t;
}

class SenderFixture : public LVGLTestFixture {
  public:
    SenderFixture()
        : sender_(lifetime_, "SenderTest",
                  {[this]() { ++acks_; }, [this](const MoonrakerError&) { ++errors_; },
                   [this](const helix::JogCoalescer::CoalescedMove&) { return may_flush_; }}) {}

    static void drain() {
        helix::ui::UpdateQueue::instance().drain_until_empty();
    }

    void ack(size_t i) {
        held()[i].on_success();
        drain();
    }

    std::vector<helix::HoldingMotionAPI::Held>& held() {
        return api_.holding_.held;
    }

    MoonrakerClientMock client_{MoonrakerClientMock::PrinterType::VORON_24};
    HoldingAPI api_{client_, get_printer_state()};
    helix::AsyncLifetimeGuard lifetime_;
    int acks_ = 0;
    int errors_ = 0;
    bool may_flush_ = true;
    ToolheadMoveSender sender_;
};

} // namespace

TEST_CASE_METHOD(SenderFixture, "move sender: one target in flight, the newest sent on ack",
                 "[move_sender]") {
    REQUIRE(sender_.send_target(&api_, xy(10, 10), bounds_xyz(), 5.0));
    REQUIRE(held().size() == 1);
    CHECK(sender_.send_target(&api_, xy(20, 20), bounds_xyz(), 5.0));
    CHECK(sender_.send_target(&api_, xy(30, 30), bounds_xyz(), 5.0));
    CHECK(held().size() == 1);

    ack(0);
    REQUIRE(held().size() == 2);
    CHECK(*held()[1].target.x == Catch::Approx(30.0));
    CHECK(*held()[1].target.y == Catch::Approx(30.0));
    CHECK(acks_ == 1);

    ack(1);
    CHECK(held().size() == 2);
    CHECK_FALSE(sender_.coalescer().in_flight());
}

TEST_CASE_METHOD(SenderFixture, "move sender: a target outside the bounds is sent clamped",
                 "[move_sender]") {
    AxisTarget t = xy(-50, 400);
    t.z = 900.0;
    REQUIRE(sender_.send_target(&api_, t, bounds_xyz(), 5.0));
    REQUIRE(held().size() == 1);
    CHECK(*held()[0].target.x == Catch::Approx(0.0));
    CHECK(*held()[0].target.y == Catch::Approx(300.0));
    CHECK(*held()[0].target.z == Catch::Approx(250.0));
    // The script starts from the reported Z.
    REQUIRE(held()[0].start_z.has_value());
    CHECK(*held()[0].start_z == Catch::Approx(5.0));
}

TEST_CASE_METHOD(SenderFixture, "move sender: a coalesced move is dropped once moves stop",
                 "[move_sender]") {
    REQUIRE(sender_.send_target(&api_, xy(10, 10), bounds_xyz(), 5.0));
    REQUIRE(sender_.send_target(&api_, xy(20, 20), bounds_xyz(), 5.0));
    REQUIRE(held().size() == 1);

    may_flush_ = false;
    ack(0);
    CHECK(held().size() == 1);
    CHECK(acks_ == 1);
    CHECK_FALSE(sender_.coalescer().in_flight());

    // With the gate open again, the next target goes straight out.
    may_flush_ = true;
    REQUIRE(sender_.send_target(&api_, xy(30, 30), bounds_xyz(), 5.0));
    CHECK(held().size() == 2);
}

// Z goes out absolute, never below the floor

TEST_CASE_METHOD(SenderFixture, "move sender: a refused X half drops the Z queued behind it",
                 "[move_sender][z-floor]") {
    REQUIRE(sender_.send_delta(&api_, AxisMove{0.0, 0.0, -1.0}, 10.0)); // Z in flight
    REQUIRE(sender_.send_delta(&api_, AxisMove{0.0, 0.0, -2.0}, 10.0));
    REQUIRE(sender_.send_delta(&api_, AxisMove{4.0, 0.0, 0.0}, 10.0));
    ack(0);
    REQUIRE(api_.holding_.held_relative.size() == 1); // X now, Z deferred
    MoonrakerError err;
    err.message = "Move out of range";
    api_.holding_.held_relative[0].on_error(err);
    drain();
    CHECK(errors_ == 1);
    CHECK_FALSE(sender_.coalescer().in_flight());
    CHECK(held().size() == 1);
    CHECK(api_.holding_.held_relative.size() == 1);
}

TEST_CASE("ensure_homed_then without an API never runs then()", "[homing][toolhead]") {
    LVGLTestFixture fixture;
    helix::PrinterState& state = get_printer_state();
    state.init_subjects(false);
    lv_subject_set_string(state.motion_state().get_homed_axes_subject(), "xyz");
    helix::AsyncLifetimeGuard guard;
    bool ran = false;
    std::optional<MoonrakerErrorType> error;
    // The error proves Always asked for a G28 on a homed toolhead; a caller may take none.
    const auto then = [&ran] { ran = true; };
    helix::ensure_homed_then(nullptr, guard, then, nullptr, helix::HomingPolicy::Always);
    helix::ensure_homed_then(
        nullptr, guard, then, [&error](const MoonrakerError& err) { error = err.type; },
        helix::HomingPolicy::Always);
    CHECK_FALSE(ran);
    CHECK(error == MoonrakerErrorType::CONNECTION_LOST);
}

TEST_CASE("a Z home position is declared by safe_z_home or homing_override only",
          "[homing][toolhead]") {
    const auto declared = [](const nlohmann::json& objects) {
        helix::PrinterDiscovery hw;
        hw.parse_objects(objects);
        return helix::declares_z_home_position(hw);
    };
    CHECK(declared(nlohmann::json::array({"toolhead", "safe_z_home"})));
    CHECK(declared(nlohmann::json::array({"toolhead", "homing_override"})));
    CHECK_FALSE(declared(nlohmann::json::array({"toolhead", "probe", "bed_mesh"})));
}

namespace {
/// A printer whose homing macro may refuse with a console message and no error.
class RefusingHomeClient : public helix::testing::MockClientSubclass {
  public:
    using MockClientSubclass::MockClientSubclass;
    std::string axes_after_g28;

    helix::RequestId
    send_jsonrpc(const std::string& method, const nlohmann::json& params,
                 helix::SharedCallback<void(const nlohmann::json&)> success_cb,
                 helix::SharedCallback<void(const MoonrakerError&)> error_cb, uint32_t timeout_ms,
                 bool silent,
                 std::optional<helix::rpc_error_policy::CallerIntent> intent) override {
        if (method == "printer.objects.query") {
            success_cb({{"result",
                         {{"status",
                           {{"toolhead", {{"homed_axes", axes_after_g28}}},
                            {"load_cell_probe", {{"is_calibrated", false}}}}}}}});
            return 1;
        }
        return MockClientSubclass::send_jsonrpc(method, params, success_cb, error_cb, timeout_ms,
                                                silent, intent);
    }
};
} // namespace

TEST_CASE("ensure_homed_then stops when a G28 without an error left an axis unhomed",
          "[homing][toolhead]") {
    LVGLTestFixture fixture;
    helix::PrinterState& state = get_printer_state();
    state.init_subjects(false);
    for (const char* axes : {"xy", "xyz"}) {
        CAPTURE(axes);
        lv_subject_set_string(state.motion_state().get_homed_axes_subject(), "");
        helix::testing::ShutdownFirst<RefusingHomeClient> client{
            MoonrakerClientMock::PrinterType::VORON_24};
        client.axes_after_g28 = axes;
        MoonrakerAPI api{client, state};
        helix::AsyncLifetimeGuard guard;
        bool ran = false, failed = false;
        helix::ensure_homed_then(
            &api, guard, [&] { ran = true; }, [&](const MoonrakerError&) { failed = true; });
        helix::ui::UpdateQueue::instance().drain_until_empty();
        CHECK(ran == (std::string(axes) == "xyz"));
        CHECK(failed == !ran);
    }
}

namespace {
/// A printer whose homing macro may refuse with a console message and no error.
class RefusingHomeClient : public helix::testing::MockClientSubclass {
  public:
    using MockClientSubclass::MockClientSubclass;
    std::string axes_after_g28;

    helix::RequestId
    send_jsonrpc(const std::string& method, const nlohmann::json& params,
                 helix::SharedCallback<void(const nlohmann::json&)> success_cb,
                 helix::SharedCallback<void(const MoonrakerError&)> error_cb, uint32_t timeout_ms,
                 bool silent,
                 std::optional<helix::rpc_error_policy::CallerIntent> intent) override {
        if (method == "printer.objects.query") {
            success_cb({{"result",
                         {{"status",
                           {{"toolhead", {{"homed_axes", axes_after_g28}}},
                            {"load_cell_probe", {{"is_calibrated", false}}}}}}}});
            return 1;
        }
        return MockClientSubclass::send_jsonrpc(method, params, success_cb, error_cb, timeout_ms,
                                                silent, intent);
    }
};
} // namespace

TEST_CASE("ensure_homed_then stops when a G28 without an error left an axis unhomed",
          "[homing][toolhead]") {
    LVGLTestFixture fixture;
    helix::PrinterState& state = get_printer_state();
    state.init_subjects(false);
    for (const char* axes : {"xy", "xyz"}) {
        CAPTURE(axes);
        lv_subject_set_string(state.motion_state().get_homed_axes_subject(), "");
        helix::testing::ShutdownFirst<RefusingHomeClient> client{
            MoonrakerClientMock::PrinterType::VORON_24};
        client.axes_after_g28 = axes;
        MoonrakerAPI api{client, state};
        helix::AsyncLifetimeGuard guard;
        bool ran = false;
        bool failed = false;
        helix::ensure_homed_then(
            &api, guard, [&] { ran = true; }, [&](const MoonrakerError&) { failed = true; });
        helix::ui::UpdateQueue::instance().drain_until_empty();
        CHECK(ran == (std::string(axes) == "xyz"));
        CHECK(failed == !ran);
    }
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
    helix::ui::UpdateQueue::instance().drain_until_empty();

    REQUIRE(ran);
    CHECK_FALSE(refused_as_external);

    PrinterStateTestAccess::set_sustained_idle_timeout_printing(state, false);
    client.stop_temperature_simulation();
    client.disconnect();
}

TEST_CASE("each homing policy sends its command", "[homing][toolhead]") {
    struct Row {
        helix::HomingPolicy policy;
        bool homed, declared;
        const char* command; // empty: nothing to send
    };
    constexpr auto kRehomeZ = helix::HomingPolicy::RehomeZ;
    const Row rows[] = {
        {kRehomeZ, false, false, "G28"},
        {kRehomeZ, false, true, "G28"},
        // Homed, and the config says where Z homes.
        {kRehomeZ, true, true, "G28 Z"},
        // A probe that is the Z endstop would home Z wherever the head stands.
        {kRehomeZ, true, false, "G28"},
        {helix::HomingPolicy::IfNeeded, true, false, ""},
        {helix::HomingPolicy::IfNeeded, false, false, "G28"},
        {helix::HomingPolicy::Always, true, false, "G28"},
    };
    for (const Row& row : rows) {
        CAPTURE(static_cast<int>(row.policy), row.homed, row.declared);
        const char* sent = helix::homing_gcode(row.policy, row.homed, row.declared);
        CHECK(std::string(sent ? sent : "") == row.command);
    }
}

TEST_CASE_METHOD(SenderFixture, "move sender: a stale-high start never sends Z below the floor",
                 "[move_sender][z-floor]") {
    // The report says 0.5, but the head already stands at 0: a status older than
    // the last ack. The caller judged -1 from 0.5 and let it through; the wire
    // still never names a Z below 0.
    sender_.report_z(0.5);
    REQUIRE(sender_.send_delta(&api_, AxisMove{0.0, 0.0, -1.0}, 0.5));
    REQUIRE(held().size() == 1);
    REQUIRE(held()[0].target.z.has_value());
    CHECK(*held()[0].target.z >= helix::kZJogFloorMm);

    // An absolute target below the floor is raised to it too.
    ack(0);
    AxisTarget below;
    below.z = -3.0;
    helix::AxisBounds deep = bounds_xyz();
    deep.z_min = -5.0f;
    REQUIRE(sender_.send_target(&api_, below, deep, 0.5));
    REQUIRE(held().size() == 2);
    CHECK(*held()[1].target.z == Catch::Approx(helix::kZJogFloorMm));
}
