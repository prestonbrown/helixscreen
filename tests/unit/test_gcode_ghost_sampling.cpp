// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_gcode_ghost_sampling.cpp
 * @brief plan_ghost_sampling(): which layers the background ghost pass visits.
 *
 * In streaming mode each visit is a seek-and-parse, so the count is bounded by the canvas
 * (and by the model's Z rows), evenly spaced over the whole height.
 */

#include "../test_helpers/sample_checks.h"
#include "gcode_ghost_sampling.h"

#include <algorithm>

#include "../catch_amalgamated.hpp"

using helix::gcode::ghost_sample_budget;
using helix::gcode::kGhostMaxSampledLayers;
using helix::gcode::kGhostMinSampledLayers;
using helix::gcode::plan_ghost_sampling;

/// A representative ghost buffer height for the 480x800 panels this runs on.
static constexpr int kRows = 320;

TEST_CASE("plan_ghost_sampling: a streamed pass is bounded by the canvas and spans the model",
          "[gcode][ghost][sampling]") {
    // A stride that rounds up keeps under the budget but leaves fewer samples than the
    // canvas has rows, and the ghost renders as stripes.
    helix::test::SampleChecks samples;
    size_t checks = 0;
    for (int rows : {0, 100, kRows, 480}) {
        const int budget = ghost_sample_budget(rows);
        for (int total = 1; total <= budget * 8; ++total) {
            const auto plan = plan_ghost_sampling(total, /*streaming=*/true, rows);
            CAPTURE(rows, total, plan.step, plan.count);
            checks += 5;
            SAMPLE_REQUIRE(samples, plan.step >= 1, total);
            SAMPLE_REQUIRE(samples, plan.count >= std::min(total, budget), total);
            SAMPLE_REQUIRE(samples, plan.count < budget * 2, total);
            SAMPLE_REQUIRE(samples, plan.step * (plan.count - 1) < total, total);
            SAMPLE_REQUIRE(samples, plan.step * (plan.count - 1) >= total - plan.step, total);
        }
    }
    samples.done(checks);

    // A huge file stays bounded.
    CHECK(plan_ghost_sampling(200000, true, kRows).count < ghost_sample_budget(kRows) * 2);
}

TEST_CASE("plan_ghost_sampling: full load visits every layer, a bad count visits nothing",
          "[gcode][ghost][sampling]") {
    for (int total : {1, 128, 40000, 0}) {
        const auto plan = plan_ghost_sampling(total, /*streaming=*/false, kRows);
        CAPTURE(total);
        CHECK(plan.step == 1);
        CHECK(plan.count == total);
    }
    for (int total : {0, -1, -5000}) {
        const auto plan = plan_ghost_sampling(total, /*streaming=*/true, kRows);
        CAPTURE(total);
        CHECK(plan.count == 0);
        CHECK(plan.step >= 1);
    }
}

TEST_CASE("ghost_sample_budget: the canvas sets the budget, clamped at both ends",
          "[gcode][ghost][sampling]") {
    // Between the clamps the budget is the row count itself: one sample per row
    // is exactly enough to draw without gaps and more cannot be distinguished.
    CHECK(ghost_sample_budget(320) == 320);
    CHECK(ghost_sample_budget(kGhostMinSampledLayers) == kGhostMinSampledLayers);
    CHECK(ghost_sample_budget(kGhostMaxSampledLayers) == kGhostMaxSampledLayers);

    // A canvas not sized yet must not produce a budget of zero and a stride
    // that divides by it.
    CHECK(ghost_sample_budget(0) == kGhostMinSampledLayers);
    CHECK(ghost_sample_budget(-1) == kGhostMinSampledLayers);
    CHECK(ghost_sample_budget(1) == kGhostMinSampledLayers);

    // And an unusually tall one must not let the pass grow without limit.
    CHECK(ghost_sample_budget(4000) == kGhostMaxSampledLayers);
}

// In FRONT view the model's Z extent, not the canvas, bounds useful work.

using helix::gcode::front_view_z_rows;
using helix::gcode::ghost_model_budget;
using helix::gcode::ghost_samples_per_z_row;
using helix::gcode::kGhostMinModelSamples;
using helix::gcode::kWeakIndexRateMbPerCpuS;
using helix::gcode::plan_ghost_sampling_budget;

TEST_CASE("front_view_z_rows: a layer's Z rises cos(45deg) * scale rows",
          "[gcode][ghost][sampling]") {
    CHECK(front_view_z_rows(100.0f, 1.0f) == Catch::Approx(70.71f).margin(0.01f));
    CHECK(front_view_z_rows(33.0f, 0.94f) == Catch::Approx(21.93f).margin(0.01f));
    CHECK(front_view_z_rows(0.0f, 2.0f) == 0.0f);
    CHECK(front_view_z_rows(-5.0f, 2.0f) == 0.0f);
}

TEST_CASE("ghost_model_budget: samples per row the model's Z spans, within the canvas rule",
          "[gcode][ghost][sampling]") {
    struct Row {
        int rows;
        float z_rows;
        int per_row, budget;
    };
    const Row table[] = {
        {240, 21.93f, 2, 44}, // a 33mm plate on a CC1-sized canvas
        {240, 21.93f, 1, 22},
        {240, 21.93f, 0, 22},
        {240, 400.0f, 2, ghost_sample_budget(240)}, // the canvas is the ceiling
        {4000, 4000.0f, 2, kGhostMaxSampledLayers},
        {240, 0.5f, 2, kGhostMinModelSamples}, // a sliver still gets a silhouette
        {240, 0.0f, 2, ghost_sample_budget(240)},
        {240, -1.0f, 2, ghost_sample_budget(240)},
        {0, 0.0f, 2, kGhostMinSampledLayers},
    };
    for (const auto& r : table) {
        CAPTURE(r.rows, r.z_rows, r.per_row);
        CHECK(ghost_model_budget(r.rows, r.z_rows, r.per_row) == r.budget);
    }
    CHECK(kGhostMinModelSamples < kGhostMinSampledLayers);
}

TEST_CASE("ghost_samples_per_z_row: a CPU-poor board takes one sample a row",
          "[gcode][ghost][sampling]") {
    CHECK(ghost_samples_per_z_row(10.0) == 1); // CC1 / K2 class
    CHECK(ghost_samples_per_z_row(0.0) == 1);  // not measured
    CHECK(ghost_samples_per_z_row(kWeakIndexRateMbPerCpuS - 0.1) == 1);
    CHECK(ghost_samples_per_z_row(kWeakIndexRateMbPerCpuS) == 2);
    CHECK(ghost_samples_per_z_row(280.0) == 2); // desktop
}

TEST_CASE("plan_ghost_sampling_budget: a flat plate visits a third of its layers",
          "[gcode][ghost][sampling]") {
    // The 37.5MB, 165-layer multiboard plate: the canvas rule visits all 165.
    const auto canvas = plan_ghost_sampling(165, true, 240);
    CHECK(canvas.count == 165);

    const auto model = plan_ghost_sampling_budget(165, true, ghost_model_budget(240, 21.93f, 2));
    CHECK(model.step == 3);
    CHECK(model.count == 55);
    // Still spans the model's full height.
    CHECK(model.step * (model.count - 1) >= 165 - model.step);
}
