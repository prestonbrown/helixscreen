// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
// tests/unit/test_jog_coalescer.cpp
#include "jog_coalescer.h"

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
