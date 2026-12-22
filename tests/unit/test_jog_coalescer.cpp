// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
// tests/unit/test_jog_coalescer.cpp
#include "jog_coalescer.h"

#include "../catch_amalgamated.hpp"

using helix::AxisMove;
using helix::JogCoalescer;

TEST_CASE("JogCoalescer: taps send at once when idle and accumulate while one is in flight",
          "[jog_coalescer]") {
    JogCoalescer c;
    auto send = c.on_tap({1.0, 0.0, 0.0});
    REQUIRE(send.has_value());
    CHECK(send->dx == 1.0);
    CHECK(c.in_flight());
    CHECK(c.predicted_x(0.0) == 1.0); // in-flight counts as uncommitted
    CHECK_FALSE(c.on_tap({1.0, 0.0, 0.0}).has_value());
    CHECK_FALSE(c.on_tap({1.0, -2.0, 0.0}).has_value());
    CHECK_FALSE(c.on_tap({0.0, 0.0, 0.5}).has_value());
    CHECK(c.predicted_x(0.0) == 3.0);

    auto flush = c.on_ack(); // every pending axis in ONE move
    REQUIRE(flush.has_value());
    CHECK(std::get<AxisMove>(*flush).dx == 2.0);
    CHECK(std::get<AxisMove>(*flush).dy == -2.0);
    CHECK(std::get<AxisMove>(*flush).dz == 0.5);
    CHECK(c.in_flight());
    CHECK_FALSE(c.on_ack().has_value());
    CHECK_FALSE(c.in_flight());
    CHECK(c.predicted_x(0.0) == 0.0);

    // An error drops what is pending, and the next tap sends immediately.
    REQUIRE(c.on_tap({1.0, 0.0, 0.0}).has_value());
    c.on_tap({5.0, 0.0, 0.0});
    c.on_error();
    CHECK_FALSE(c.in_flight());
    CHECK(c.predicted_x(0.0) == 0.0);
    CHECK(c.on_tap({1.0, 0.0, 0.0}).has_value());

    c.on_tap({2.0, 0.0, 0.0});
    c.reset();
    CHECK_FALSE(c.in_flight());
    CHECK(c.predicted_x(0.0) == 0.0);

    // 0.1 + 1.0 - 1.0 - 0.1 leaves ~1e-17 in double arithmetic: a reversal still nets to
    // nothing, so no near-null move is flushed.
    REQUIRE(c.on_tap({1.0, 0.0, 0.0}).has_value());
    for (double dx : {0.1, 1.0, -1.0, -0.1})
        c.on_tap({dx, 0.0, 0.0});
    CHECK_FALSE(c.on_ack().has_value());
    CHECK_FALSE(c.in_flight());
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

TEST_CASE("effective_jog_speed_mm_min holds a stored speed to the printer's limits",
          "[jog_coalescer]") {
    struct Row {
        int stored;
        double min, max;
        int effective;
    };
    const Row rows[] = {
        {6000, 0.0, 30000.0, 6000},
        {600, 0.0, 30000.0, 600},
        {42000, 0.0, 30000.0, 30000}, // stored before the configfile reply lowered the ceiling
        {30, 60.0, 30000.0, 60},
    };
    for (const Row& row : rows) {
        CAPTURE(row.stored, row.min, row.max);
        CHECK(helix::effective_jog_speed_mm_min(row.stored, row.min, row.max) == row.effective);
    }
}

TEST_CASE("clamp_target_to_bounds clamps the set axes to the near edge", "[jog_coalescer]") {
    helix::AxisTarget inside;
    inside.x = 100.0;
    inside.z = 15.0;
    const auto kept = helix::clamp_target_to_bounds(inside, 0.0, 200.0, 0.0, 180.0, {{0.0, 20.0}});
    CHECK(kept.x == 100.0);
    CHECK(kept.z == 15.0);
    CHECK_FALSE(kept.y.has_value());

    helix::AxisTarget outside;
    outside.x = 250.0;
    outside.y = -30.0;
    outside.z = 99.0;
    const auto r = helix::clamp_target_to_bounds(outside, 0.0, 200.0, -10.0, 180.0, {{0.0, 20.0}});
    CHECK(r.x == 200.0);
    CHECK(r.y == -10.0);
    CHECK(r.z == 20.0);
    // With no z range there is nothing to clamp z against.
    CHECK(helix::clamp_target_to_bounds(outside, 0.0, 200.0, 0.0, 180.0, std::nullopt).z == 99.0);
}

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

TEST_CASE("z_jog_below_floor refuses only a downward jog that ends below Z 0",
          "[jog_coalescer][z-floor]") {
    struct Row {
        double z, delta;
        bool refused;
    };
    const Row rows[] = {
        {0.0, -10.0, true},
        {0.5, -1.0, true},
        {0.05, -0.1, true},
        {-0.1, -0.01, true}, // left below 0 by Z-offset calibration: no lower
        {1.0, -1.0, false},
        {10.0, -1.0, false},
        {0.3, -0.1 - 0.1 - 0.1, false}, // float residue a hair under the floor is the floor
        {0.0, 10.0, false},
        {-5.0, 0.1, false},
        {-5.0, 0.0, false},
    };
    for (const Row& row : rows) {
        CAPTURE(row.z, row.delta);
        CHECK(helix::z_jog_below_floor(row.z, row.delta) == row.refused);
    }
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

TEST_CASE("pending_tap_dz: a pending target adds nothing, since a tap discards it",
          "[jog_coalescer][z-floor]") {
    JogCoalescer c;
    REQUIRE(c.on_tap({0.0, 0.0, -5.0}).has_value()); // in flight: 10 -> 5
    CHECK_FALSE(c.on_tap({0.0, 0.0, -1.0}).has_value());
    CHECK(c.pending_tap_dz() == -1.0);
    CHECK_FALSE(c.on_target(target(0.0, 0.0, 20.0)).has_value());
    // A tap now lands behind the in-flight move, not behind Z 20.
    CHECK(c.pending_tap_dz() == 0.0);
    CHECK_FALSE(c.on_tap({0.0, 0.0, -10.0}).has_value());
    CHECK(c.pending_tap_dz() == -10.0);
}

TEST_CASE("CommandedZ: an acked move counts until a report shows it", "[jog_coalescer][z-floor]") {
    helix::CommandedZ z;
    CHECK(z.value(1.0) == 1.0);
    z.sent(AxisMove{0.0, 0.0, -1.0}, 1.0);
    CHECK(z.value(1.0) == 0.0);
    z.acked();
    // The report still says 1: Klipper already holds 0.
    CHECK(z.value(1.0) == 0.0);
    z.reported(0.0);
    CHECK(z.value(0.0) == 0.0);
    // Settled: the report is the truth again.
    CHECK(z.value(3.0) == 3.0);
}

TEST_CASE("CommandedZ: a report ahead of the ack is not counted twice",
          "[jog_coalescer][z-floor]") {
    helix::CommandedZ z;
    z.sent(AxisMove{0.0, 0.0, -10.0}, 20.0);
    z.reported(10.0); // the lookahead was full: the position moved before the ack
    z.acked();
    CHECK(z.value(10.0) == 10.0);
    z.sent(AxisMove{0.0, 0.0, -10.0}, 10.0);
    CHECK(z.value(10.0) == 0.0);
}

TEST_CASE("CommandedZ: a report short of the move in flight keeps it counted",
          "[jog_coalescer][z-floor]") {
    helix::CommandedZ z;
    z.sent(AxisMove{0.0, 0.0, -10.0}, 10.0);
    z.reported(10.0); // a status from before the move
    z.reported(10.0 - helix::CommandedZ::kReportMatchMm * 2);
    CHECK(z.value(9.99) == 0.0);
    // Reports truncate to 0.01mm: a hair short is the move landing.
    z.reported(0.004);
    CHECK(z.value(0.004) == 0.004);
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

TEST_CASE("CommandedZ: a move without Z leaves the estimate alone", "[jog_coalescer][z-floor]") {
    helix::CommandedZ z;
    z.sent(AxisMove{3.0, 0.0, 0.0}, 10.0);
    // Z changed elsewhere while the X move is in flight: the report is followed.
    CHECK(z.value(25.0) == 25.0);
    z.reported(25.0);
    CHECK(z.value(25.0) == 25.0);
    z.failed(); // the X move refused: nothing about Z to undo
    CHECK(z.value(25.0) == 25.0);
    helix::AxisTarget xy;
    xy.x = 5.0;
    z.sent(xy, 25.0);
    CHECK(z.value(30.0) == 30.0);
}

TEST_CASE("CommandedZ: a report a full 0.01mm short of the move still lands it",
          "[jog_coalescer][z-floor]") {
    // From a report truncated to 1.00 (really 1.009), -0.5 ends at 0.509, reported 0.50.
    helix::CommandedZ z;
    z.sent(AxisMove{0.0, 0.0, -0.5}, 1.0);
    z.reported(0.5 - 0.0099);
    CHECK(z.value(0.4901) == Catch::Approx(0.4901));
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
