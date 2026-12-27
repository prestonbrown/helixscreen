// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "first_layer_coach.h"

#include <optional>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix::coach;

namespace {

struct Rig {
    std::vector<Session::Adjustment> sent;
    Session session{[this](const Session::Adjustment& a) { sent.push_back(a); }};

    /// Start @p pass at @p start microns, print it, and run strips 1 to @p strips.
    void run(int strips, const Pass& pass = pass_for(Answer::TooHigh, 0.2f), int start = 0) {
        REQUIRE(session.start(pass, start));
        session.on_print_started();
        run_strips(1, strips);
    }
    void run_strips(int first, int last) {
        for (int s = first; s <= last; ++s) {
            strip_and_echo(s);
        }
    }
    /// A strip marker, the printer's report of its offset, and the strip
    /// starting to extrude.
    void strip_and_echo(int strip) {
        REQUIRE(session.on_gcode_response(marker("strip", strip)));
        session.on_offset_reported(session.asked_microns());
        REQUIRE(session.on_gcode_response(marker("print", strip)));
    }
    std::string marker(const char* kind, int strip) const {
        return std::string("echo: helix_coach:") + kind + "=" + std::to_string(strip) + "/" +
               std::to_string(session.pass().relative_microns.size());
    }
    void tap(int delta, int times = 1) {
        for (int i = 0; i < times; ++i) {
            REQUIRE(session.nudge(delta));
        }
    }
};

} // namespace

TEST_CASE("each starting answer prints its pass highest first, reaching down with the layer",
          "[first_layer_coach]") {
    // A 0.4 nozzle at 0.2 mm layers, a 0.2 nozzle at 0.1 mm: every pass that goes down then
    // reaches less, and Too high keeps its six strips in smaller steps, to 1.25 layer.
    const struct {
        Answer answer;
        float layer;
        int step; // 0: not pinned
        std::vector<int> strips;
    } rows[] = {
        {Answer::AboutRight, 0.2f, 0, {50, 25, 0, -25, -50, -75}},
        {Answer::TooHigh, 0.2f, 0, {0, -50, -100, -150, -200, -250}},
        {Answer::TooLow, 0.2f, 0, {250, 200, 150, 100, 50, 0}},
        {Answer::NotSure, 0.2f, 60, {150, 90, 30, -30, -90, -150}},
        {Answer::AboutRight, 0.1f, 0, {50, 25, 0, -25, -50, -75}},
        {Answer::NotSure, 0.1f, 0, {75, 45, 15, -15, -45, -75}},
        {Answer::TooHigh, 0.1f, 25, {0, -25, -50, -75, -100, -125}},
        {Answer::TooLow, 0.1f, 0, {250, 200, 150, 100, 50, 0}},
    };
    for (const auto& row : rows) {
        CAPTURE(static_cast<int>(row.answer), row.layer);
        const Pass pass = pass_for(row.answer, row.layer);
        CHECK(pass.relative_microns == row.strips);
        if (row.step) {
            CHECK(pass.step_microns == row.step);
        }
    }
    // A shift down after a pick at the bottom stays within Too high's reach.
    const Refinement down = refine(Pass{50, {0, -50, -100, -150, -200, -250}}, 5, 0.1f);
    REQUIRE(down.kind == NextPass::ShiftDown);
    CHECK(down.pass.relative_microns.back() == -125);
}

TEST_CASE("a run keeps to 0.25 mm under the start and the Z limits, and needs a known offset",
          "[first_layer_coach]") {
    // The Z axis lets the offset go no lower than -0.10: the bottom strips
    // collapse onto that floor and print once.
    const Pass low =
        clamp_pass(pass_for(Answer::TooHigh, 0.2f), 0, OffsetLimits{-100, std::nullopt});
    CHECK(low.relative_microns == std::vector<int>{0, -50, -100});

    // A wider pass than the drop limit allows stops at start - 0.25.
    Pass wide{100, {100, 0, -100, -200, -300, -400}};
    CHECK(clamp_pass(wide, 500, {}).relative_microns == std::vector<int>{100, 0, -100, -200, -250});

    // The ceiling caps the strips from above.
    CHECK(clamp_pass(pass_for(Answer::TooLow, 0.2f), 0, OffsetLimits{std::nullopt, 120})
              .relative_microns == std::vector<int>{120, 100, 50, 0});

    // Limits that leave no room give no strips.
    CHECK(clamp_pass(pass_for(Answer::TooLow, 0.2f), 0, OffsetLimits{300, 100})
              .relative_microns.empty());

    CHECK_FALSE(Rig{}.session.start(pass_for(Answer::TooHigh, 0.2f), std::nullopt));
    CHECK(start_refusal(std::nullopt, true, true) == Refusal::OffsetUnknown);
    CHECK(start_refusal(-120, false, true) == Refusal::NoRespond);
    CHECK(start_refusal(-120, true, false) == Refusal::NoRoom);
    CHECK(start_refusal(-120, true, true) == Refusal::None);
}

TEST_CASE("each strip marker sends a relative delta, and the print marker says which strip prints",
          "[first_layer_coach]") {
    Rig rig;
    REQUIRE(rig.session.start(Pass{80, {200, 120, 40, -40, -120, -200}}, -100));
    rig.session.on_print_started();
    CHECK(rig.sent.empty()); // nothing until the first strip
    rig.run_strips(1, 3);
    REQUIRE(rig.sent.size() == 3);
    CHECK(rig.sent[0].delta_microns == 200);
    CHECK(rig.sent[1].delta_microns == -80);
    CHECK(rig.sent.back().target_microns == -60);
    CHECK(*rig.session.next_change_microns() == -80);

    // Taps faster than the reports still add up from what was asked.
    REQUIRE(rig.session.on_gcode_response("echo: helix_coach:strip=4/6"));
    REQUIRE(rig.session.on_gcode_response("echo: helix_coach:strip=5/6"));
    CHECK(rig.sent.back().target_microns == -220);
    CHECK(rig.sent.back().delta_microns == -80);

    // Between strip 6's marker and its start, strip 5 is still the one printing.
    rig.strip_and_echo(5);
    REQUIRE(rig.session.on_gcode_response(rig.marker("strip", 6)));
    REQUIRE(rig.session.back_up_one_step());
    CHECK(rig.session.backed_off_strip() == 4);
    CHECK(rig.sent.back().target_microns == -140);
}

TEST_CASE("the start offset goes back: on request and when abandoned", "[first_layer_coach]") {
    Rig above;
    above.run(2, pass_for(Answer::TooLow, 0.2f));
    const size_t n = above.sent.size();
    REQUIRE(above.session.back_to_start());
    CHECK(above.sent.size() == n);
    CHECK(above.session.asked_microns() == 200);
    above.strip_and_echo(3);
    CHECK(above.sent.size() == n);

    // Abandoning restores it; the back-offs do nothing outside the print.
    Rig left;
    REQUIRE(left.session.start(pass_for(Answer::AboutRight, 0.2f), 80));
    CHECK_FALSE(left.session.back_up_one_step());
    left.session.on_print_started();
    left.run_strips(1, 2);
    left.session.restore_start(); // still printing: nothing
    CHECK(left.sent.back().target_microns == 105);
    left.session.abandon();
    CHECK(left.session.state() == Session::State::Idle);
    CHECK(left.sent.back().target_microns == 80);
    CHECK(left.sent.back().delta_microns == -25);
    CHECK_FALSE(left.session.back_to_start());
}

TEST_CASE("the strips fit the time budget inside the printable area", "[first_layer_coach]") {
    PrintParams p;
    p.area = {0.0f, 350.0f, 0.0f, 350.0f};
    const auto layout = fit_strips(p);
    REQUIRE(layout);
    REQUIRE(layout->strips.size() == 6);
    const int est = estimate_print_seconds(p, *layout);
    CHECK(est <= kBudgetSeconds);
    CHECK(est >= 10 * 60);
    // Strip 0 at the back, the last nearest the user; centred on the bed.
    CHECK(layout->strips[0].y_min > layout->strips[5].y_max);
    CHECK((layout->strips[0].x_min + layout->strips[0].x_max) / 2.0f == Catch::Approx(175.0f));
    CHECK(layout->strips[5].y_min > 175.0f - 350.0f / 3.0f);

    PrintParams tiny; // too small for strips worth judging
    tiny.area = {0.0f, 60.0f, 0.0f, 60.0f};
    CHECK_FALSE(fit_strips(tiny));
}

TEST_CASE("the coach print marks every strip and sets no strip's offset", "[first_layer_coach]") {
    PrintParams p;
    p.macros.start = "PRINT_START";
    p.macros.end = "PRINT_END";
    p.restore_offset_microns = -120;
    const auto layout = fit_strips(p);
    REQUIRE(layout);
    const std::string g = generate_gcode(p, *layout);
    // The only offset in the file is the start put back after the last strip.
    const size_t restore = g.find("SET_GCODE_OFFSET");
    REQUIRE(restore != std::string::npos);
    CHECK(g.compare(restore, 26, "SET_GCODE_OFFSET Z=-0.120\n") == 0);
    CHECK(restore > g.find(done_marker_gcode()));
    CHECK(restore < g.find("PRINT_END"));
    CHECK(g.find("SET_GCODE_OFFSET", restore + 1) == std::string::npos);
    CHECK(g.find("PRINT_START") < g.find(strip_marker_gcode(1, 6)));
    size_t at = 0;
    for (int s = 1; s <= 6; ++s) {
        const size_t marker = g.find(strip_marker_gcode(s, 6), at);
        REQUIRE(marker != std::string::npos);
        // The echo comes once the strip before has finished, not read ahead of it.
        CHECK(g.compare(marker - 5, 5, "M400\n") == 0);
        // And the strip's own start is announced after the settle, as it extrudes.
        const size_t start = g.find(print_marker_gcode(s, 6), marker);
        REQUIRE(start != std::string::npos);
        CHECK(start > g.find("G4 P", marker));
        CHECK(g.compare(start - 5, 5, "M400\n") == 0);
        CHECK(start < g.find(" E", g.find("G1 Z0.200", marker)));
        // The settle window sits between the marker and the strip's first extrusion.
        const size_t settle = g.find("M400", marker);
        CHECK(settle < g.find(" E", g.find("G1 Z0.200", marker)));
        at = marker;
    }
    CHECK(g.find(done_marker_gcode()) > at);
    CHECK(g.find("PRINT_END") > g.find(done_marker_gcode()));
    CHECK(helix::tuning::is_tuner_print(upload_filename()));
}

TEST_CASE("the file's own restore is the printer's offset, never a strip's",
          "[first_layer_coach]") {
    // Reported after the done marker, with strip 6's own report still on the way.
    Rig rig;
    rig.run(5);
    rig.session.on_gcode_response("echo: helix_coach:strip=6/6");
    REQUIRE(rig.sent.back().target_microns == -250);
    rig.session.on_gcode_response("echo: helix_coach:done");
    rig.session.on_offset_reported(0); // SET_GCODE_OFFSET Z=0 in the file
    CHECK(rig.session.asked_microns() == 0);
    rig.session.on_print_ended();
    REQUIRE(rig.session.state() == Session::State::Picking);
    CHECK(*rig.session.strips()[4].printed_microns == -200);
    rig.session.restore_start();               // already there
    CHECK(rig.sent.back().delta_microns == 0); // the caller compares with what is shown
    REQUIRE(rig.session.pick_strip(1));
    CHECK(rig.sent.back().delta_microns == -50);

    // Reported ahead of the done marker.
    Rig early;
    early.run(0);
    early.session.on_offset_reported(-150); // the start macro's material offset
    REQUIRE(early.session.start_microns() == -150);
    early.run_strips(1, 6);
    REQUIRE(early.session.asked_microns() == -400);
    early.session.on_offset_reported(0);
    early.session.on_gcode_response("echo: helix_coach:done");
    early.session.on_print_ended();
    REQUIRE(early.session.state() == Session::State::Picking);
    CHECK(*early.session.strips()[5].printed_microns == -400);

    // A late report of a tap that passed through the start offset is not the restore, also
    // where a start macro moved the start away from what the file puts back.
    Rig taps;
    taps.run(0, pass_for(Answer::TooLow, 0.2f));
    taps.session.on_offset_reported(50);
    taps.run_strips(1, 6);
    taps.tap(kNudgeMicrons);
    taps.tap(-kNudgeMicrons, 2);
    taps.session.on_offset_reported(50); // the second tap, after the third was sent
    CHECK(taps.session.can_nudge(-kNudgeMicrons));
    taps.session.on_offset_reported(40);
    // A nudge alone is no too-low witness.
    taps.session.on_print_ended();
    REQUIRE(taps.session.pick_strip(5));
    CHECK(taps.session.result_microns() == 40);
    CHECK_FALSE(taps.session.backed_off_strip());
    CHECK_FALSE(taps.session.refine_floor_microns());

    // A report settles its own tap, not the later ones of the same offset.
    Rig floor;
    floor.run(1, Pass{25, {-240}});
    floor.tap(-kNudgeMicrons);
    floor.tap(kNudgeMicrons);
    floor.tap(-kNudgeMicrons);
    floor.session.on_offset_reported(-250);
    floor.session.on_offset_reported(-240);
    CHECK(floor.session.asked_microns() == -250);
    CHECK_FALSE(floor.session.can_nudge(-kNudgeMicrons));
}

TEST_CASE("refining offers a fine pass or a shift, never back down past a back-off",
          "[first_layer_coach]") {
    const Pass coarse = pass_for(Answer::TooHigh, 0.2f);
    const Pass fine = pass_for(Answer::AboutRight, 0.2f);
    const auto offers = [](const Pass& from, int chosen, NextPass kind, std::vector<int> strips) {
        CHECK(refine(from, chosen, 0.2f).kind == kind);
        CHECK(refine(from, chosen, 0.2f).pass.relative_microns == strips);
    };
    offers(coarse, 2, NextPass::Fine, fine.relative_microns);
    offers(coarse, 5, NextPass::ShiftDown, {50, 0, -50, -100, -150, -200});
    offers(fine, 0, NextPass::ShiftUp, {100, 75, 50, 25, 0, -25});
    offers(fine, 3, NextPass::None, {});

    Rig rig;
    rig.run(4, coarse);
    REQUIRE(rig.session.back_up_one_step()); // -150 was too low; -100 holds
    rig.session.on_offset_reported(-100);
    rig.strip_and_echo(5);
    rig.tap(-kNudgeMicrons, 3);
    rig.session.on_offset_reported(-130);
    REQUIRE(rig.session.back_up_one_step()); // too low again, higher than the first
    rig.session.on_offset_reported(-80);
    rig.strip_and_echo(6);
    rig.session.on_print_ended();

    // The last strip, held at -100: a pick at the end of the pass, but no shift down.
    REQUIRE(rig.session.pick_strip(5));
    REQUIRE(rig.session.refine_floor_microns());
    CHECK(*rig.session.refine_floor_microns() == -50);
    CHECK(rig.session.refinement().kind == NextPass::Fine);
    CHECK(rig.session.refinement().pass.relative_microns == std::vector<int>{50, 25, 0, -25});

    // Nudges alone stop the descent too: no shift down to what they raised away from.
    Rig raised;
    raised.run(4, coarse);
    raised.tap(kNudgeMicrons, 3);
    raised.run_strips(5, 6);
    raised.session.on_print_ended();
    REQUIRE(raised.session.pick_strip(5));
    CHECK(raised.session.refinement().kind == NextPass::Fine);
}

TEST_CASE("a hand nudge takes over the descent and the strip stays pickable",
          "[first_layer_coach]") {
    Rig rig;
    rig.run(0);
    CHECK_FALSE(rig.session.nudge(kNudgeMicrons)); // no strip is printing yet
    rig.run_strips(1, 3);
    rig.tap(kNudgeMicrons, 2); // ahead of any report: they add up
    rig.session.on_offset_reported(-80);
    CHECK_FALSE(rig.session.next_change_microns());

    // Between strip 4's marker and its start a nudge moves strip 4, not strip 3.
    REQUIRE(rig.session.on_gcode_response(rig.marker("strip", 4)));
    CHECK(rig.sent.back().target_microns == -80); // the marker sent nothing
    REQUIRE(rig.session.nudge(-kNudgeMicrons));
    rig.session.on_offset_reported(-90);
    REQUIRE(rig.session.on_gcode_response(rig.marker("print", 4)));
    rig.strip_and_echo(5);
    REQUIRE(rig.session.on_gcode_response(rig.marker("strip", 6)));
    REQUIRE(rig.session.nudge(kNudgeMicrons));
    REQUIRE(rig.session.back_up_one_step());
    CHECK(rig.sent.back().target_microns == -30); // from what is set: never lower
    rig.session.on_offset_reported(-30);
    REQUIRE(rig.session.nudge(-kNudgeMicrons)); // down again, by the small step only
    rig.session.on_offset_reported(-40);
    REQUIRE(rig.session.on_gcode_response(rig.marker("print", 6)));
    rig.session.on_print_ended();

    const auto strips = rig.session.strips();
    CHECK(*strips[2].printed_microns == -80);
    CHECK(strips[2].candidate);
    CHECK_FALSE(strips[2].held);
    CHECK(strips[3].held);
    CHECK(strips[4].backed_off);
    CHECK_FALSE(strips[4].candidate);
    CHECK(*strips[4].printed_microns == -90);
    CHECK(*strips[5].printed_microns == -40);
    CHECK(rig.session.lowest_candidate() == 3);
}

TEST_CASE("nudging stops at the drop limit and the Z limits and sends nothing there",
          "[first_layer_coach]") {
    const struct {
        float layer;
        OffsetLimits limits;
        int step;
        int end;
    } rows[] = {
        {0.2f, {}, -kNudgeMicrons, -250},
        {0.1f, {}, -kNudgeMicrons, -125},
        {0.2f, {-135, std::nullopt}, -kNudgeMicrons, -135},
        {0.2f, {std::nullopt, 35}, kNudgeMicrons, 35},
    };
    for (const auto& row : rows) {
        CAPTURE(row.layer, row.step, row.end);
        Rig rig;
        REQUIRE(rig.session.start(Pass{25, {0, -25}}, 0, row.limits, row.layer));
        rig.session.on_print_started();
        rig.strip_and_echo(1);
        for (int tap = 0; tap < 40 && rig.session.nudge(row.step); ++tap) {
        }
        CHECK(rig.session.asked_microns() == row.end);
        CHECK_FALSE(rig.session.can_nudge(row.step));
        const size_t n = rig.sent.size();
        CHECK_FALSE(rig.session.nudge(row.step));
        CHECK(rig.sent.size() == n);
        CHECK(rig.session.can_nudge(-row.step));
    }
}
