// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#if HELIX_ENABLE_SCREENSAVER

#include "../test_helpers/sample_checks.h"
#include "../test_helpers/screensaver_sim_kit.h"
#include "screensaver_pipes_sim.h"
#include "screensaver_pixel_writer.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdlib>
#include <random>
#include <set>
#include <tuple>
#include <utility>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix::ui;
using helix::test::diff_against;
using helix::test::frame_fnv1a;
using helix::test::lit_pixels;
using helix::test::TestFrame;

namespace {

/// The reading of a frame with no print.
const ClockReading kNoPrint{};

PipePiece piece(PipePieceKind kind, PipeVec3 at, PipeDir dir = PipeDir::POS_X,
                PipeDir from = PipeDir::POS_X, float length = 0.0f, uint8_t material = 0) {
    PipePiece p;
    p.kind = kind;
    p.at = at;
    p.dir = dir;
    p.from = from;
    p.length = length;
    p.material = material;
    return p;
}

} // namespace

// Grid and growth rules

TEST_CASE("a grid measures empty runs, counts what is taken and finds its last empty node",
          "[screensaver][pipes_sim]") {
    PipesGrid grid;
    grid.reset({15, 9, 15});
    CHECK(grid.empty_run({7, 4, 7}, PipeDir::POS_X, 5) == 5);
    grid.take({9, 4, 7});
    CHECK(grid.empty_run({7, 4, 7}, PipeDir::POS_X, 2) == 1);
    CHECK(grid.empty_run({7, 0, 7}, PipeDir::NEG_Y, 2) == 0);
    CHECK(grid.empty_run({7, 7, 7}, PipeDir::POS_Y, 5) == 1);

    grid.reset({3, 2, 2});
    CHECK(grid.empty_count() == 12);
    const PipeNode last{1, 1, 0};
    for (int i = 0; i < 12; i++) {
        const PipeNode node{i % 3, i / 3 % 2, i / 6};
        if (!(node == last)) {
            grid.take(node);
        }
    }
    CHECK(grid.empty_count() == 1);
    // Taking a taken node again counts nothing.
    grid.take({0, 0, 0});
    CHECK(grid.empty_count() == 1);
    for (uint32_t seed = 1; seed <= 20; seed++) {
        std::minstd_rand rng(seed);
        PipeNode found;
        REQUIRE(grid.random_empty(rng, found));
        CHECK(found == last);
    }
    grid.take(last);
    std::minstd_rand rng(1);
    PipeNode found;
    CHECK_FALSE(grid.random_empty(rng, found));
    CHECK(grid.empty_count() == 0);
    CHECK_FALSE(grid.in_bounds({-1, 0, 0}));
    CHECK_FALSE(grid.in_bounds({3, 0, 0}));
    CHECK(grid.in_bounds({2, 1, 1}));
    CHECK_FALSE(grid.empty({3, 0, 0}));
    CHECK_FALSE(grid.empty({0, -1, 0}));
}

// One screen of pipes

TEST_CASE("a screen starts exactly 5 pipes before it finishes", "[screensaver][pipes_sim]") {
    for (uint32_t seed = 1; seed <= 40; seed++) {
        std::minstd_rand rng(seed);
        PipesScreen screen;
        std::vector<PipePiece> out;
        screen.begin({15, 9, 15}, rng, out);
        int steps = 0;
        while (screen.step(rng, out) && steps < 20000) {
            steps++;
        }
        REQUIRE(steps < 20000);
        CHECK(screen.finished());
        CHECK(screen.pipes_started() == kPipesPerScreen);
        CHECK(screen.grid().empty_count() > 0);
    }
}

TEST_CASE("a grid that runs out of nodes ends the screen", "[screensaver][pipes_sim]") {
    for (uint32_t seed = 1; seed <= 20; seed++) {
        std::minstd_rand rng(seed);
        PipesScreen screen;
        std::vector<PipePiece> out;
        // Two nodes: the first pipe takes both, the rest find nothing.
        screen.begin({2, 1, 1}, rng, out);
        CHECK(screen.pipes_started() == 1);
        CHECK(screen.grid().empty_count() == 0);
        CHECK(screen.step(rng, out));
        CHECK_FALSE(screen.step(rng, out));
        CHECK(screen.pipes_started() == 1);

        // One node: a teapot, then nothing.
        out.clear();
        screen.begin({1, 1, 1}, rng, out);
        REQUIRE(out.size() == 1);
        CHECK(out[0].kind == PipePieceKind::TEAPOT);
        CHECK_FALSE(screen.step(rng, out));
        CHECK(screen.pipes_started() == 1);
    }
}

TEST_CASE("a screen that fills the grid never grows a teapot", "[screensaver][pipes_sim]") {
    PipesScreen screen;
    std::vector<PipePiece> out;
    size_t pieces = 0;
    helix::test::SampleChecks samples;
    for (uint32_t seed = 1; seed <= 2000; seed++) {
        std::minstd_rand rng(seed);
        out.clear();
        screen.begin({3, 3, 3}, rng, out);
        screen.fill_grid();
        while (screen.step(rng, out)) {
        }
        pieces += out.size();
        for (const PipePiece& p : out) {
            SAMPLE_REQUIRE(samples, p.kind != PipePieceKind::TEAPOT, seed);
        }
    }
    samples.done(pieces);
    CHECK(pieces > 20000);
    REQUIRE(screen.fills_grid());
    screen.release();
    CHECK_FALSE(screen.fills_grid());
}

// Meshes

// Renderer

namespace {

bool lit(Rgb c) {
    return c.r != 0 || c.g != 0 || c.b != 0;
}

PipePiece ball_at(PipeVec3 at, uint8_t material) {
    return piece(PipePieceKind::BALL, at, PipeDir::POS_X, PipeDir::POS_X, 0.0f, material);
}

PipePiece cylinder_at(PipeVec3 at, PipeDir dir, float length, uint8_t material) {
    return piece(PipePieceKind::CYLINDER, at, dir, PipeDir::POS_X, length, material);
}

/// Random pieces inside a 15 x 9 x 15 grid: every kind, any heading, any material.
std::vector<PipePiece> random_pieces(uint32_t seed, size_t count) {
    std::minstd_rand rng(seed);
    const PipeGridDims dims{15, 9, 15};
    std::vector<PipePiece> out;
    for (size_t i = 0; i < count; i++) {
        const PipeNode node{screensaver::random_below(rng, dims.x),
                            screensaver::random_below(rng, dims.y),
                            screensaver::random_below(rng, dims.z)};
        PipePiece p;
        p.kind = static_cast<PipePieceKind>(screensaver::random_below(rng, 4));
        p.at = pipes_node_world(node, dims);
        p.material = static_cast<uint8_t>(screensaver::random_below(rng, 16));
        p.dir = static_cast<PipeDir>(screensaver::random_below(rng, kPipeDirCount));
        p.from = static_cast<PipeDir>((static_cast<int>(p.dir) + 2) % kPipeDirCount);
        p.length = screensaver::random_below(rng, 2) == 0 ? 7.0f : 5.0f;
        out.push_back(p);
    }
    return out;
}

} // namespace

TEST_CASE("draw order never changes the picture", "[screensaver][pipes_sim]") {
    const auto render = [](const std::vector<PipePiece>& pieces, uint64_t& hash, Rgb& centre) {
        PipesRenderer r;
        r.init(800, 480, 1);
        r.set_view(0.0f);
        r.clear_depth();
        TestFrame f(800, 480, PixelFormat::XRGB8888);
        for (const PipePiece& p : pieces) {
            r.draw(f.target, p);
        }
        hash = frame_fnv1a(f.target);
        centre = f.at(400, 240);
    };
    const PipePiece near_emerald = ball_at({0.5f, 0, 40}, 0);
    const PipePiece far_ruby = ball_at({0, 0, 30}, 3);
    uint64_t h1 = 0;
    uint64_t h2 = 0;
    Rgb c1;
    Rgb c2;
    render({far_ruby, near_emerald}, h1, c1);
    render({near_emerald, far_ruby}, h2, c2);
    CHECK(h1 == h2);
    CHECK(c1.g > 2 * c1.r);

    const PipePiece near_ball = ball_at({0, 0, 40}, 0);
    const PipePiece far_cylinder = cylinder_at({-3.5f, 0, 30}, PipeDir::POS_X, 7.0f, 3);
    render({far_cylinder, near_ball}, h1, c1);
    render({near_ball, far_cylinder}, h2, c2);
    CHECK(h1 == h2);
    CHECK(c1.g > 2 * c1.r);
}

TEST_CASE("an elbow joins its two pipes with no gap", "[screensaver][pipes_sim]") {
    PipesRenderer r;
    r.init(800, 480, 1);
    r.set_view(0.0f);
    TestFrame f(800, 480, PixelFormat::XRGB8888);
    const PipeGridDims dims{15, 9, 15};
    const PipeVec3 node = pipes_node_world({7, 4, 7}, dims);
    const PipeVec3 prev = pipes_node_world({6, 4, 7}, dims);
    r.draw(f.target, cylinder_at({prev.x - 1, prev.y, prev.z}, PipeDir::POS_X, 7.0f, 9));
    r.draw(f.target, piece(PipePieceKind::ELBOW, node, PipeDir::POS_Y, PipeDir::POS_X, 0.0f, 9));
    r.draw(f.target, cylinder_at({node.x, node.y + 1, node.z}, PipeDir::POS_Y, 5.0f, 9));

    std::vector<PipeVec3> line;
    for (float t = prev.x - 1.0f; t <= node.x - 1.0f; t += 0.05f) {
        line.push_back({t, 0, 0});
    }
    // The elbow's centreline is a quarter circle of radius r round (node.x - r, node.y + r).
    for (float a = 0.0f; a <= 1.5708f; a += 0.05f) {
        line.push_back({node.x - 1.0f + std::sin(a), node.y + 1.0f - std::cos(a), 0});
    }
    // Up to a pixel short of the short pipe's open end, where the next piece takes over.
    for (float t = node.y + 1.0f; t <= node.y + 5.8f; t += 0.05f) {
        line.push_back({0, t, 0});
    }
    int dark = 0;
    for (const PipeVec3& p : line) {
        float sx = 0;
        float sy = 0;
        REQUIRE(r.project(p, sx, sy));
        dark += lit(f.at(static_cast<int32_t>(sx), static_cast<int32_t>(sy))) ? 0 : 1;
    }
    CHECK(dark == 0);
}

TEST_CASE("frames of every size and scale stay inside their rows", "[screensaver][pipes_sim]") {
    const std::array<std::pair<uint32_t, uint32_t>, 4> sizes{
        {{1, 1}, {7, 5}, {161, 97}, {800, 480}}};
    for (const auto& [w, h] : sizes) {
        for (uint8_t scale : {1, 2}) {
            for (PixelFormat format : {PixelFormat::XRGB8888, PixelFormat::RGB565}) {
                PipesRenderer r;
                r.init(w, h, scale);
                r.set_view(0.0f);
                TestFrame f(w, h, format);
                for (const PipePiece& p : random_pieces(w * 31 + scale, 40)) {
                    r.draw(f.target, p);
                }
                CHECK(f.padding_intact());
            }
        }
    }
}

// Dissolve

namespace {

void fill_white(TestFrame& f) {
    PixelWriter(f.target).fill({255, 255, 255});
}

bool all_black(const TestFrame& f) {
    return lit_pixels(f.target) == 0;
}

} // namespace

TEST_CASE("the dissolve clears each block once, dirtied, at the pace of frame time",
          "[screensaver][pipes_sim]") {
    TestFrame f(161, 97, PixelFormat::XRGB8888);
    fill_white(f);
    PipesDissolve d;
    d.init(161, 97);
    std::minstd_rand rng(4);
    d.begin(rng);
    std::set<std::tuple<int32_t, int32_t, int32_t, int32_t>> seen;
    size_t rects = 0;
    const auto step = [&](uint32_t dt) {
        const std::vector<uint8_t> before = f.snapshot();
        std::vector<DirtyRect> dirty;
        d.step(dt, f.target, dirty);
        for (const DirtyRect& r : dirty) {
            seen.insert({r.x1, r.y1, r.x2, r.y2});
            rects++;
        }
        // Every changed pixel lies in one of this frame's rects.
        REQUIRE(diff_against(before, f, dirty).uncovered == 0);
    };
    for (int i = 0; i < 25; i++) {
        step(40);
    }
    CHECK(d.cleared() == d.block_count() / 2);
    step(999);
    CHECK(d.active());
    CHECK_FALSE(all_black(f));
    step(1);
    CHECK_FALSE(d.active());
    CHECK(d.cleared() == d.block_count());
    CHECK(rects == d.block_count());
    CHECK(seen.size() == d.block_count());
    CHECK(all_black(f));
    CHECK(f.padding_intact());

    const auto run = [](uint32_t dt, int calls) {
        TestFrame g(161, 97, PixelFormat::XRGB8888);
        fill_white(g);
        PipesDissolve dd;
        dd.init(161, 97);
        std::minstd_rand r(5);
        dd.begin(r);
        std::vector<DirtyRect> dirty;
        for (int i = 0; i < calls; i++) {
            dd.step(dt, g.target, dirty);
        }
        return frame_fnv1a(g.target);
    };
    CHECK(run(16, 50) == run(50, 16));
}

// PipesSim

namespace {

/// Steps of 100 ms until the screen finishes; the count, or -1 past the bound.
int steps_to_dissolve(PipesSim& sim, TestFrame& f, std::minstd_rand& rng) {
    std::vector<DirtyRect> dirty;
    for (int k = 1; k <= 20000; k++) {
        sim.step(100, f.target, rng, kNoPrint, dirty);
        if (sim.phase() == PipesPhase::DISSOLVING) {
            return k;
        }
    }
    return -1;
}

} // namespace

TEST_CASE("a screen's life: capped growth, a 2 s dissolve, a 9.73156 degree turn, and a new "
          "scale on the next screen",
          "[screensaver][pipes_sim]") {
    // Two sims from one seed: b takes in one long call what a takes in short ones.
    TestFrame fa(160, 96, PixelFormat::XRGB8888);
    TestFrame fb(160, 96, PixelFormat::XRGB8888);
    PipesSim a;
    PipesSim b;
    std::minstd_rand rng_a(14);
    std::minstd_rand rng_b(14);
    a.init(fa.target, rng_a, 0, kNoPrint);
    b.init(fb.target, rng_b, 0, kNoPrint);
    std::vector<DirtyRect> dirty;
    const auto total_segments = [](const PipesSim& s) {
        int n = 0;
        for (const PipeState& p : s.screen().pipes()) {
            n += p.segment_count;
        }
        return n;
    };

    // One step per 100 ms, at most three per call. Slot 0 is the only pipe growing.
    for (PipesSim* s : {&a, &b}) {
        TestFrame& f = s == &a ? fa : fb;
        std::minstd_rand& rng = s == &a ? rng_a : rng_b;
        s->step(450, f.target, rng, kNoPrint, dirty);
        CHECK(total_segments(*s) == 3);
        s->step(0, f.target, rng, kNoPrint, dirty);
        CHECK(total_segments(*s) == 3);
        s->step(50, f.target, rng, kNoPrint, dirty);
        CHECK(total_segments(*s) == 4);
    }
    a.step(300, fa.target, rng_a, kNoPrint, dirty);
    for (int i = 0; i < 3; i++) {
        b.step(100, fb.target, rng_b, kNoPrint, dirty);
    }
    CHECK(a.screen().pipes() == b.screen().pipes());
    CHECK(frame_fnv1a(fa.target) == frame_fnv1a(fb.target));

    // A new level's scale waits for the next screen.
    a.request_level(2);
    b.request_level(2);
    const int k = steps_to_dissolve(a, fa, rng_a);
    REQUIRE(k > 1);
    CHECK(a.renderer().scale() == 1);

    // Growth steps still due when the screen finishes are dropped.
    for (int i = 0; i < k - 1; i++) {
        b.step(100, fb.target, rng_b, kNoPrint, dirty);
    }
    REQUIRE(b.phase() == PipesPhase::GROWING);
    b.step(300, fb.target, rng_b, kNoPrint, dirty);
    CHECK(b.phase() == PipesPhase::DISSOLVING);
    CHECK(b.dissolve().cleared() == 0);
    b.step(1000, fb.target, rng_b, kNoPrint, dirty);
    CHECK(b.dissolve().cleared() == b.dissolve().block_count() / 2);
    a.step(1000, fa.target, rng_a, kNoPrint, dirty);
    CHECK(frame_fnv1a(fa.target) == frame_fnv1a(fb.target));

    for (int i = 0; i < 9; i++) {
        a.step(100, fa.target, rng_a, kNoPrint, dirty);
        REQUIRE(a.phase() == PipesPhase::DISSOLVING);
    }
    a.step(100, fa.target, rng_a, kNoPrint, dirty);
    CHECK(a.phase() == PipesPhase::GROWING);
    CHECK(a.yrot_deg() == Catch::Approx(9.73156f));
    CHECK(a.screens_started() == 2);
    CHECK(a.renderer().scale() == 2);
    CHECK(total_segments(a) == 0);
    a.step(99, fa.target, rng_a, kNoPrint, dirty);
    CHECK(total_segments(a) == 0);
    a.step(1, fa.target, rng_a, kNoPrint, dirty);
    CHECK(total_segments(a) > 0);

    a.request_level(0);
    REQUIRE(steps_to_dissolve(a, fa, rng_a) > 0);
    CHECK(a.renderer().scale() == 2);
    for (int i = 0; i < 20; i++) {
        a.step(100, fa.target, rng_a, kNoPrint, dirty);
    }
    CHECK(a.screens_started() == 3);
    CHECK(a.renderer().scale() == 1);
}

TEST_CASE("PipesSim dirties every pixel its step changes", "[screensaver][pipes_sim]") {
    TestFrame f(160, 96, PixelFormat::XRGB8888);
    PipesSim sim;
    std::minstd_rand rng(12);
    sim.init(f.target, rng, 2, kNoPrint);
    bool dissolved = false;
    helix::test::SampleChecks samples;
    for (int i = 0; i < 3000; i++) {
        const std::vector<uint8_t> before = f.snapshot();
        std::vector<DirtyRect> dirty;
        sim.step(50, f.target, rng, kNoPrint, dirty);
        dissolved = dissolved || sim.phase() == PipesPhase::DISSOLVING;
        SAMPLE_REQUIRE(samples, diff_against(before, f, dirty).uncovered == 0, i);
    }
    samples.done(3000);
    CHECK(dissolved);
    CHECK(sim.screens_started() >= 2);
}

namespace {

/// Requests `level` and steps until the next screen has started at its scale, checking after
/// every step that the sim holds `heap` bytes (0: not checked).
void run_screen_at(helix::test::SimRun<PipesSim>& run, size_t level, size_t heap = 0) {
    run.sim.request_level(level);
    const uint32_t screens = run.sim.screens_started();
    while (run.sim.screens_started() < screens + 1) {
        run.step(100, kNoPrint);
        run.dirty.clear();
        // Silent when it passes: a screen takes hundreds of steps.
        if (heap != 0 && run.sim.heap_bytes() != heap) {
            FAIL("the sim's heap moved from " << heap << " to " << run.sim.heap_bytes()
                                              << " bytes at level " << level);
        }
    }
    REQUIRE(run.sim.renderer().scale() == kPipesLevels[level].scale);
}

/// Depth-buffer bytes at `level` for a 160 x 96 frame.
size_t depth_bytes(size_t level) {
    const int32_t s = kPipesLevels[level].scale;
    return static_cast<size_t>(scaled_extent(160, s)) * scaled_extent(96, s) * sizeof(float);
}

} // namespace

TEST_CASE("pipes buffers never grow on a step-down, match the depth size and go on clear",
          "[screensaver][pipes_sim]") {
    for (PixelFormat format : {PixelFormat::XRGB8888, PixelFormat::RGB565}) {
        for (size_t start = 0; start < kPipesLevelCount; start++) {
            INFO("start " << start << " format " << static_cast<int>(format));
            helix::test::SimRun<PipesSim> run(9, 160, 96, format);
            run.init(start, kNoPrint);
            const size_t heap = run.sim.heap_bytes();
            REQUIRE(heap > 0);
            for (size_t level = start; level < kPipesLevelCount; level++) {
                run_screen_at(run, level, heap);
            }
        }
    }

    const size_t last = kPipesLevelCount - 1;
    REQUIRE(kPipesLevels[last].scale > kPipesLevels[0].scale);
    helix::test::SimRun<PipesSim> fine(9, 160, 96);
    helix::test::SimRun<PipesSim> run(9, 160, 96);
    fine.init(0, kNoPrint);
    run.init(last, kNoPrint);
    const size_t coarse = run.sim.heap_bytes();
    CHECK(fine.sim.heap_bytes() - coarse == depth_bytes(0) - depth_bytes(last));

    // A finer level mid-run grows the depth buffer, and what it draws is in its dirty boxes.
    run_screen_at(run, 0);
    CHECK(run.sim.heap_bytes() >= coarse + depth_bytes(0) - depth_bytes(last));
    for (int i = 0; i < 5; i++) {
        const std::vector<uint8_t> before = run.frame.snapshot();
        run.step(100, kNoPrint);
        REQUIRE(diff_against(before, run.frame, run.dirty).uncovered == 0);
        run.dirty.clear();
    }
    CHECK(lit_pixels(run.frame.target) > 0);
    CHECK(run.frame.padding_intact());

    CHECK(run.sim.screen().grid().heap_bytes() > 0);
    run.sim.clear();
    CHECK(run.sim.heap_bytes() == 0);
    CHECK(run.sim.screen().grid().heap_bytes() == 0);
}

// The print

namespace {

using helix::test::hms;
using helix::test::print_reading_for;

double taken_share(const PipesSim& sim) {
    return static_cast<double>(sim.nodes_taken()) / static_cast<double>(sim.node_count());
}

/// A print in `mode` at `pct` whose estimate leaves two seconds a percent.
ClockReading print_at(ClockMode mode, int32_t pct) {
    return print_reading_for(mode, pct, hms(10, 8, 30), (100 - pct) * 2);
}

/// Steps `run` `frames` times by 100 ms on `print`, the dirty list emptied after each.
void step_frames(helix::test::SimRun<PipesSim>& run, const ClockReading& print, int frames) {
    for (int i = 0; i < frames; i++) {
        run.step(100, print);
        run.dirty.clear();
    }
}

/// Steps `run` by 100 ms on `print` until its end is drawn, at most `frames` times, checking
/// that no call grows more than kPipesFastForwardSteps steps' worth of nodes (a step takes at
/// most two: a new pipe's start and its first growth); returns the calls it took.
int fast_forward_to_end(helix::test::SimRun<PipesSim>& run, const ClockReading& print, int frames) {
    int calls = 0;
    for (; calls < frames && !run.sim.end_drawn(); calls++) {
        const size_t before = run.sim.nodes_taken();
        run.step(100, print);
        run.dirty.clear();
        // Silent when it passes: a fast-forward is hundreds of calls.
        if (run.sim.nodes_taken() - before > 2 * kPipesFastForwardSteps) {
            FAIL("call " << calls << " grew " << run.sim.nodes_taken() - before << " nodes");
        }
    }
    return calls;
}

bool all_grey(const TestFrame& f) {
    return helix::test::count_pixels(f.target, [](Rgb c) { return c.r != c.g || c.g != c.b; }) == 0;
}

} // namespace

TEST_CASE("a print fills one screen with its progress, also when it opens paused",
          "[screensaver][pipes_sim]") {
    helix::test::SimRun<PipesSim> run(4, 160, 96);
    run.init(0, print_at(ClockMode::PROGRESS, 0));
    REQUIRE(run.sim.print_screen());
    helix::test::SampleChecks samples;
    for (int32_t pct = 0; pct <= 75; pct++) {
        const ClockReading print = print_at(ClockMode::COUNTDOWN, pct);
        for (int i = 0; i < 20; i++) {
            run.step(100, print);
            run.dirty.clear();
            SAMPLE_REQUIRE(samples, run.sim.phase() == PipesPhase::GROWING, pct * 20 + i);
        }
        if (pct > 0 && pct % 25 == 0) {
            INFO("at " << pct << "%");
            CHECK(std::abs(taken_share(run.sim) - pct / 100.0) <= 0.05);
        }
    }
    samples.done(76 * 20);
    CHECK(run.sim.screens_started() == 1);

    // An hour paused grows nothing, and the print resuming owes nothing.
    const size_t before = run.sim.nodes_taken();
    step_frames(run, print_at(ClockMode::PAUSED, 75), 36000);
    CHECK(run.sim.nodes_taken() == before);
    run.step(100, print_at(ClockMode::COUNTDOWN, 75));
    CHECK(run.sim.nodes_taken() <= before + 2 * kPipesMaxStepsPerTick);

    // A screen opened on a paused print shows the paused progress, and carries nothing past it.
    helix::test::SimRun<PipesSim> late(9, 160, 96);
    const ClockReading paused = print_at(ClockMode::PAUSED, 70);
    late.init(0, paused);
    REQUIRE(late.sim.print_screen());
    for (int i = 0; i < 400; i++) {
        const size_t was = late.sim.nodes_taken();
        late.step(100, paused);
        late.dirty.clear();
        // Silent when it passes: one check per step.
        if (late.sim.nodes_taken() - was > 2 * kPipesFastForwardSteps) {
            FAIL("step " << i << " grew " << late.sim.nodes_taken() - was << " nodes");
        }
    }
    CHECK(std::abs(taken_share(late.sim) - 0.70) <= 0.05);
    // Paused, it carries nothing past the reported progress.
    const size_t stopped = late.sim.nodes_taken();
    step_frames(late, paused, 600);
    CHECK(late.sim.nodes_taken() == stopped);
}

TEST_CASE("a finished print sets a teapot on the full screen", "[screensaver][pipes_sim]") {
    helix::test::SimRun<PipesSim> run(6, 160, 96);
    const ClockReading done = print_reading_for(ClockMode::DONE, 100);
    SECTION("a saver started after the end fast-forwards to it in bounded calls") {
        run.init(0, done);
        CHECK_FALSE(run.sim.end_drawn());
        CHECK(run.sim.nodes_taken() <= 2 + 2 * kPipesFastForwardSteps);
        const int calls = fast_forward_to_end(run, done, 400);
        REQUIRE(run.sim.end_drawn());
        CHECK(calls > 1);
        CHECK(run.sim.print_end() == PipesEnd::DONE);
        CHECK(run.sim.nodes_taken() == run.sim.node_count());
        CHECK(run.sim.screens_started() == 1);

        run.sim.clear();
        PipeNode unused;
        CHECK_FALSE(run.sim.teapot_node(unused));
        CHECK_FALSE(run.sim.end_drawn());
        CHECK_FALSE(run.sim.print_screen());
        CHECK(run.sim.print_end() == PipesEnd::NONE);
    }
    SECTION("the print finishing fills the rest, then sets the teapot") {
        run.init(0, print_at(ClockMode::PROGRESS, 97));
        step_frames(run, print_at(ClockMode::PROGRESS, 97), 800);
        REQUIRE(taken_share(run.sim) >= 0.965);
        REQUIRE(run.sim.nodes_taken() < run.sim.node_count());
        // The teapot's node stays free in the middle of the view, so its centre is the teapot.
        PipeNode teapot;
        REQUIRE(run.sim.teapot_node(teapot));
        REQUIRE_FALSE(run.sim.screen().grid().empty(teapot));
        float sx = 0.0f;
        float sy = 0.0f;
        REQUIRE(run.sim.renderer().project(pipes_node_world(teapot, run.sim.screen().grid().dims()),
                                           sx, sy));
        const auto tx = static_cast<int32_t>(sx);
        const auto ty = static_cast<int32_t>(sy);
        REQUIRE(tx >= 40);
        REQUIRE(tx < 120);
        REQUIRE(ty >= 24);
        REQUIRE(ty < 72);
        int frames = 0;
        for (; frames < 2000 && !run.sim.end_drawn(); frames++) {
            const std::vector<uint8_t> before = run.frame.snapshot();
            const Rgb was = run.frame.at(tx, ty);
            run.step(100, done);
            const helix::test::FrameDiff d = diff_against(before, run.frame, run.dirty);
            REQUIRE(d.uncovered == 0);
            if (run.sim.end_drawn()) {
                CHECK_FALSE(run.frame.at(tx, ty) == was);
            }
            run.dirty.clear();
        }
        REQUIRE(run.sim.end_drawn());
        CHECK(frames > 1);
        CHECK(run.sim.nodes_taken() == run.sim.node_count());
        CHECK(run.sim.screens_started() == 1);
    }
    // It holds: nothing more is drawn while the print reads done.
    const std::vector<uint8_t> held = run.frame.snapshot();
    for (int i = 0; i < 100; i++) {
        run.step(100, done);
        REQUIRE(run.dirty.empty());
    }
    CHECK(helix::test::bytes_differing(held, run.frame.snapshot()) == 0);
}

TEST_CASE("a failed print greys the pipes and stops", "[screensaver][pipes_sim]") {
    helix::test::SimRun<PipesSim> run(7, 160, 96);
    const ClockReading failed = print_reading_for(ClockMode::FAILED, 40);
    SECTION("while the saver runs") {
        run.init(0, print_at(ClockMode::COUNTDOWN, 40));
        step_frames(run, print_at(ClockMode::COUNTDOWN, 40), 400);
        REQUIRE_FALSE(all_grey(run.frame));
        run.step(100, failed);
        REQUIRE(run.dirty.size() == 1);
        CHECK(run.dirty[0].x1 == 0);
        CHECK(run.dirty[0].y1 == 0);
        CHECK(run.dirty[0].x2 == 159);
        CHECK(run.dirty[0].y2 == 95);
        run.dirty.clear();
    }
    SECTION("a saver started after the end fast-forwards to it in bounded calls") {
        run.init(0, failed);
        CHECK_FALSE(run.sim.end_drawn());
        CHECK(run.sim.nodes_taken() <= 2 + 2 * kPipesFastForwardSteps);
        CHECK(fast_forward_to_end(run, failed, 400) > 1);
        REQUIRE(run.sim.end_drawn());
        CHECK(std::abs(taken_share(run.sim) - 0.40) <= 0.05);
    }
    CHECK(run.sim.print_end() == PipesEnd::FAILED);
    CHECK(run.sim.end_drawn());
    CHECK(lit_pixels(run.frame.target) > 0);
    CHECK(all_grey(run.frame));
    const size_t taken = run.sim.nodes_taken();
    const std::vector<uint8_t> held = run.frame.snapshot();
    for (int i = 0; i < 100; i++) {
        run.step(100, failed);
        REQUIRE(run.dirty.empty());
    }
    CHECK(run.sim.nodes_taken() == taken);
    CHECK(helix::test::bytes_differing(held, run.frame.snapshot()) == 0);
}

TEST_CASE("a finished print's screen regrows slowly after its hold", "[screensaver][pipes_sim]") {
    helix::test::SimRun<PipesSim> run(8, 160, 96);
    const ClockReading done = print_reading_for(ClockMode::DONE, 100);
    run.init(0, done);
    fast_forward_to_end(run, done, 400);
    REQUIRE(run.sim.end_drawn());

    // The frame that set the teapot was the hold's first.
    helix::test::SampleChecks samples;
    size_t held = 0;
    for (uint32_t t = 0; t + 200 < kPipesDoneHoldMs; t += 100) {
        run.step(100, done);
        held++;
        SAMPLE_REQUIRE(samples, run.sim.phase() == PipesPhase::GROWING, t);
        SAMPLE_REQUIRE(samples, run.sim.screens_started() == 1, t);
    }
    samples.done(2 * held);
    run.step(100, done);
    REQUIRE(run.sim.phase() == PipesPhase::DISSOLVING);
    for (int i = 0; i < 400 && run.sim.phase() == PipesPhase::DISSOLVING; i++) {
        run.step(100, done);
    }
    REQUIRE(run.sim.phase() == PipesPhase::GROWING);
    REQUIRE(run.sim.screens_started() == 2);
    CHECK(run.sim.print_end() == PipesEnd::NONE);

    SECTION("at the idle pace, one step per kPipesStepMs") {
        const size_t from = run.sim.nodes_taken();
        run.step(kPipesStepMs, done);
        CHECK(run.sim.nodes_taken() <= from + static_cast<size_t>(kPipesActive) * 2);
        CHECK_FALSE(run.sim.end_drawn());
    }
    SECTION("to a full grid and a teapot, and then again") {
        int frames = 0;
        for (; frames < 40000 && !run.sim.end_drawn(); frames++) {
            run.step(100, done);
        }
        REQUIRE(run.sim.end_drawn());
        CHECK(frames > 20);
        CHECK(run.sim.print_end() == PipesEnd::DONE);
        CHECK(run.sim.nodes_taken() == run.sim.node_count());
        CHECK(run.sim.screens_started() == 2);
        for (uint32_t t = 0; t < kPipesDoneHoldMs; t += 100) {
            run.step(100, done);
        }
        CHECK(run.sim.phase() == PipesPhase::DISSOLVING);
    }
    SECTION("and a new print still takes over mid-regrow") {
        const ClockReading next = print_at(ClockMode::PROGRESS, 0);
        run.step(100, done);
        for (int i = 0; i < 400 && run.sim.screens_started() < 3; i++) {
            run.step(100, next);
        }
        CHECK(run.sim.screens_started() == 3);
        CHECK(run.sim.print_screen());
    }
}

TEST_CASE("a new print clears the screen and starts again", "[screensaver][pipes_sim]") {
    helix::test::SimRun<PipesSim> run(8, 160, 96);
    run.init(0, print_reading_for(ClockMode::DONE, 100));
    fast_forward_to_end(run, print_reading_for(ClockMode::DONE, 100), 400);
    REQUIRE(run.sim.end_drawn());
    const auto dissolve_on = [&run](const ClockReading& next) {
        run.step(100, next);
        run.dirty.clear();
        REQUIRE(run.sim.phase() == PipesPhase::DISSOLVING);
        for (int i = 0; i < 40 && run.sim.phase() == PipesPhase::DISSOLVING; i++) {
            run.step(100, next);
            run.dirty.clear();
        }
        REQUIRE(run.sim.phase() == PipesPhase::GROWING);
        CHECK(run.sim.screens_started() == 2);
        CHECK(run.sim.print_end() == PipesEnd::NONE);
        CHECK_FALSE(run.sim.end_drawn());
        CHECK(taken_share(run.sim) < 0.01);
    };
    SECTION("a new print gets a screen of its own") {
        dissolve_on(print_at(ClockMode::PROGRESS, 0));
        CHECK(run.sim.print_screen());
    }
    SECTION("no print brings back screens of five pipes") {
        dissolve_on(kNoPrint);
        CHECK_FALSE(run.sim.print_screen());
        CHECK(run.sim.screen().pipes_counted() <= kPipesPerScreen);
        CHECK_FALSE(run.sim.screen().fills_grid());
    }
}

#endif // HELIX_ENABLE_SCREENSAVER
