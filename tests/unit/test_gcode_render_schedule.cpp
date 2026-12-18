// SPDX-License-Identifier: GPL-3.0-or-later
#include "gcode_render_schedule.h"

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

TEST_CASE("the moving plan keeps fast GPUs at full detail", "[gcode][render_schedule]") {
    // Pi 5 class: 40k tris/ms, budget 1M; a 600k model fits.
    MovingPlan p = plan_moving(600000, 0, 40000.0f);
    REQUIRE_FALSE(p.use_mesh);
    REQUIRE(p.stride == 1);
    REQUIRE_FALSE(p.half_resolution);
}

TEST_CASE("the moving plan strides and halves resolution on a Pi 3B", "[gcode][render_schedule]") {
    // 4000 tris/ms * 25 ms = 100k budget; Benchy tier 3 is 523k triangles, no mesh built.
    MovingPlan p = plan_moving(523000, 0, 4000.0f);
    REQUIRE_FALSE(p.use_mesh);
    REQUIRE(p.stride == 6);
    REQUIRE(p.half_resolution);
}

TEST_CASE("an unmeasured rate never submits a huge model in one moving frame",
          "[gcode][render_schedule]") {
    MovingPlan p = plan_moving(4660000, 0, 0.0f);
    REQUIRE(p.stride == 47); // ceil(4.66M / 100k)
    REQUIRE(p.half_resolution);
    REQUIRE(plan_moving(0, 0, 0.0f).stride == 1);
}

TEST_CASE("the moving plan draws a mesh that fits the budget at full resolution",
          "[gcode][render_schedule]") {
    // 100k moving budget: a 90k-triangle mesh fits it whole, so it draws at
    // full resolution rather than halving.
    MovingPlan p = plan_moving(523000, 90000, 4000.0f);
    REQUIRE(p.use_mesh);
    REQUIRE(p.stride == 1);
    REQUIRE_FALSE(p.half_resolution);
}

TEST_CASE("the moving plan halves resolution when the mesh itself overflows the budget",
          "[gcode][render_schedule]") {
    MovingPlan p = plan_moving(523000, 150000, 4000.0f);
    REQUIRE(p.use_mesh);
    REQUIRE(p.stride == 1);
    REQUIRE(p.half_resolution);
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

TEST_CASE("plan_bands sizes shell bands to the budget left after surfaces",
          "[gcode][render_schedule]") {
    // 11 triangles per N=4 segment: 36k shell segments project to 396k
    // triangles, which a 100k budget needs 4-layer bands to cover.
    BandPlan p = plan_bands(36000, 0, 100000);
    REQUIRE(p.band_layers == 4);
    REQUIRE(p.surfaces_every_layer);

    // 2k surface segments (22k triangles) come off the top: 330k shell
    // triangles over the remaining 78k need 5-layer bands.
    p = plan_bands(30000, 2000, 100000);
    REQUIRE(p.band_layers == 5);
    REQUIRE(p.surfaces_every_layer);

    // Exactly half the budget still fits.
    REQUIRE(plan_bands(0, 100000 / 2 / 11, 100000).surfaces_every_layer);

    // A shell the budget holds whole gets 1-layer bands: exterior on every layer.
    p = plan_bands(100, 0, 100000);
    REQUIRE(p.band_layers == 1);
    REQUIRE(p.exterior_only);
    REQUIRE(plan_bands(0, 0, 100000).band_layers == 1);
}

TEST_CASE("plan_bands strides surfaces with the shell past half the budget",
          "[gcode][render_schedule]") {
    // 5k surface segments are 55k triangles, over half of 100k.
    BandPlan p = plan_bands(1000, 5000, 100000);
    REQUIRE_FALSE(p.surfaces_every_layer);
    REQUIRE(p.band_layers == 1); // 66k fits 100k whole

    p = plan_bands(30000, 20000, 100000);
    REQUIRE_FALSE(p.surfaces_every_layer);
    REQUIRE(p.band_layers == 6); // 550k over 100k
}

TEST_CASE("a faster measured GPU gets a denser moving mesh", "[gcode][render_schedule]") {
    // Benchy-sized shell, no surfaces: the band depth tracks the moving budget.
    REQUIRE(moving_budget_triangles(0.0f) == 100000); // unmeasured: Pi 3B seed
    const int seed_bands = plan_bands(400000, 0, moving_budget_triangles(0.0f)).band_layers;
    const int pi4_bands = plan_bands(400000, 0, moving_budget_triangles(12000.0f)).band_layers;
    REQUIRE(seed_bands == 44); // ceil(400k * 11 tris / 100k)
    REQUIRE(pi4_bands == 15);  // ceil(400k * 11 tris / 300k)
}

TEST_CASE("plan_bands costs ribbon walls at the ribbon rate, so they band thinner",
          "[gcode][render_schedule][ribbons]") {
    // 36k shell segments as tubes need 4-layer bands under 100k triangles.
    REQUIRE(plan_bands(36000, 0, 100000).band_layers == 4);
    // The same walls as ribbons are 144k triangles: 2-layer bands.
    REQUIRE(plan_bands(36000, 0, 100000, 36000).band_layers == 2);
    // Half ribbons: 18k * 11 + 18k * 4 = 270k, 3-layer bands.
    REQUIRE(plan_bands(36000, 0, 100000, 18000).band_layers == 3);
    // More ribbons than shell cannot make the shell cheaper than all-ribbon.
    REQUIRE(plan_bands(36000, 0, 100000, 90000).band_layers == 2);
    // A still that tubes would push past 3 mm stays 3D as ribbons: 8M
    // triangles over a 1M cap, 8-layer bands.
    REQUIRE_FALSE(plan_still_bands(2000000, 0, 1000000, 0.2f).exterior_only);
    REQUIRE(plan_still_bands(2000000, 0, 1000000, 0.2f, 2000000).band_layers == 8);
}

TEST_CASE("a capped still keeps tube walls at shallow bands and turns to ribbons past them",
          "[gcode][render_schedule][ribbons]") {
    // 1M cap, 0.2 mm layers, every shell segment an outer wall.
    // 150k segments as tubes are 1.65M triangles: 2-layer bands, so tubes.
    StillPlan p = plan_capped_still(150000, 0, 1000000, 0.2f, 150000);
    REQUIRE_FALSE(p.wall_ribbons);
    REQUIRE(p.bands.band_layers == 2);
    REQUIRE(p.bands.exterior_only);

    // 250k segments need 3-layer tube bands: ribbons (1M triangles, 1-layer).
    p = plan_capped_still(250000, 0, 1000000, 0.2f, 250000);
    REQUIRE(p.wall_ribbons);
    REQUIRE(p.bands.band_layers == 1);

    // Past the height limit as tubes, ribbons keep it 3D: 2M segments are
    // 22M triangles as tubes (2D) and 8M as ribbons (8-layer bands).
    p = plan_capped_still(2000000, 0, 1000000, 0.2f, 2000000);
    REQUIRE(p.wall_ribbons);
    REQUIRE(p.bands.band_layers == 8);

    // Neither fits: 6M segments are 24M triangles even as ribbons, 2D.
    p = plan_capped_still(6000000, 0, 1000000, 0.2f, 6000000);
    REQUIRE_FALSE(p.bands.exterior_only);

    // A file with no typed outer walls has nothing to ribbon: its tube plan stands.
    p = plan_capped_still(250000, 0, 1000000, 0.2f, 0);
    REQUIRE_FALSE(p.wall_ribbons);
    REQUIRE(p.bands.band_layers == 3);
}

TEST_CASE("a full build over the cap steps to a coarser tier; only a banded still deepens",
          "[gcode][render_schedule]") {
    // Under the cap, or uncapped: keep it.
    REQUIRE(check_build_against_cap(300000, 324000, false, 1, 0.2f).step == CapStep::Fits);
    REQUIRE(check_build_against_cap(9000000, 0, true, 6, 0.2f).step == CapStep::Fits);

    // A full (unbanded) build 10% over a fast GPU's cap keeps its infill: it
    // goes to the next tier, never to an exterior-only banded still.
    REQUIRE(check_build_against_cap(1100000, 1000000, false, 1, 0.2f).step == CapStep::CoarserTier);

    // A banded still over the cap rebuilds deeper, within the height limit.
    CapCheck c = check_build_against_cap(356400, 324000, true, 6, 0.2f);
    REQUIRE(c.step == CapStep::DeeperBands);
    REQUIRE(c.band_layers == 7);
    // Past the limit it is 2D.
    REQUIRE(check_build_against_cap(151, 100, true, 10, 0.2f).step == CapStep::TwoD);
}

TEST_CASE("plan_bands with no budget is off", "[gcode][render_schedule]") {
    BandPlan p = plan_bands(36000, 2000, 0);
    REQUIRE(p.band_layers == 1);
    REQUIRE_FALSE(p.surfaces_every_layer);
    REQUIRE_FALSE(p.exterior_only);
}

TEST_CASE("plan_still_bands fits an over-cap still within a band height limit",
          "[gcode][render_schedule]") {
    // Eiffel on vc4: 129k shell and 9k surface segments against a 1M cap.
    BandPlan p = plan_still_bands(129000, 9000, 1000000, 0.2f);
    REQUIRE(p.band_layers == 2);
    REQUIRE(p.surfaces_every_layer);
    REQUIRE(p.exterior_only);

    // At 11 triangles a segment, 1363636 segments (15.0M triangles) need
    // 15-layer bands under a 1M cap: 3.0 mm at 0.2 mm, exactly the limit.
    REQUIRE(plan_still_bands(1363636, 0, 1000000, 0.2f).band_layers == 15);
    // A plan a little past the limit is built at the limit, and the built
    // count decides: 16 layers needed is clamped to 15.
    p = plan_still_bands(1363637, 0, 1000000, 0.2f);
    REQUIRE(p.band_layers == 15);
    REQUIRE(p.exterior_only);
    // 18 layers (1.2x the limit) is still clamped; 19 (over 1.25x) cannot fit
    // and stays 2D without a build.
    REQUIRE(plan_still_bands(18 * 90909, 0, 1000000, 0.2f).band_layers == 15);
    p = plan_still_bands(19 * 90909 + 10, 0, 1000000, 0.2f);
    REQUIRE(p.band_layers == 1);
    REQUIRE_FALSE(p.exterior_only);
    // A clamped build that still lands over the cap goes to 2D.
    REQUIRE(band_layers_after_build(1000001, 1000000, 15, 0.2f) == 0);
}

TEST_CASE("the still band limit is a height, so thin layers get more of them",
          "[gcode][render_schedule]") {
    REQUIRE(max_still_band_layers(0.2f) == 15);
    REQUIRE(max_still_band_layers(0.1f) == 30);
    REQUIRE(max_still_band_layers(0.3f) == 10);
    REQUIRE(max_still_band_layers(0.28f) == 10); // 2.8 mm; an 11th would be 3.08
    REQUIRE(max_still_band_layers(0.0f) == 15);  // unknown height plans as 0.2 mm
    REQUIRE(max_still_band_layers(5.0f) == 1);

    // The same 20-layer plan (2M segments, 22M triangles over a 1.1M cap) fits
    // at 0.1 mm (2.0 mm bands) and not at 0.2 mm (4.0 mm, past the slack).
    REQUIRE(plan_still_bands(2000000, 0, 1100000, 0.1f).band_layers == 20);
    REQUIRE_FALSE(plan_still_bands(2000000, 0, 1100000, 0.2f).exterior_only);
}

TEST_CASE("a capped build keeps, deepens or drops its bands on the built count",
          "[gcode][render_schedule]") {
    // Fits, or no cap at all: the band stays.
    REQUIRE(band_layers_after_build(324000, 324000, 6, 0.2f) == 6);
    REQUIRE(band_layers_after_build(9000000, 0, 1, 0.2f) == 1);

    // 10% over at 6-layer bands scales to ceil(6 * 1.1) = 7.
    REQUIRE(band_layers_after_build(356400, 324000, 6, 0.2f) == 7);
    // One triangle over still moves one layer deeper.
    REQUIRE(band_layers_after_build(324001, 324000, 6, 0.2f) == 7);
    // An unbanded build twice the cap asks for 2-layer bands.
    REQUIRE(band_layers_after_build(648000, 324000, 1, 0.2f) == 2);

    // The deeper band is held to the height limit: 15 layers of 0.2 mm fit,
    // 16 do not, and 0 sends the viewer to 2D.
    REQUIRE(band_layers_after_build(150, 100, 10, 0.2f) == 15);
    REQUIRE(band_layers_after_build(151, 100, 10, 0.2f) == 0);
    // At 0.1 mm the same overshoot stays 3D.
    REQUIRE(band_layers_after_build(151, 100, 10, 0.1f) == 16);
}

static JobInputs idle_complete(int progress) {
    JobInputs in{};
    in.have_complete_image = true;
    in.job_progress = progress;
    in.new_progress = progress;
    return in;
}

TEST_CASE("nothing changed means no work", "[gcode][render_schedule]") {
    REQUIRE(decide_job(idle_complete(10)) == JobAction::Keep);
}

TEST_CASE("a running job is left alone when nothing changed", "[gcode][render_schedule]") {
    JobInputs in = idle_complete(10);
    in.have_complete_image = false;
    in.job_running = true;
    REQUIRE(decide_job(in) == JobAction::Keep);
}

TEST_CASE("no complete image restarts", "[gcode][render_schedule]") {
    JobInputs in = idle_complete(10);
    in.have_complete_image = false; // a moving frame replaced the still image
    REQUIRE(decide_job(in) == JobAction::Restart);
}

TEST_CASE("any scene change restarts, even mid incremental job", "[gcode][render_schedule]") {
    JobInputs in = idle_complete(10);
    in.scene_changed = true;
    in.job_running = true;
    in.job_incremental = true;
    in.new_progress = 11;
    REQUIRE(decide_job(in) == JobAction::Restart);
}

TEST_CASE("progress advancing over a complete image is incremental", "[gcode][render_schedule]") {
    JobInputs in = idle_complete(10);
    in.new_progress = 12;
    REQUIRE(decide_job(in) == JobAction::Incremental);
}

TEST_CASE("progress advancing during an incremental job extends it", "[gcode][render_schedule]") {
    JobInputs in = idle_complete(10);
    in.have_complete_image = false;
    in.job_running = true;
    in.job_incremental = true;
    in.new_progress = 11;
    REQUIRE(decide_job(in) == JobAction::Extend);
}

TEST_CASE("progress advancing during a still job restarts it", "[gcode][render_schedule]") {
    JobInputs in = idle_complete(10);
    in.have_complete_image = false;
    in.job_running = true;
    in.new_progress = 11;
    REQUIRE(decide_job(in) == JobAction::Restart);
}

TEST_CASE("progress went backwards restarts", "[gcode][render_schedule]") {
    JobInputs in = idle_complete(10);
    in.new_progress = 3;
    REQUIRE(decide_job(in) == JobAction::Restart);
}

TEST_CASE("a same-file reprint over the finished image restarts", "[gcode][render_schedule]") {
    // The Reprint button restarts the file with the panel and viewer untouched:
    // no -1, no reload, no scene change. The new print's first layer events
    // arrive far below the finished image's progress, and each must redraw.
    JobInputs in = idle_complete(240);
    in.new_progress = 1;
    REQUIRE(decide_job(in) == JobAction::Restart);
}

TEST_CASE("progress went backwards mid incremental job restarts it", "[gcode][render_schedule]") {
    JobInputs in = idle_complete(10);
    in.have_complete_image = false;
    in.job_running = true;
    in.job_incremental = true;
    in.new_progress = 3;
    REQUIRE(decide_job(in) == JobAction::Restart);
}

TEST_CASE("progress went backwards with nothing to show restarts", "[gcode][render_schedule]") {
    JobInputs in = idle_complete(10);
    in.have_complete_image = false;
    in.new_progress = 3;
    REQUIRE(decide_job(in) == JobAction::Restart);
}

TEST_CASE("ghost off restarts, and ghost on from off restarts", "[gcode][render_schedule]") {
    JobInputs off = idle_complete(10);
    off.new_progress = -1;
    REQUIRE(decide_job(off) == JobAction::Restart);
    JobInputs on = idle_complete(-1);
    on.new_progress = 4;
    REQUIRE(decide_job(on) == JobAction::Restart);
}

TEST_CASE("a highlighted selection forces full restarts", "[gcode][render_schedule]") {
    JobInputs in = idle_complete(10);
    in.selection_active = true;
    in.new_progress = 11;
    REQUIRE(decide_job(in) == JobAction::Restart);
}
