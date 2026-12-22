// SPDX-License-Identifier: GPL-3.0-or-later

// The rotation distance math and the guided flow around it.

#include "rotation_distance_flow.h"

#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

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

bool names(const std::vector<GearMatch>& m, const std::string& name) {
    for (const auto& g : m) {
        if (g.name == name) {
            return true;
        }
    }
    return false;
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

TEST_CASE("rotation distance: each extruder section's drive is read", "[rotation_distance]") {
    const auto drives = drives_from(
        json{{"extruder",
              {{"rotation_distance", 53.494165},
               {"gear_ratio", json::array({json::array({44.0, 10.0}), json::array({37.0, 17.0})})},
               {"max_extrude_only_distance", 101.0}}},
             {"extruder1", {{"rotation_distance", 4.637}, {"gear_ratio", json::array()}}},
             {"extruder2", {{"nozzle_diameter", 0.4}}},
             {"extruder_stepper belt", {{"rotation_distance", 20.0}}}});
    REQUIRE(drives.size() == 2);
    CHECK(drives[0].section == "extruder");
    CHECK(drives[0].gear_text == "44:10, 37:17");
    CHECK(drives[0].gear_ratio == Catch::Approx(9.5765).epsilon(1e-4));
    CHECK(drives[0].max_extrude_mm == Catch::Approx(101.0));
    CHECK(drives[1].section == "extruder1");
    CHECK(drives[1].gear_text.empty());
    CHECK(drives[1].gear_ratio == Catch::Approx(1.0));
    CHECK(drives[1].max_extrude_mm == Catch::Approx(50.0)); // Klipper's default
}

TEST_CASE("rotation distance: the new value is the old times actual over requested",
          "[rotation_distance]") {
    const Drive d = drive_of(22.68, 5.0, "50:10");
    struct Case {
        double left;
        Verdict verdict;
        double value;
    };
    // The mark starts 120 mm out and 100 mm is asked for.
    for (const auto& c :
         {Case{20.0, Verdict::Accurate, 22.68}, Case{20.4, Verdict::Accurate, 22.589},
          Case{23.0, Verdict::Trim, 22.0}, Case{17.0, Verdict::Trim, 23.36},
          Case{31.0, Verdict::GearSuspect, 20.185}}) {
        CAPTURE(c.left);
        const Result r = evaluate(d, 100.0, 120.0, c.left, false);
        CHECK(r.verdict == c.verdict);
        CHECK(r.rotation_distance == Catch::Approx(c.value).margin(0.0006));
    }
    CHECK(evaluate(d, 100.0, 120.0, 118.0, false).verdict == Verdict::NoFeed);
    CHECK(evaluate(d, 100.0, 120.0, 125.0, false).verdict == Verdict::NoFeed);
    // A short length cannot settle a trim, only rule a gear error in or out.
    CHECK(evaluate(d, 20.0, 120.0, 99.0, true).verdict == Verdict::Recheck);
    CHECK(evaluate(d, 20.0, 120.0, 60.0, true).verdict == Verdict::GearSuspect);
}

TEST_CASE("rotation distance: the length leaves the mark in sight", "[rotation_distance]") {
    CHECK(extrude_length_for(120.0, false) == Catch::Approx(100.0));
    CHECK(extrude_length_for(110.0, false) == Catch::Approx(100.0));
    CHECK(extrude_length_for(109.0, false) == Catch::Approx(90.0));
    CHECK(extrude_length_for(90.0, false) == Catch::Approx(80.0));
    CHECK(extrude_length_for(60.0, false) == Catch::Approx(50.0));
    CHECK(extrude_length_for(59.0, false) == Catch::Approx(0.0));
    CHECK(extrude_length_for(120.0, true) == Catch::Approx(20.0));
}

TEST_CASE("rotation distance: a wrong gear ratio names the extruder that fits",
          "[rotation_distance]") {
    SECTION("a missing 50:17 moves a third") {
        const Drive d = drive_of(22.68, 1.0, "");
        const Result r = evaluate(d, 100.0, 120.0, 86.0, false);
        const auto m = gear_matches(d, r);
        REQUIRE(names(m, "Clockwork 1 / BMG"));
        for (const auto& g : m) {
            if (g.name == "Clockwork 1 / BMG") {
                CHECK(g.gear_text == "50:17");
                CHECK(g.rotation_distance == Catch::Approx(22.68).margin(0.01));
            }
        }
    }
    SECTION("50:17 in the config on a 50:10 extruder") {
        const Drive d = drive_of(22.68, 50.0 / 17.0, "50:17");
        const auto m = gear_matches(d, evaluate(d, 100.0, 120.0, 61.2, false));
        CHECK(names(m, "Clockwork 2"));
        CHECK_FALSE(names(m, "Clockwork 1 / BMG"));
    }
    SECTION("a trim never blames the gears") {
        const Drive d = drive_of(22.68, 1.0, "");
        CHECK(gear_matches(d, evaluate(d, 100.0, 120.0, 25.0, false)).empty());
    }
    SECTION("nothing known fits") {
        const Drive d = drive_of(22.68, 1.0, "");
        CHECK(gear_matches(d, evaluate(d, 100.0, 120.0, 60.0, false)).empty());
    }
}

TEST_CASE("rotation distance: only this extruder's console answer is read", "[rotation_distance]") {
    CHECK(parse_live_reply("// Extruder 'extruder' rotation distance set to 22.678951",
                           "extruder") == Catch::Approx(22.678951));
    CHECK_FALSE(
        parse_live_reply("// Extruder 'extruder1' rotation distance set to 22.678951", "extruder"));
    CHECK_FALSE(
        parse_live_reply("// Extruder 'extruder' rotation distance set to -22.6", "extruder"));
    CHECK_FALSE(parse_live_reply("// Unknown command", "extruder"));
}

TEST_CASE("rotation distance flow: extrudes the whole length in stoppable pieces, then cools",
          "[rotation_distance]") {
    Drive d = drive_of(22.68, 5.0, "50:10");
    d.max_extrude_mm = 8.0; // Klipper refuses anything longer
    Run run(d);
    run.to_mark();
    run.flow.set_mark(120.0, run.t);
    Actions a = run.flow.extrude(run.t);
    double total = 0.0;
    while (a.command_id != 0) {
        const auto at = a.gcode.find("G1 E");
        REQUIRE(at != std::string::npos);
        const double mm = std::stod(a.gcode.substr(at + 4));
        CHECK(mm <= 8.0);
        total += mm;
        CHECK_FALSE(a.heater_target_c);
        a = run.flow.command_finished(a.command_id, true, run.t);
    }
    CHECK(total == Catch::Approx(100.0));
    CHECK(run.flow.stage() == Stage::Measure);
    CHECK(a.heater_target_c == 0);
}

TEST_CASE("rotation distance flow: a save makes the next pass start from the saved value",
          "[rotation_distance]") {
    Run run;
    run.measure(120.0, 23.0);
    CHECK(run.flow.save().save_distance == Catch::Approx(22.0));
    SECTION("applied") {
        (void)run.flow.saved(SaveOutcome::Applied);
        CHECK(run.flow.params().drive.rotation_distance == Catch::Approx(22.0));
        CHECK_FALSE(run.flow.must_verify());
    }
    SECTION("only after a restart: the printer still runs the old one") {
        (void)run.flow.saved(SaveOutcome::NextRestart);
        CHECK(run.flow.params().drive.rotation_distance == Catch::Approx(22.68));
    }
    SECTION("failed: the result stays to save again") {
        (void)run.flow.saved(SaveOutcome::Failed);
        CHECK(run.flow.stage() == Stage::Result);
        CHECK(run.flow.save().save_distance);
    }
}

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

TEST_CASE("rotation distance flow: none of the suggested extruders goes back to the result",
          "[rotation_distance]") {
    Run run(drive_of(22.68, 1.0, ""));
    run.measure(120.0, 86.0);
    (void)run.flow.show_gears();
    CHECK(run.flow.save().empty());
    (void)run.flow.no_match();
    CHECK(run.flow.stage() == Stage::Result);
    CHECK(run.flow.matches().empty());
}

TEST_CASE("rotation distance flow: a far-off distance is saved only when a second pass agrees",
          "[rotation_distance]") {
    Run run;
    run.measure(120.0, 60.0);
    REQUIRE(run.flow.result().verdict == Verdict::GearSuspect);
    REQUIRE(run.flow.matches().empty());
    CHECK(run.flow.save().empty());
    const double second_left = GENERATE(61.0, 80.0);
    CAPTURE(second_left);
    (void)run.flow.again(run.t);
    (void)run.flow.temperature(210, 210, run.t);
    (void)run.feed(120.0);
    (void)run.flow.measured(second_left);
    (void)run.flow.no_match();
    CHECK(run.flow.far_off_repeated() == (second_left == 61.0));
    CHECK(run.flow.save().save_distance.has_value() == (second_left == 61.0));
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

TEST_CASE("rotation distance flow: the length shown while extruding stops at the command's end",
          "[rotation_distance]") {
    Run run;
    run.to_mark();
    run.flow.set_mark(120.0, run.t);
    const Actions a = run.flow.extrude(run.t);
    CHECK(run.flow.extruding_mm(run.t + 4s) == Catch::Approx(4.0));
    CHECK(run.flow.extruding_mm(run.t + 30s) == Catch::Approx(10.0));
    (void)run.flow.command_finished(a.command_id, true, run.t + 11s);
    CHECK(run.flow.extruding_mm(run.t + 13s) == Catch::Approx(12.0));
}

TEST_CASE("rotation distance flow: nothing left to measure is a vanished mark",
          "[rotation_distance]") {
    Run run;
    run.measure(120.0, 0.0);
    CHECK(run.flow.result().verdict == Verdict::MarkGone);
}

TEST_CASE("rotation distance flow: a vanished mark makes the next pass short",
          "[rotation_distance]") {
    Run run;
    run.to_mark();
    (void)run.feed(120.0);
    (void)run.flow.mark_gone();
    CHECK(run.flow.save().empty());
    (void)run.flow.again(run.t);
    (void)run.flow.temperature(210, 210, run.t);
    (void)run.feed(120.0);
    CHECK(run.flow.requested_mm() == Catch::Approx(20.0));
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
