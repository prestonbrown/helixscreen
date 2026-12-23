// SPDX-License-Identifier: GPL-3.0-or-later

// The rotation distance math and the guided flow around it.

#include "rotation_distance_flow.h"

#include <string>

#include "../catch_amalgamated.hpp"

using namespace helix::rotation_distance;
using json = nlohmann::json;
using namespace std::chrono_literals;

namespace {

Drive drive_of(double rd, double gear, const char* text) {
    Drive d;
    d.section = "extruder";
    d.rotation_distance = rd;
    d.gear_ratio = gear;
    d.gear_text = text;
    d.max_extrude_mm = 101.0;
    return d;
}

struct Run {
    explicit Run(Drive d = drive_of(22.68, 5.0, "50:10")) : flow(Params{d, "extruder", 210}) {}

    void to_mark() {
        REQUIRE(flow.start(t).heater_target_c == 210);
        (void)flow.temperature(30, 210, t);
        (void)flow.temperature(207, 210, t);
        REQUIRE(flow.stage() == Stage::Mark);
    }
    /// Extrudes for a mark at @p mark mm; the actions of the last chunk's reply.
    Actions feed(double mark) {
        flow.set_mark(mark, t);
        Actions a = flow.extrude(t);
        while (a.command_id != 0) {
            a = flow.command_finished(a.command_id, true, t);
        }
        return a;
    }
    void measure(double mark, double left) {
        to_mark();
        (void)feed(mark);
        REQUIRE(flow.stage() == Stage::Measure);
        (void)flow.measured(left);
        REQUIRE(flow.stage() == Stage::Result);
    }

    Flow flow;
    Flow::TimePoint t{};
};

} // namespace

TEST_CASE("rotation distance flow: a far-off result is not saved before the gears are looked at",
          "[rotation_distance]") {
    Run run(drive_of(22.68, 1.0, ""));
    run.measure(120.0, 86.0);
    CHECK(run.flow.save().empty());
    (void)run.flow.show_gears();
    REQUIRE(run.flow.stage() == Stage::Gear);
    const Actions a = run.flow.save_gear(0);
    REQUIRE(a.save_gear);
    (void)run.flow.saved(SaveOutcome::Applied);
    CHECK(run.flow.must_verify());
    CHECK(run.flow.params().drive.gear_text == a.save_gear->gear_text);

    // The corrected drive measures true on the next pass.
    (void)run.flow.again(run.t);
    (void)run.flow.temperature(30, 210, run.t);
    (void)run.flow.temperature(210, 210, run.t);
    (void)run.feed(120.0);
    (void)run.flow.measured(20.0);
    CHECK(run.flow.result().verdict == Verdict::Accurate);
}

TEST_CASE("rotation distance flow: a wrong first distance is corrected on the result",
          "[rotation_distance]") {
    // 90 typed for a mark at 120: 80 mm goes out and 43 is left.
    Run run;
    run.measure(90.0, 43.0);
    REQUIRE(run.flow.result().verdict == Verdict::GearSuspect);
    run.flow.correct_mark(120.0);
    CHECK(run.flow.result().verdict == Verdict::Trim);
    CHECK(run.flow.result().actual_mm == Catch::Approx(77.0));
    CHECK(run.flow.result().requested_mm == Catch::Approx(80.0));
}

TEST_CASE("rotation distance flow: nothing left to measure is a vanished mark",
          "[rotation_distance]") {
    Run run;
    run.measure(120.0, 0.0);
    CHECK(run.flow.result().verdict == Verdict::MarkGone);
}

TEST_CASE("rotation distance flow: every way out of a hot stage turns the nozzle off",
          "[rotation_distance]") {
    Run run;
    run.to_mark();
    SECTION("stop") {
        CHECK(run.flow.cancel().heater_target_c == 0);
    }
    SECTION("nobody came back") {
        CHECK(run.flow.tick(run.t + kMarkIdleTimeout).heater_target_c == 0);
        CHECK(run.flow.end_reason() == EndReason::Timeout);
    }
    SECTION("another tool") {
        CHECK(run.flow.tool_changed().heater_target_c == 0);
    }
    SECTION("a refused extrusion") {
        run.flow.set_mark(120.0, run.t);
        const Actions a = run.flow.extrude(run.t);
        CHECK(run.flow.command_finished(a.command_id, false, run.t).heater_target_c == 0);
        CHECK(run.flow.end_reason() == EndReason::Refused);
    }
    SECTION("a job or another user's target owns it now") {
        const bool job = GENERATE(true, false);
        const Actions a = job ? run.flow.job_started() : run.flow.temperature(210, 250, run.t);
        CHECK_FALSE(a.heater_target_c);
        CHECK_FALSE(run.flow.holds_heater());
        CHECK(run.flow.stage() == Stage::Ended);
    }
}

TEST_CASE("rotation distance flow: a link lost mid-extrusion ends it and cools on return",
          "[rotation_distance]") {
    Run run;
    run.to_mark();
    run.flow.set_mark(120.0, run.t);
    const Actions sent = run.flow.extrude(run.t);
    if (GENERATE(true, false)) {
        CHECK(run.flow.command_lost(sent.command_id).empty());
    }
    CHECK(run.flow.unreachable().empty());
    CHECK(run.flow.end_reason() == EndReason::Interrupted);
    REQUIRE(run.flow.holds_heater());

    run.flow.reachable(false, run.t);
    // The first reading may be from before the drop.
    CHECK(run.flow.temperature(210, 210, run.t).empty());
    const int target = GENERATE(210, 0);
    const Actions a = run.flow.temperature(200, target, run.t + kReconnectSettle);
    CHECK(a.heater_target_c.has_value() == (target == 210));
    CHECK_FALSE(run.flow.holds_heater());
}

TEST_CASE("rotation distance flow: a link lost while marking is waited out",
          "[rotation_distance]") {
    Run run;
    run.to_mark();
    (void)run.flow.unreachable();
    CHECK(run.flow.tick(run.t + kMarkIdleTimeout).empty());
    run.flow.reachable(false, run.t + kMarkIdleTimeout);
    CHECK(run.flow.tick(run.t + kMarkIdleTimeout + 1min).empty());
    CHECK(run.flow.stage() == Stage::Mark);
}
