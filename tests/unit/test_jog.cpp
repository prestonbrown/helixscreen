// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../../include/moonraker_api.h"
#include "../../include/moonraker_client_mock.h"
#include "../../include/printer_state.h"
#include "../../include/rpc_error_correlation.h"
#include "../../include/ui_error_reporting.h"
#include "../../include/ui_jog_pad.h"
#include "../lvgl_test_fixture.h"
#include "../test_helpers/gcode_error_router_test_access.h"
#include "../test_helpers/log_capture.h"
#include "../test_helpers/printer_state_test_access.h"
#include "../ui_test_utils.h"
#include "core/update_queue.h"
#include "gcode_error_router.h"
#include "jog_coalescer.h"
#include "printer_print_state.h"
#include "recovery_modal_presenter.h"

#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using helix::AxisMove;
using helix::JogCoalescer;

// Absolute targets: latest target wins

using helix::AxisTarget;

namespace {

AxisTarget target(double x, double y, double z) {
    AxisTarget t;
    t.x = x;
    t.y = y;
    t.z = z;
    return t;
}

} // namespace

TEST_CASE("JogCoalescer: the latest target wins over whatever was pending", "[jog_coalescer]") {
    JogCoalescer c;
    auto send = c.on_target(target(10.0, 20.0, 5.0));
    REQUIRE(send.has_value());
    CHECK(*send->x == 10.0);
    CHECK(*send->y == 20.0);
    CHECK(*send->z == 5.0);
    CHECK(c.in_flight());

    // A second target replaces the pending one entirely, never per axis.
    CHECK_FALSE(c.on_target(target(99.0, 99.0, 99.0)).has_value());
    AxisTarget x_only;
    x_only.x = 30.0;
    CHECK_FALSE(c.on_target(x_only).has_value());
    CHECK(c.predicted_x(0.0) == 30.0);
    auto flush = c.on_ack();
    REQUIRE(flush.has_value());
    const auto& replaced = std::get<AxisTarget>(*flush);
    CHECK(replaced.x == 30.0);
    CHECK_FALSE(replaced.y.has_value());
    CHECK_FALSE(replaced.z.has_value());
    // The flushed target is in flight; going idle needs its own ack.
    CHECK(c.in_flight());
    CHECK_FALSE(c.on_ack().has_value());
    CHECK_FALSE(c.in_flight());

    // A delta discards a pending target, and a target discards a pending delta.
    REQUIRE(c.on_target(target(10.0, 20.0, 5.0)).has_value());
    CHECK_FALSE(c.on_target(target(80.0, 0.0, 0.0)).has_value());
    CHECK_FALSE(c.on_tap({5.0, 0.0, -1.0}).has_value());
    CHECK(c.predicted_x(0.0) == 15.0); // the target in flight lands, then the delta adds
    CHECK(c.predicted_y(0.0) == 20.0);
    CHECK(c.predicted_z(25.0) == 4.0);
    flush = c.on_ack();
    REQUIRE(flush.has_value());
    CHECK(std::get<AxisMove>(*flush).dx == 5.0);
    CHECK(std::get<AxisMove>(*flush).dy == 0.0);
    CHECK_FALSE(c.on_target(target(7.0, 8.0, 9.0)).has_value());
    CHECK_FALSE(c.on_tap({2.0, 0.0, 0.0}).has_value());
    CHECK_FALSE(c.on_target(target(7.0, 8.0, 9.0)).has_value());
    flush = c.on_ack();
    REQUIRE(flush.has_value());
    CHECK(std::get<AxisTarget>(*flush).x == 7.0);
    CHECK(std::get<AxisTarget>(*flush).z == 9.0);

    JogCoalescer z_first;
    AxisTarget z_only;
    z_only.z = 15.0;
    REQUIRE(z_first.on_target(z_only).has_value());
    CHECK(z_first.predicted_x(42.0) == 42.0); // unset axes keep the current position
    CHECK(z_first.predicted_y(-3.0) == -3.0);
    CHECK(z_first.predicted_z(0.0) == 15.0);

    // A new target starts where the in-flight move ends, not the pending one.
    JogCoalescer d;
    CHECK(d.target_start_z(3.0) == 3.0);
    REQUIRE(d.on_target(target(0.0, 0.0, 10.0)).has_value());
    CHECK_FALSE(d.on_target(target(0.0, 0.0, 50.0)).has_value());
    CHECK(d.predicted_z(3.0) == 50.0);
    CHECK(d.target_start_z(3.0) == 10.0);
    JogCoalescer e;
    REQUIRE(e.on_tap({0.0, 0.0, 2.0}).has_value());
    CHECK_FALSE(e.on_tap({0.0, 0.0, 7.0}).has_value());
    CHECK(e.target_start_z(3.0) == 5.0);
}

TEST_CASE("z_jog_below_floor: queued taps cannot sum past Z 0", "[jog_coalescer][z-floor]") {
    // From Z 1, taps of -0.3 are judged from the predicted Z, in flight and
    // pending travel included: three fit, the fourth would end at -0.2.
    JogCoalescer c;
    const double current = 1.0;
    int sent = 0;
    for (int i = 0; i < 6; ++i) {
        if (helix::z_jog_below_floor(c.predicted_z(current), -0.3)) {
            continue;
        }
        c.on_tap({0.0, 0.0, -0.3});
        ++sent;
    }
    CHECK(sent == 3);
    CHECK(c.predicted_z(current) == Catch::Approx(0.1));
    CHECK_FALSE(helix::z_jog_below_floor(c.predicted_z(current), 0.3));
}

TEST_CASE("CommandedZ: a head moved elsewhere is followed once nothing is in flight",
          "[jog_coalescer][z-floor]") {
    // An estimate only: the sender's floor clamp, not this, keeps Z above 0.
    helix::CommandedZ z;
    z.sent(AxisMove{0.0, 0.0, 5.0}, 10.0);
    z.acked();
    z.reported(40.0); // a console move raised the head
    CHECK(z.value(40.0) == 40.0);
}

TEST_CASE("CommandedZ: a refused move does not count, the acked one before it does",
          "[jog_coalescer][z-floor]") {
    helix::CommandedZ z;
    z.sent(AxisMove{0.0, 0.0, -1.0}, 2.0);
    z.acked();
    z.sent(AxisMove{0.0, 0.0, -1.0}, 2.0);
    CHECK(z.value(2.0) == 0.0);
    z.failed();
    CHECK(z.value(2.0) == 1.0);
}

TEST_CASE("CommandedZ: a target sets the Z, one without Z keeps it", "[jog_coalescer][z-floor]") {
    helix::CommandedZ z;
    z.sent(target(0.0, 0.0, 40.0), 2.0);
    CHECK(z.value(2.0) == 40.0);
    z.acked();
    helix::AxisTarget xy;
    xy.x = 5.0;
    z.sent(xy, 2.0);
    CHECK(z.value(2.0) == 40.0);
}

// One readable toast per rejected jog, against the mock client.
//
// A Klipper rejection arrives twice: as the RPC error, which the caller toasts, and as a `!!`
// line on the gcode response stream, which the real GcodeErrorRouter must suppress. The
// broadcast lands first, so the router's deferred re-check is what closes the gap.

using namespace helix;

TEST_CASE_METHOD(LVGLTestFixture, "mock jog rejection surfaces exactly one readable toast",
                 "[api][movement][errors][mock_fidelity][e2e]") {
    rpc_error_correlation::clear_for_test();

    ExclusiveLogCapture log(512);

    MoonrakerClientMock mock(MoonrakerClientMock::PrinterType::VORON_24);
    PrinterState state;
    state.init_subjects(false);
    state.set_klippy_state_sync(KlippyState::READY);
    lv_subject_set_int(state.print_state().get_print_state_enum_subject(),
                       static_cast<int>(PrintJobState::STANDBY));
    helix::PrinterStateTestAccess::set_sustained_idle_timeout_printing(state, false);
    mock.connect("ws://mock/websocket", []() {}, []() {});
    MoonrakerAPI api(mock, state);

    // The Voron 2.4 persona's X max is 175, so a normal-sized jog from here overshoots.
    mock.gcode_script("G28");
    mock.gcode_script("G0 X170");

    helix::ui::RecoveryModalPresenter presenter(nullptr);
    helix::GcodeErrorRouter router(&api, &mock, presenter);

    std::vector<std::string> error_notifications;
    helix::ui::set_test_notification_error_hook(
        [&error_notifications](const std::string& m) { error_notifications.push_back(m); });

    std::string rendered_toast;
    {
        // The MotionPanel jog error handler, verbatim (ui_panel_motion.cpp).
        api.motion().move_relative(50.0, 0.0, 0.0, 6000.0, 600.0, nullptr,
                                   [&](const MoonrakerError& err) {
                                       rendered_toast = err.user_message();
                                       NOTIFY_ERROR("Jog failed: {}", rendered_toast);
                                   });

        // Run past present_deferred_toast()'s 150ms re-check.
        helix::ui::UpdateQueue::instance().drain();
        process_lvgl(400);
        helix::ui::UpdateQueue::instance().drain();

        INFO("rendered toast: " << rendered_toast);
        CHECK(rendered_toast.find("out of range") != std::string::npos);
        CHECK(rendered_toast.find("An unknown error occurred") == std::string::npos);
        CHECK(rendered_toast.rfind("!!", 0) != 0);
        CHECK(log.count_containing("[USER] Jog failed: Move out of range") == 1);
        CHECK(log.count_containing("An unknown error occurred") == 0);

        // Which suppression arm fires depends on channel ordering.
        const int suppressed = log.count_containing("Suppressing deferred `!!` toast") +
                               log.count_containing("Suppressing duplicate (RPC-handled)");
        INFO("suppression log lines: " << suppressed);
        CHECK(suppressed >= 1);

        CHECK(error_notifications == std::vector<std::string>{"Jog failed: " + rendered_toast});
    }
    helix::ui::set_test_notification_error_hook(nullptr);

    mock.stop_temperature_simulation();
    mock.disconnect();
    rpc_error_correlation::clear_for_test();
}

using helix::jog_pad_zone_for_offset;
using helix::JogDirection;
using helix::JogPadZoneOptions;

namespace {
constexpr int kRadius = 100;
const JogPadZoneOptions kFullPad{};

} // namespace

TEST_CASE("A full jog pad keeps its home button and eight wedges", "[jog_pad][motion]") {
    CHECK(jog_pad_zone_for_offset(0, 0, kRadius, kFullPad).home);
    CHECK(jog_pad_zone_for_offset(0, 0, kRadius, kFullPad).on_pad);
    CHECK_FALSE(jog_pad_zone_for_offset(kRadius + 1, 0, kRadius, kFullPad).on_pad);

    CHECK(jog_pad_zone_for_offset(0, -50, kRadius, kFullPad).direction == JogDirection::N);
    CHECK(jog_pad_zone_for_offset(50, -50, kRadius, kFullPad).direction == JogDirection::NE);
    CHECK(jog_pad_zone_for_offset(-50, 50, kRadius, kFullPad).direction == JogDirection::SW);

    CHECK(jog_pad_zone_for_offset(0, -40, kRadius, kFullPad).inner);
    CHECK_FALSE(jog_pad_zone_for_offset(0, -80, kRadius, kFullPad).inner);
}

TEST_CASE("clamp_jog_with_warn: the delta stops at the envelope and warns once when blocked",
          "[jog_coalescer]") {
    struct Row {
        double current, uncommitted, delta, min, max;
        bool already_warned;
        double allowed;
    };
    const Row rows[] = {
        {195.0, 0.0, 10.0, 0.0, 200.0, false, 5.0},
        {190.0, 5.0, 10.0, 0.0, 200.0, false, 5.0}, // queued travel counts
        {240.0, 8.0, 10.0, 0.0, 250.0, false, 2.0},
        {200.0, 0.0, 1.0, 0.0, 200.0, false, 0.0},
        {200.0, 0.0, 1.0, 0.0, 200.0, true, 0.0},   // blocked again: silent
        {205.0, 0.0, 1.0, 0.0, 200.0, false, 0.0},  // never reverses direction
        {200.0, 0.0, -1.0, 0.0, 200.0, true, -1.0}, // moving away clears the latch
        // A head parked past the max (a K2 at its brush) keeps its step toward the bed.
        {370.0, 0.0, -0.1, -6.2, 352.0, false, -0.1},
        {370.0, 0.0, -10.0, -6.2, 352.0, false, -10.0},
        {370.0, 0.0, 1.0, -6.2, 352.0, false, 0.0},
        {370.0, 0.0, -400.0, -6.2, 352.0, false, -376.2},
        {5.0, 0.0, -10.0, 0.0, 200.0, false, -5.0},
        {10.0, -5.0, -10.0, 0.0, 200.0, false, -5.0},
        {0.0, 0.0, -1.0, 0.0, 200.0, false, 0.0},
        {0.0, 0.0, 1.0, 0.0, 200.0, false, 1.0},
        // A negative soft limit is an ordinary bound.
        {0.0, 0.0, -10.0, -5.0, 200.0, false, -5.0},
        {-3.0, -1.0, -10.0, -5.0, 200.0, false, -1.0},
        {-5.0, 0.0, -1.0, -5.0, 200.0, false, 0.0},
        {-7.0, 0.0, -1.0, -5.0, 200.0, false, 0.0},
        {-5.0, 0.0, 2.0, -5.0, 200.0, false, 2.0},
    };
    for (const Row& row : rows) {
        CAPTURE(row.current, row.uncommitted, row.delta, row.min, row.max, row.already_warned);
        const auto r = helix::clamp_jog_with_warn(row.current, row.uncommitted, row.delta, row.min,
                                                  row.max, row.already_warned);
        const bool blocked = row.allowed == 0.0;
        CHECK_THAT(r.allowed, Catch::Matchers::WithinAbs(row.allowed, 1e-9));
        CHECK(r.latch == blocked);
        CHECK(r.warn == (blocked && !row.already_warned));
    }
}
