// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "first_layer_coach.h"
#include "z_offset_utils.h"

#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix::coach;
using helix::zoffset::save_timing;
using helix::zoffset::SaveRoute;
using helix::zoffset::SaveTiming;

namespace {

struct Rig {
    std::vector<Session::Adjustment> sent;
    Session session{[this](const Session::Adjustment& a) { sent.push_back(a); }};

    /// A strip marker arrives and the printer reports what was asked.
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
    std::vector<int> deltas() const {
        std::vector<int> out;
        for (const auto& a : sent) {
            out.push_back(a.delta_microns);
        }
        return out;
    }
};

} // namespace

TEST_CASE("each starting answer prints its pass highest first, reaching down with the layer",
          "[first_layer_coach]") {
    // 0.2 mm layers, a 0.4 nozzle: Not sure reaches 0.75 layer below the start.
    CHECK(pass_for(Answer::AboutRight, 0.2f).relative_microns ==
          std::vector<int>{50, 25, 0, -25, -50, -75});
    CHECK(pass_for(Answer::TooHigh, 0.2f).relative_microns ==
          std::vector<int>{0, -50, -100, -150, -200, -250});
    CHECK(pass_for(Answer::TooLow, 0.2f).relative_microns ==
          std::vector<int>{250, 200, 150, 100, 50, 0});
    CHECK(pass_for(Answer::NotSure, 0.2f).relative_microns ==
          std::vector<int>{150, 90, 30, -30, -90, -150});
    CHECK(pass_for(Answer::NotSure, 0.2f).step_microns == 60);

    SECTION("0.1 mm layers, a 0.2 nozzle: every pass that goes down reaches less") {
        CHECK(pass_for(Answer::AboutRight, 0.1f).relative_microns ==
              std::vector<int>{50, 25, 0, -25, -50, -75});
        CHECK(pass_for(Answer::NotSure, 0.1f).relative_microns ==
              std::vector<int>{75, 45, 15, -15, -45, -75});
        // Too high keeps its six strips, in smaller steps, to 1.25 layer.
        CHECK(pass_for(Answer::TooHigh, 0.1f).relative_microns ==
              std::vector<int>{0, -25, -50, -75, -100, -125});
        CHECK(pass_for(Answer::TooHigh, 0.1f).step_microns == 25);
        CHECK(pass_for(Answer::TooLow, 0.1f).relative_microns ==
              std::vector<int>{250, 200, 150, 100, 50, 0});
        // A shift down after a pick at the bottom stays within Too high's reach.
        const Refinement down = refine(Pass{50, {0, -50, -100, -150, -200, -250}}, 5, 0.1f);
        REQUIRE(down.kind == NextPass::ShiftDown);
        CHECK(down.pass.relative_microns.back() == -125);
    }
}

TEST_CASE("a pass never goes below the start minus 0.25 mm nor past the Z limits",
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
}

TEST_CASE("refining offers a fine pass, a shift at either end, or nothing", "[first_layer_coach]") {
    const Pass coarse = pass_for(Answer::TooHigh, 0.2f);
    const Refinement fine = refine(coarse, 2, 0.2f);
    CHECK(fine.kind == NextPass::Fine);
    CHECK(fine.pass.relative_microns == pass_for(Answer::AboutRight, 0.2f).relative_microns);

    const Refinement down = refine(coarse, 5, 0.2f);
    CHECK(down.kind == NextPass::ShiftDown);
    CHECK(down.pass.relative_microns == std::vector<int>{50, 0, -50, -100, -150, -200});

    const Refinement up = refine(pass_for(Answer::AboutRight, 0.2f), 0, 0.2f);
    CHECK(up.kind == NextPass::ShiftUp);
    CHECK(up.pass.relative_microns == std::vector<int>{100, 75, 50, 25, 0, -25});

    CHECK(refine(pass_for(Answer::AboutRight, 0.2f), 3, 0.2f).kind == NextPass::None);
}

TEST_CASE("strip markers round-trip through the response stream", "[first_layer_coach]") {
    CHECK(strip_marker_gcode(2, 6) == "RESPOND MSG=helix_coach:strip=2/6");
    const auto strip = parse_marker("echo: helix_coach:strip=2/6");
    REQUIRE(strip);
    CHECK(strip->kind == Marker::Kind::Strip);
    CHECK(strip->strip == 2);
    CHECK(strip->count == 6);
    const auto done = parse_marker("echo: helix_coach:done");
    REQUIRE(done);
    CHECK(done->kind == Marker::Kind::Done);
    CHECK(parse_marker("// helix_coach:strip=1/6"));
    const auto print = parse_marker("echo: helix_coach:print=4/6");
    REQUIRE(print);
    CHECK(print->kind == Marker::Kind::Print);
    CHECK(print->strip == 4);
    // A printer whose [respond] has its own default_prefix.
    const auto custom = parse_marker("printer: helix_coach:strip=3/6");
    REQUIRE(custom);
    CHECK(custom->strip == 3);
    CHECK_FALSE(parse_marker("echo: xhelix_coach:strip=3/6"));

    CHECK_FALSE(parse_marker("echo: helix_coach:strip=7/6"));
    CHECK_FALSE(parse_marker("echo: helix_coach:strip=2"));
    CHECK_FALSE(parse_marker("echo: other:strip=2/6"));
    CHECK_FALSE(parse_marker("// Layer 2/6"));
}

TEST_CASE("the run refuses to start without a known offset", "[first_layer_coach]") {
    Rig rig;
    CHECK_FALSE(rig.session.start(pass_for(Answer::TooHigh, 0.2f), std::nullopt));
    CHECK(rig.session.state() == Session::State::Idle);
    CHECK(start_refusal(std::nullopt, true, true) == Refusal::OffsetUnknown);
    CHECK(start_refusal(-120, false, true) == Refusal::NoRespond);
    CHECK(start_refusal(-120, true, false) == Refusal::NoRoom);
    CHECK(start_refusal(-120, true, true) == Refusal::None);
}

TEST_CASE("each strip marker sends the step to its offset as a relative delta",
          "[first_layer_coach]") {
    Rig rig;
    REQUIRE(rig.session.start(Pass{80, {200, 120, 40, -40, -120, -200}}, -100));
    rig.session.on_print_started();
    CHECK(rig.sent.empty()); // nothing until the first strip
    for (int s = 1; s <= 3; ++s) {
        rig.strip_and_echo(s);
    }
    CHECK(rig.deltas() == std::vector<int>{200, -80, -80});
    CHECK(rig.sent.back().target_microns == -60);
    CHECK(*rig.session.next_change_microns() == -80);

    // Taps faster than the reports still add up from what was asked.
    REQUIRE(rig.session.on_gcode_response("echo: helix_coach:strip=4/6"));
    REQUIRE(rig.session.on_gcode_response("echo: helix_coach:strip=5/6"));
    CHECK(rig.sent.back().target_microns == -220);
    CHECK(rig.sent.back().delta_microns == -80);
}

TEST_CASE("a start macro's offset becomes the run's start", "[first_layer_coach]") {
    Rig rig;
    REQUIRE(rig.session.start(pass_for(Answer::TooHigh, 0.2f), 0));
    rig.session.on_print_started();
    rig.session.on_offset_reported(-150); // PRINT_START applied a material offset
    CHECK(rig.session.start_microns() == -150);
    rig.strip_and_echo(1);
    rig.strip_and_echo(2);
    CHECK(rig.sent.back().target_microns == -200);
    rig.session.abandon();
    CHECK(rig.sent.back().target_microns == -150);
}

TEST_CASE("backing up one step stops the descent at the previous strip's offset",
          "[first_layer_coach]") {
    Rig rig;
    REQUIRE(rig.session.start(pass_for(Answer::TooHigh, 0.2f), 0));
    rig.session.on_print_started();
    for (int s = 1; s <= 4; ++s) {
        rig.strip_and_echo(s);
    }
    REQUIRE(rig.session.asked_microns() == -150);
    REQUIRE(rig.session.back_up_one_step());
    CHECK(rig.sent.back().delta_microns == 50);
    CHECK(rig.session.mode() == Session::Mode::Manual);
    rig.session.on_offset_reported(-100);

    // The rest of the strips print at that height.
    const size_t n = rig.sent.size();
    rig.strip_and_echo(5);
    rig.strip_and_echo(6);
    CHECK(rig.sent.size() == n);
    CHECK_FALSE(rig.session.next_change_microns());

    rig.session.on_gcode_response("echo: helix_coach:done");
    rig.session.on_print_ended();
    REQUIRE(rig.session.state() == Session::State::Picking);
    const auto strips = rig.session.strips();
    CHECK(strips[3].backed_off);
    CHECK_FALSE(strips[3].candidate);
    CHECK(*strips[3].printed_microns == -150);
    CHECK(*strips[4].printed_microns == -100);
    // The strips after the back-off printed where the descent stopped.
    CHECK(strips[4].held);
    CHECK(strips[5].held);
    CHECK_FALSE(strips[2].held);
    REQUIRE(rig.session.lowest_candidate());
    CHECK(*rig.session.lowest_candidate() == 2);

    CHECK_FALSE(rig.session.pick_strip(3));
    REQUIRE(rig.session.pick_strip(1));
    CHECK(*rig.session.result_microns() == -50);
    CHECK(rig.sent.back().target_microns == -50);
}

TEST_CASE("back to start height returns to the start and never lowers the nozzle",
          "[first_layer_coach]") {
    Rig rig;
    REQUIRE(rig.session.start(pass_for(Answer::TooHigh, 0.2f), 0));
    rig.session.on_print_started();
    for (int s = 1; s <= 3; ++s) {
        rig.strip_and_echo(s);
    }
    REQUIRE(rig.session.back_to_start());
    CHECK(rig.sent.back().target_microns == 0);
    CHECK(rig.sent.back().delta_microns == 100);

    SECTION("a pass from above holds where it is instead of dropping to the start") {
        Rig above;
        REQUIRE(above.session.start(pass_for(Answer::TooLow, 0.2f), 0));
        above.session.on_print_started();
        above.strip_and_echo(1);
        above.strip_and_echo(2);
        const size_t n = above.sent.size();
        REQUIRE(above.session.back_to_start());
        CHECK(above.sent.size() == n);
        CHECK(above.session.asked_microns() == 200);
        above.strip_and_echo(3);
        CHECK(above.sent.size() == n);
    }
}

TEST_CASE("abandoning restores the start offset; back-offs outside the print do nothing",
          "[first_layer_coach]") {
    Rig rig;
    REQUIRE(rig.session.start(pass_for(Answer::AboutRight, 0.2f), 80));
    CHECK_FALSE(rig.session.back_up_one_step());
    rig.session.on_print_started();
    rig.strip_and_echo(1);
    rig.strip_and_echo(2);
    rig.session.abandon();
    CHECK(rig.session.state() == Session::State::Idle);
    CHECK(rig.sent.back().target_microns == 80);
    CHECK(rig.sent.back().delta_microns == -25);
    CHECK_FALSE(rig.session.back_to_start());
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

    SECTION("a bed too small for strips worth judging refuses") {
        PrintParams tiny;
        tiny.area = {0.0f, 60.0f, 0.0f, 60.0f};
        CHECK_FALSE(fit_strips(tiny));
    }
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

TEST_CASE("a machine-wide save waits for the test print to end", "[first_layer_coach]") {
    CHECK(save_timing(SaveRoute::MachineWide, true) == SaveTiming::AfterPrint);
    CHECK(save_timing(SaveRoute::MachineWide, false) == SaveTiming::Now);
    CHECK(save_timing(SaveRoute::Refused, false) == SaveTiming::AfterPrint);
    CHECK(save_timing(SaveRoute::PerMaterial, true) == SaveTiming::Now);
    CHECK(save_timing(SaveRoute::None, false) == SaveTiming::Nothing);
}

TEST_CASE("the file's own restore after the done marker is the printer's offset, not a strip's",
          "[first_layer_coach]") {
    Rig rig;
    REQUIRE(rig.session.start(pass_for(Answer::TooHigh, 0.2f), 0));
    rig.session.on_print_started();
    for (int s = 1; s <= 5; ++s) {
        rig.strip_and_echo(s);
    }
    rig.session.on_gcode_response("echo: helix_coach:strip=6/6"); // its report still on the way
    REQUIRE(rig.sent.back().target_microns == -250);
    rig.session.on_gcode_response("echo: helix_coach:done");
    rig.session.on_offset_reported(0); // SET_GCODE_OFFSET Z=0 in the file
    CHECK(rig.session.asked_microns() == 0);
    rig.session.on_print_ended();
    REQUIRE(rig.session.state() == Session::State::Picking);
    CHECK(*rig.session.strips()[4].printed_microns == -200);
    const size_t n = rig.sent.size();
    rig.session.restore_start(); // already there
    CHECK(rig.sent.size() == n);
    REQUIRE(rig.session.pick_strip(1));
    CHECK(rig.sent.back().delta_microns == -50);
}

TEST_CASE("after the print the start offset goes back until a strip is picked",
          "[first_layer_coach]") {
    Rig rig;
    REQUIRE(rig.session.start(pass_for(Answer::TooHigh, 0.2f), 0));
    rig.session.on_print_started();
    for (int s = 1; s <= 3; ++s) {
        rig.strip_and_echo(s);
    }
    rig.session.restore_start(); // still printing: nothing
    CHECK(rig.sent.back().target_microns == -100);
    rig.session.on_print_ended();
    REQUIRE(rig.session.state() == Session::State::Picking);
    rig.session.restore_start();
    CHECK(rig.sent.back().target_microns == 0);
    CHECK(rig.sent.back().delta_microns == 100);
    REQUIRE(rig.session.pick_strip(1));
    CHECK(rig.sent.back().delta_microns == -50);
}

TEST_CASE("after a back-off the next pass never goes back down through the rejected heights",
          "[first_layer_coach]") {
    Rig rig;
    const Pass coarse = pass_for(Answer::TooHigh, 0.2f);
    REQUIRE(rig.session.start(coarse, 0));
    rig.session.on_print_started();
    for (int s = 1; s <= 4; ++s) {
        rig.strip_and_echo(s);
    }
    REQUIRE(rig.session.back_up_one_step()); // -150 was too low; -100 holds
    rig.session.on_offset_reported(-100);
    rig.strip_and_echo(5);
    rig.strip_and_echo(6);
    rig.session.on_print_ended();

    // The last strip, held at -100: a pick at the end of the pass, but no shift down.
    REQUIRE(rig.session.pick_strip(5));
    REQUIRE(rig.session.refine_floor_microns());
    CHECK(*rig.session.refine_floor_microns() == -50);
    const Refinement next = refine(coarse, 5, 0.2f, rig.session.refine_floor_microns());
    CHECK(next.kind == NextPass::Fine);
    CHECK(next.pass.relative_microns == std::vector<int>{50, 25, 0, -25});

    // Without the back-off the same pick would shift down.
    CHECK(refine(coarse, 5, 0.2f).kind == NextPass::ShiftDown);
}

TEST_CASE("a back-off between a strip's marker and its start counts against the strip printing",
          "[first_layer_coach]") {
    Rig rig;
    REQUIRE(rig.session.start(pass_for(Answer::TooHigh, 0.2f), 0));
    rig.session.on_print_started();
    rig.strip_and_echo(1);
    rig.strip_and_echo(2); // strip 2 prints at -0.050
    // Strip 3's offset goes out as strip 2 finishes; strip 3 has not started.
    REQUIRE(rig.session.on_gcode_response(rig.marker("strip", 3)));
    rig.session.on_offset_reported(-100);
    REQUIRE(rig.session.printing_strip() == 2);

    // The user reacts to strip 2: back to strip 1's height.
    REQUIRE(rig.session.back_up_one_step());
    CHECK(rig.sent.back().target_microns == 0);
    REQUIRE(rig.session.backed_off_strip());
    CHECK(*rig.session.backed_off_strip() == 1);

    REQUIRE(rig.session.on_gcode_response(rig.marker("print", 3)));
    CHECK(rig.session.printing_strip() == 3);
}

TEST_CASE("the file's restore reported ahead of the done marker is not the last strip's offset",
          "[first_layer_coach]") {
    Rig rig;
    REQUIRE(rig.session.start(pass_for(Answer::TooHigh, 0.2f), 0));
    rig.session.on_print_started();
    rig.session.on_offset_reported(-150); // the start macro's material offset
    REQUIRE(rig.session.start_microns() == -150);
    for (int s = 1; s <= 6; ++s) {
        rig.strip_and_echo(s);
    }
    REQUIRE(rig.session.asked_microns() == -400);
    // SET_GCODE_OFFSET Z=0 (the pre-print offset) reported before the done echo.
    rig.session.on_offset_reported(0);
    rig.session.on_gcode_response("echo: helix_coach:done");
    rig.session.on_print_ended();
    REQUIRE(rig.session.state() == Session::State::Picking);
    CHECK(*rig.session.strips()[5].printed_microns == -400);
}
