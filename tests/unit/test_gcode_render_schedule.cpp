// SPDX-License-Identifier: GPL-3.0-or-later
#include "gcode_render_schedule.h"

#include <utility>

#include "../catch_amalgamated.hpp"

using namespace helix::gcode::render_schedule;

TEST_CASE("an unmeasured rate falls back to the seed rate", "[gcode][render_schedule]") {
    REQUIRE(effective_rate(0.0f) == kSeedRateTrisPerMs);
    REQUIRE(effective_rate(-1.0f) == kSeedRateTrisPerMs);
    REQUIRE(effective_rate(9000.0f) == 9000.0f);
}

TEST_CASE("the rate learns from slices and ignores empty samples", "[gcode][render_schedule]") {
    REQUIRE(update_rate(0.0f, 48000, 12.0f) == Catch::Approx(4000.0f));
    // Smoothed: 4000 + 0.3 * (8000 - 4000)
    REQUIRE(update_rate(4000.0f, 96000, 12.0f) == Catch::Approx(5200.0f));
    REQUIRE(update_rate(4000.0f, 0, 12.0f) == 4000.0f);
    REQUIRE(update_rate(4000.0f, 1000, 0.0f) == 4000.0f);
}

TEST_CASE("slice quotas aim at the target slice time", "[gcode][render_schedule]") {
    REQUIRE(slice_quota(0.0f) == static_cast<size_t>(kSeedRateTrisPerMs * kSliceTargetMs));
    REQUIRE(slice_quota(10000.0f) == 120000);
    REQUIRE(slice_quota(1.0f) == kMinSliceTriangles);
}

TEST_CASE("the moving plan draws what fits one frame at the measured rate",
          "[gcode][render_schedule]") {
    // 4000 tris/ms (Pi 3B) over 25 ms is a 100k budget; an unmeasured rate plans as that.
    struct Row {
        size_t model, mesh;
        float rate;
        bool use_mesh;
        int stride;
        bool half;
    };
    const Row rows[] = {
        {600000, 0, 40000.0f, false, 1, false}, // Pi 5 class: fits whole
        {523000, 0, 4000.0f, false, 6, true},
        {4660000, 0, 0.0f, false, 47, true},
        {0, 0, 0.0f, false, 1, false},
        {523000, 90000, 4000.0f, true, 1, false}, // the mesh fits: full resolution
        {523000, 150000, 4000.0f, true, 1, true},
    };
    for (const auto& r : rows) {
        CAPTURE(r.model, r.mesh, r.rate);
        const MovingPlan p = plan_moving(r.model, r.mesh, r.rate);
        CHECK(p.use_mesh == r.use_mesh);
        CHECK(p.stride == r.stride);
        CHECK(p.half_resolution == r.half);
    }
}

TEST_CASE("a gesture that dropped to half resolution stays there", "[gcode][render_schedule]") {
    // A fast half-resolution sample makes the next plan ask for full resolution.
    const MovingPlan full = plan_moving(80000, 0, 4000.0f);
    REQUIRE_FALSE(full.half_resolution);

    const MovingPlan held = hold_half_resolution(full, true);
    REQUIRE(held.half_resolution);
    REQUIRE(held.stride == full.stride);
    REQUIRE(held.use_mesh == full.use_mesh);

    REQUIRE_FALSE(hold_half_resolution(full, false).half_resolution);
}

TEST_CASE("3D gives way to 2D only after a run of slow half-resolution frames",
          "[gcode][render_schedule]") {
    int streak = 0;
    for (int i = 1; i < kSlowMovingFramesToFallBack; ++i) {
        REQUIRE_FALSE(moving_too_slow(streak, 400.0f, true));
    }
    // A full-resolution frame has a cheaper rung left, and a fast one breaks the run.
    REQUIRE_FALSE(moving_too_slow(streak, 400.0f, false));
    REQUIRE(streak == 0);
    for (int i = 1; i < kSlowMovingFramesToFallBack; ++i) {
        REQUIRE_FALSE(moving_too_slow(streak, 400.0f, true));
    }
    REQUIRE_FALSE(moving_too_slow(streak, kMaxUsableMovingFrameMs, true));
    REQUIRE(streak == 0);
    for (int i = 1; i < kSlowMovingFramesToFallBack; ++i) {
        REQUIRE_FALSE(moving_too_slow(streak, 400.0f, true));
    }
    REQUIRE(moving_too_slow(streak, 400.0f, true));
}

TEST_CASE("plan_bands sizes the bands to the budget left after surfaces",
          "[gcode][render_schedule][ribbons]") {
    // 11 triangles per tube segment, 4 per ribbon. Surfaces over half the budget are
    // strided with the shell instead of kept on every layer.
    struct Row {
        int shell, surfaces, budget, ribbons;
        int band;
        bool every_layer, exterior;
    };
    const Row rows[] = {
        {36000, 0, 100000, 0, 4, true, true},
        {30000, 2000, 100000, 0, 5, true, true},
        {0, 100000 / 2 / 11, 100000, 0, 1, true, true},
        {100, 0, 100000, 0, 1, true, true},
        {0, 0, 100000, 0, 1, true, true},
        {1000, 5000, 100000, 0, 1, false, true},
        {30000, 20000, 100000, 0, 6, false, true},
        {400000, 0, 100000, 0, 44, true, true}, // unmeasured: Pi 3B seed budget
        {400000, 0, 300000, 0, 15, true, true}, // a faster GPU bands thinner
        {36000, 0, 100000, 36000, 2, true, true},
        {36000, 0, 100000, 18000, 3, true, true},
        {36000, 0, 100000, 90000, 2, true, true}, // no cheaper than all-ribbon
        {36000, 2000, 0, 0, 1, false, false},     // no budget: off
    };
    for (const auto& r : rows) {
        CAPTURE(r.shell, r.surfaces, r.budget, r.ribbons);
        const BandPlan p = plan_bands(r.shell, r.surfaces, r.budget, r.ribbons);
        CHECK(p.band_layers == r.band);
        CHECK(p.surfaces_every_layer == r.every_layer);
        CHECK(p.exterior_only == r.exterior);
    }
    CHECK(moving_budget_triangles(0.0f) == 100000);
    CHECK(moving_budget_triangles(12000.0f) == 300000);
}

TEST_CASE("a capped still keeps tube walls at shallow bands and turns to ribbons past them",
          "[gcode][render_schedule][ribbons]") {
    // 1M cap, 0.2 mm layers.
    struct Row {
        int shell, outer_walls;
        bool ribbons;
        int band;
        bool exterior; ///< false: 2D
    };
    const Row rows[] = {
        {150000, 150000, false, 2, true},
        {250000, 250000, true, 1, true}, // 3-layer tube bands, so ribbons
        {2000000, 2000000, true, 8, true},
        {6000000, 6000000, false, 1, false}, // neither fits
        {250000, 0, false, 3, true},         // no typed outer walls to ribbon
    };
    for (const auto& r : rows) {
        CAPTURE(r.shell, r.outer_walls);
        const StillPlan p = plan_capped_still(r.shell, 0, 1000000, 0.2f, r.outer_walls);
        CHECK(p.bands.exterior_only == r.exterior);
        if (r.exterior) {
            CHECK(p.wall_ribbons == r.ribbons);
            CHECK(p.bands.band_layers == r.band);
        }
    }
}

TEST_CASE("plan_still_bands fits an over-cap still within a band height limit",
          "[gcode][render_schedule]") {
    // The limit is 3 mm of band, so thin layers get more of them; unknown height is 0.2 mm.
    const std::pair<float, int> limits[] = {{0.2f, 15},  {0.1f, 30}, {0.3f, 10},
                                            {0.28f, 10}, {0.0f, 15}, {5.0f, 1}};
    for (const auto& [height, layers] : limits) {
        CAPTURE(height);
        CHECK(max_still_band_layers(height) == layers);
    }

    // A plan up to 1.25x past the limit is built at the limit and the built count decides.
    struct Row {
        int shell, surfaces, cap;
        float height;
        int band;
        bool exterior; ///< false: 2D
    };
    const Row rows[] = {
        {129000, 9000, 1000000, 0.2f, 2, true}, // Eiffel on vc4
        {1363636, 0, 1000000, 0.2f, 15, true},    {1363637, 0, 1000000, 0.2f, 15, true},
        {18 * 90909, 0, 1000000, 0.2f, 15, true}, {19 * 90909 + 10, 0, 1000000, 0.2f, 1, false},
        {2000000, 0, 1100000, 0.1f, 20, true},    {2000000, 0, 1100000, 0.2f, 1, false},
        {2000000, 0, 1000000, 0.2f, 1, false}, // ribbons would keep this one 3D
    };
    for (const auto& r : rows) {
        CAPTURE(r.shell, r.cap, r.height);
        const BandPlan p = plan_still_bands(r.shell, r.surfaces, r.cap, r.height);
        CHECK(p.exterior_only == r.exterior);
        CHECK(p.band_layers == r.band);
    }
    CHECK(plan_still_bands(2000000, 0, 1000000, 0.2f, 2000000).band_layers == 8);
}

TEST_CASE("a build over the cap keeps, deepens or drops to 2D on the built count",
          "[gcode][render_schedule]") {
    struct Row {
        int built, cap, band;
        float height;
        int result; ///< 0: 2D
    };
    const Row rows[] = {
        {324000, 324000, 6, 0.2f, 6},    {9000000, 0, 1, 0.2f, 1}, // uncapped
        {356400, 324000, 6, 0.2f, 7},    {324001, 324000, 6, 0.2f, 7}, {648000, 324000, 1, 0.2f, 2},
        {150, 100, 10, 0.2f, 15},        {151, 100, 10, 0.2f, 0},      {151, 100, 10, 0.1f, 16},
        {1000001, 1000000, 15, 0.2f, 0},
    };
    for (const auto& r : rows) {
        CAPTURE(r.built, r.cap, r.band, r.height);
        CHECK(band_layers_after_build(r.built, r.cap, r.band, r.height) == r.result);
    }

    // A full build over the cap keeps its infill and goes to the next tier; only a banded
    // still deepens.
    CHECK(check_build_against_cap(300000, 324000, false, 1, 0.2f).step == CapStep::Fits);
    CHECK(check_build_against_cap(9000000, 0, true, 6, 0.2f).step == CapStep::Fits);
    CHECK(check_build_against_cap(1100000, 1000000, false, 1, 0.2f).step == CapStep::CoarserTier);
    const CapCheck c = check_build_against_cap(356400, 324000, true, 6, 0.2f);
    CHECK(c.step == CapStep::DeeperBands);
    CHECK(c.band_layers == 7);
    CHECK(check_build_against_cap(151, 100, true, 10, 0.2f).step == CapStep::TwoD);
}

TEST_CASE("decide_job keeps, extends, draws the difference or restarts",
          "[gcode][render_schedule]") {
    struct Row {
        const char* name;
        bool complete, running, incremental_job, scene_changed, selection;
        int from, to;
        JobAction action;
    };
    const Row rows[] = {
        {"nothing changed", true, false, false, false, false, 10, 10, JobAction::Keep},
        {"running, nothing changed", false, true, false, false, false, 10, 10, JobAction::Keep},
        {"no complete image", false, false, false, false, false, 10, 10, JobAction::Restart},
        {"scene changed mid incremental", true, true, true, true, false, 10, 11,
         JobAction::Restart},
        {"advance over an image", true, false, false, false, false, 10, 12, JobAction::Incremental},
        {"advance during incremental", false, true, true, false, false, 10, 11, JobAction::Extend},
        {"advance during a still", false, true, false, false, false, 10, 11, JobAction::Restart},
        {"backwards", true, false, false, false, false, 10, 3, JobAction::Restart},
        // The Reprint button restarts the file with no reload and no scene change.
        {"same-file reprint", true, false, false, false, false, 240, 1, JobAction::Restart},
        {"backwards mid incremental", false, true, true, false, false, 10, 3, JobAction::Restart},
        {"backwards, nothing shown", false, false, false, false, false, 10, 3, JobAction::Restart},
        {"ghost off", true, false, false, false, false, 10, -1, JobAction::Restart},
        {"ghost on", true, false, false, false, false, -1, 4, JobAction::Restart},
        {"selection", true, false, false, false, true, 10, 11, JobAction::Restart},
    };
    for (const auto& r : rows) {
        INFO(r.name);
        JobInputs in{};
        in.have_complete_image = r.complete;
        in.job_running = r.running;
        in.job_incremental = r.incremental_job;
        in.scene_changed = r.scene_changed;
        in.selection_active = r.selection;
        in.job_progress = r.from;
        in.new_progress = r.to;
        CHECK(decide_job(in) == r.action);
    }
}
