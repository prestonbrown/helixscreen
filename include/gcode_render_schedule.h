// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "geometry_budget_manager.h"

#include <atomic>
#include <cstddef>

namespace helix::gcode::render_schedule {

/// Wall time one still-frame slice aims for. Leaves an LVGL frame room for the rest of the UI.
constexpr float kSliceTargetMs = 12.0f;
/// Draw time a moving (finger-down) frame may spend.
constexpr float kMovingBudgetMs = 25.0f;
/// Throughput assumed before any slice has been measured. A Pi 3B's VideoCore IV draws about
/// 4M triangles/s, so the first slice and the first moving frame stay short on the weakest GPU.
constexpr float kSeedRateTrisPerMs = 4000.0f;
/// Floor on a slice so per-slice overhead never dominates.
constexpr size_t kMinSliceTriangles = 5000;
/// Weight of the newest measurement in the smoothed rate.
constexpr float kRateSmoothing = 0.3f;

/// The rate to plan with: the measured one, or the seed while nothing has been measured.
inline float effective_rate(float rate) {
    return rate > 0.0f ? rate : kSeedRateTrisPerMs;
}

/// Fold one measured submission into the smoothed triangles-per-millisecond rate.
/// A sample with no triangles or no elapsed time carries no information and is ignored.
inline float update_rate(float prev_rate, size_t triangles, float elapsed_ms) {
    if (triangles == 0 || elapsed_ms <= 0.0f) {
        return prev_rate;
    }
    const float sample = static_cast<float>(triangles) / elapsed_ms;
    if (prev_rate <= 0.0f) {
        return sample;
    }
    return prev_rate + kRateSmoothing * (sample - prev_rate);
}

/// Triangles one moving frame may draw at `rate`: the moving plan's budget, and
/// the size the moving mesh is built to.
inline size_t moving_budget_triangles(float rate) {
    return static_cast<size_t>(effective_rate(rate) * kMovingBudgetMs);
}

/// The rate the latest 3D draw in this process measured, 0 before any. One GPU
/// serves every viewer, so a file opened later sizes its moving mesh from it.
inline std::atomic<float>& last_measured_rate() {
    static std::atomic<float> rate{0.0f};
    return rate;
}

/// Triangles the next still-frame slice may submit.
inline size_t slice_quota(float rate) {
    const auto quota = static_cast<size_t>(effective_rate(rate) * kSliceTargetMs);
    return quota < kMinSliceTriangles ? kMinSliceTriangles : quota;
}

/// How a moving frame is drawn: the prebuilt exterior `mesh` when one exists,
/// otherwise every `stride`-th layer; optionally at half resolution.
struct MovingPlan {
    bool use_mesh = false;
    int stride = 1;
    bool half_resolution = false;
};

/// Full detail when the whole model fits the moving budget at the planning rate.
/// Otherwise a prebuilt moving mesh takes over if one was built (drawn whole
/// when it fits, at half resolution when even it overflows); with no mesh the
/// smallest layer stride that fits, at half resolution.
inline MovingPlan plan_moving(size_t total_triangles, size_t mesh_triangles, float rate) {
    auto budget = moving_budget_triangles(rate);
    if (budget == 0) {
        budget = 1;
    }
    if (total_triangles <= budget) {
        return {};
    }
    if (mesh_triangles > 0) {
        return {true, 1, mesh_triangles > budget};
    }
    return {false, static_cast<int>((total_triangles + budget - 1) / budget), true};
}

/// Keeps a gesture at half resolution once one of its frames needed it. The
/// measured rate is triangles per millisecond, but a half-resolution frame
/// also fills a quarter of the pixels, so its sample overstates what a
/// full-resolution frame can do. Planning from it alone flips the next frame
/// back to full resolution, which overruns the budget, and every flip
/// reallocates the framebuffer.
inline MovingPlan hold_half_resolution(MovingPlan plan, bool held) {
    if (held) {
        plan.half_resolution = true;
    }
    return plan;
}

/// A moving frame slower than this, already at half resolution, leaves the
/// model unusable to rotate: under ~7 frames a second.
constexpr float kMaxUsableMovingFrameMs = 150.0f;
/// Consecutive such frames before the 3D preview gives way to 2D.
constexpr int kSlowMovingFramesToFallBack = 5;

/// Count one moving frame's wall time (draw and readback) into `slow_streak`;
/// true once enough consecutive frames were too slow to rotate. A frame still
/// at full resolution never counts: the plan has a cheaper rung left for it.
inline bool moving_too_slow(int& slow_streak, float frame_ms, bool half_resolution) {
    if (!half_resolution || frame_ms <= kMaxUsableMovingFrameMs) {
        slow_streak = 0;
        return false;
    }
    return ++slow_streak >= kSlowMovingFramesToFallBack;
}

/// How the moving mesh is banded.
struct BandPlan {
    int band_layers;            ///< layers one shell band covers
    bool surfaces_every_layer;  ///< keep top/bottom/bridge skins on every layer, not every n-th
    bool exterior_only = false; ///< a plan exists: build exterior features only (false = off)
};

/// Plan the moving mesh. `shell_segments` are band-tall exterior extrusions (walls), which
/// the mesh keeps on every n-th layer. `surface_segments` are extrusions kept one layer tall
/// regardless of the stride: horizontal skins plus the whole first layer. Surfaces are what
/// keep the model from reading as hollow, so they get their share of the budget first, as
/// long as that share is at most half; past that they are strided with the shell. The mesh
/// draws at 4 tube sides, so its triangles per segment are kTrisPerSegN4. A budget that
/// holds every layer's exterior gets 1-layer bands: exterior features on every layer, which
/// a fast GPU can afford and which still drops the infill. `ribbon_segments` of the shell
/// are outer walls built as flat wall ribbons (kTrisPerSegRibbon each, not kTrisPerSegN4),
/// so the same budget holds them in thinner bands. 0 budget (no planning rate at all) means
/// no mesh, so the answer is the off value.
inline BandPlan plan_bands(size_t shell_segments, size_t surface_segments, size_t budget_triangles,
                           size_t ribbon_segments = 0) {
    if (budget_triangles == 0) {
        return {1, false, false};
    }
    constexpr size_t kTris = GeometryBudgetManager::kTrisPerSegN4;
    constexpr size_t kRibbonTris = GeometryBudgetManager::kTrisPerSegRibbon;
    auto layers_for = [](size_t triangles, size_t budget) {
        const size_t layers = (triangles + budget - 1) / budget; // ceil divide
        return static_cast<int>(layers < 1 ? 1 : layers);
    };
    const size_t ribbons = ribbon_segments < shell_segments ? ribbon_segments : shell_segments;
    const size_t shell_triangles = (shell_segments - ribbons) * kTris + ribbons * kRibbonTris;
    const size_t surface_triangles = surface_segments * kTris;
    if (surface_triangles * 2 <= budget_triangles) {
        return {layers_for(shell_triangles, budget_triangles - surface_triangles), true, true};
    }
    return {layers_for(shell_triangles + surface_triangles, budget_triangles), false, true};
}

/// Tallest band a still image may use, in millimetres. The limit is a height
/// rather than a layer count because the steps are what the eye reads at fit
/// zoom, and their size in mm is the same whatever the layer height: 6 bands of
/// 0.2 mm keep a tall lattice model readable, while 17 or more turn it into
/// stacked blocks that the 2D view shows better.
constexpr float kMaxStillBandHeightMm = 3.0f;
/// Layer height a band limit assumes for a file that states none.
constexpr float kFallbackLayerHeightMm = 0.2f;

/// Deepest band, in layers, that stays within kMaxStillBandHeightMm at
/// `layer_height_mm`. Never under 1: a 1-layer band is the exterior on every layer.
inline int max_still_band_layers(float layer_height_mm) {
    const float layer = layer_height_mm > 0.0f ? layer_height_mm : kFallbackLayerHeightMm;
    // The epsilon keeps an exact fit whole when float division lands a hair under it.
    const int layers = static_cast<int>(kMaxStillBandHeightMm / layer + 1e-3f);
    return layers < 1 ? 1 : layers;
}

/// How far past kMaxStillBandHeightMm a still plan may reach and still be
/// built at the limit. The plan counts every segment at its full triangle
/// cost, but simplification merges some, so a build lands under its estimate
/// (a 36 MB voronoi vase: 292k built against 324k planned). A plan within
/// this share over the limit is clamped to it and the built count decides;
/// one further over could not fit, so it goes to 2D without a build.
constexpr int kStillEstimateSlackPercent = 25;

/// Band plan for a still that the GPU triangle cap refused at full layer
/// resolution: the same banding as the moving mesh, sized to the cap, with
/// bands no taller than kMaxStillBandHeightMm. The still draws its
/// `ribbon_segments` outer walls as wall ribbons, which is what lets it keep
/// thin bands, or none, where tubes would need deep ones. A plan that is not
/// exterior_only means no 3D still fits and the viewer stays 2D.
inline BandPlan plan_still_bands(size_t shell_segments, size_t surface_segments,
                                 size_t max_triangles, float layer_height_mm,
                                 size_t ribbon_segments = 0) {
    BandPlan p = plan_bands(shell_segments, surface_segments, max_triangles, ribbon_segments);
    const int limit = max_still_band_layers(layer_height_mm);
    if (p.band_layers > limit) {
        if (p.band_layers * 100 > limit * (100 + kStillEstimateSlackPercent)) {
            return {1, false, false};
        }
        p.band_layers = limit;
    }
    return p;
}

/// Deepest band at which a capped still keeps 4-sided tube walls. Tubes with
/// the lit pass's per-layer band shading read closest to the full render, so
/// they are worth the triangles while the bands stay this shallow; past it,
/// wall ribbons buy thinner bands (or 3D at all) for the same cap.
constexpr int kMaxTubeStillBandLayers = 2;

/// A capped still's band plan and the wall shape it was costed for.
struct StillPlan {
    BandPlan bands;
    bool wall_ribbons = false; ///< outer walls as wall ribbons (false = tubes)
};

/// Plan a capped still: tube walls when they fit at a band no deeper than
/// kMaxTubeStillBandLayers, otherwise wall ribbons for its `ribbon_segments`
/// outer walls, otherwise 2D (bands.exterior_only false).
inline StillPlan plan_capped_still(size_t shell_segments, size_t surface_segments,
                                   size_t max_triangles, float layer_height_mm,
                                   size_t ribbon_segments) {
    const BandPlan tubes =
        plan_still_bands(shell_segments, surface_segments, max_triangles, layer_height_mm);
    if (tubes.exterior_only && tubes.band_layers <= kMaxTubeStillBandLayers) {
        return {tubes, false};
    }
    if (ribbon_segments == 0) {
        return {tubes, false};
    }
    return {plan_still_bands(shell_segments, surface_segments, max_triangles, layer_height_mm,
                             ribbon_segments),
            true};
}

/// Band depth a capped build keeps once its real triangle count is known. The
/// plans above are estimates from segment counts; the built count is the
/// authority. Returns `band_layers` when the build fits `max_triangles` (0 =
/// uncapped), a deeper band to rebuild at, scaled by the overshoot, or 0 when
/// that band would pass kMaxStillBandHeightMm and the viewer should stay 2D.
/// Skins do not shrink with depth, so the scaled band can still overshoot; the
/// caller checks the rebuild with this same rule and takes 2D if it moves again.
inline int band_layers_after_build(size_t built_triangles, size_t max_triangles, int band_layers,
                                   float layer_height_mm) {
    const int current = band_layers < 1 ? 1 : band_layers;
    if (max_triangles == 0 || built_triangles <= max_triangles) {
        return current;
    }
    // 64-bit: a 32-bit size_t overflows at a few million triangles times the depth.
    const uint64_t scaled =
        (static_cast<uint64_t>(built_triangles) * static_cast<uint64_t>(current) + max_triangles -
         1) /
        max_triangles;
    const uint64_t deeper = scaled > static_cast<uint64_t>(current) ? scaled : current + 1;
    if (deeper > static_cast<uint64_t>(max_still_band_layers(layer_height_mm))) {
        return 0;
    }
    return static_cast<int>(deeper);
}

/// What a capped 3D build does once its real triangle count is known.
enum class CapStep {
    Fits,        ///< keep the build
    DeeperBands, ///< a banded still over the cap: rebuild at `band_layers`
    CoarserTier, ///< a full build over the cap: rebuild at the next coarser tier
    TwoD,        ///< no 3D still fits: show the 2D view
};
struct CapCheck {
    CapStep step;
    int band_layers; ///< the band to rebuild at for DeeperBands, else unchanged
};

/// Check a built 3D model against the triangle cap (0 = uncapped). Only a
/// banded still deepens its bands; a full build that came in over the cap
/// steps to a coarser tier instead, so a fast GPU's model keeps its infill
/// where a cheaper tier still fits.
inline CapCheck check_build_against_cap(size_t built_triangles, size_t max_triangles,
                                        bool banded_still, int band_layers, float layer_height_mm) {
    if (max_triangles == 0 || built_triangles <= max_triangles) {
        return {CapStep::Fits, band_layers};
    }
    if (!banded_still) {
        return {CapStep::CoarserTier, band_layers};
    }
    const int deeper =
        band_layers_after_build(built_triangles, max_triangles, band_layers, layer_height_mm);
    return deeper > 0 ? CapCheck{CapStep::DeeperBands, deeper}
                      : CapCheck{CapStep::TwoD, band_layers};
}

/// What the renderer does with its time-sliced job after a state change.
enum class JobAction {
    Keep,        ///< keep going (or keep showing the cached image)
    Restart,     ///< start a full still job from layer 0
    Extend,      ///< the running incremental job grows to the new progress layer
    Incremental, ///< draw only the newly finished layers onto the retained buffers
};

struct JobInputs {
    bool scene_changed = false; ///< camera, colors, range, viewport or file differ from the job's
    bool have_complete_image =
        false; ///< the last finished image matches the scene and job_progress
    bool job_running = false;
    bool job_incremental = false;
    bool selection_active = false; ///< highlighted objects need the full selection passes
    int job_progress = -1; ///< progress layer of the running or last finished job; -1 = no ghost
    int new_progress = -1; ///< progress layer now requested; -1 = no ghost
};

inline JobAction decide_job(const JobInputs& in) {
    if (in.scene_changed) {
        return JobAction::Restart;
    }
    if (in.new_progress == in.job_progress) {
        return (in.job_running || in.have_complete_image) ? JobAction::Keep : JobAction::Restart;
    }
    // Anything but an advance restarts: a same-file reprint begins at layer 1
    // against the finished image with no scene change of its own, and layers
    // cannot be un-drawn off a retained image.
    const bool advanced = in.job_progress >= 0 && in.new_progress > in.job_progress;
    if (!advanced || in.selection_active) {
        return JobAction::Restart;
    }
    if (in.job_running) {
        return in.job_incremental ? JobAction::Extend : JobAction::Restart;
    }
    return in.have_complete_image ? JobAction::Incremental : JobAction::Restart;
}

} // namespace helix::gcode::render_schedule
