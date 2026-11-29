// SPDX-License-Identifier: GPL-3.0-or-later

#include "pa_tower_plan.h"

#include "max_flow.h"

#include <spdlog/fmt/fmt.h>

#include <algorithm>
#include <cmath>

namespace helix::pa {

namespace {

// The generator's fixed geometry (pa_test.py).
constexpr float kFirstLayerWidthMultiplier = 1.2f;
constexpr float kSlowNotchMm = 10.0f;
constexpr float kVerySlowSegMm = 0.2f;
constexpr float kSeamGapRatio = 0.1f;
constexpr float kSeamExtraWipeRatio = 1.1f;
constexpr float kDwellSeconds = 0.040f; ///< G4 P40, twice per perimeter
/// The slowest fast velocity that leaves whole-mm/s room for slow < medium < fast.
constexpr float kMinFastMmS = 3.0f;

/// Path length at each speed the generator uses.
struct Lengths {
    double slow = 0.0;
    double medium = 0.0;
    double fast = 0.0;
    double scv = 0.0;
    double dwell_s = 0.0;
};

void add_brim(Lengths& l, const PaTestConfig& c, float nozzle, float inner_x, float inner_y) {
    const float width = nozzle * kFirstLayerWidthMultiplier;
    double bx = 0.5 * inner_x + c.brim_width_mm;
    double by = 0.5 * inner_y + c.brim_width_mm;
    while (bx > 0.5 * (inner_x - width)) {
        const double nbx = bx - width;
        l.slow += 2.0 * by + 2.0 * bx + 2.0 * by + (bx + nbx);
        bx = nbx;
        by -= width;
    }
    l.slow += 2.0 * by + bx;
}

void add_layer(Lengths& l, const PaTestConfig& c, float nozzle, float inner_x, float inner_y) {
    const double xs = c.size_x_mm / 3.0;
    const double fast_notch = c.size_y_mm - 2.0 * kSlowNotchMm;
    double px = 0.5 * inner_x;
    double py = 0.5 * inner_y;
    l.slow += c.layer_height_mm; // the Z move
    for (int i = 0; i < c.perimeters; ++i) {
        l.fast += xs + (px - xs) + (xs - 0.5 * kSlowNotchMm) * 2.0 + (px - xs - kVerySlowSegMm) +
                  (py - 0.5 * fast_notch) * 2.0 + (xs - nozzle * kSeamGapRatio);
        l.medium += (px - xs) * 2.0 + (py - 0.5 * kSlowNotchMm) * 2.0 + fast_notch;
        l.slow += (kSlowNotchMm - kVerySlowSegMm) + kSlowNotchMm;
        l.scv += 2.0 * kVerySlowSegMm;
        l.dwell_s += 2.0 * kDwellSeconds;
        if (i < c.perimeters - 1) {
            l.fast += nozzle * kSeamGapRatio + nozzle; // to the next perimeter's start
            px += nozzle;
            py += nozzle;
        } else {
            l.fast += nozzle * (kSeamGapRatio + kSeamExtraWipeRatio); // the seam wipe
        }
    }
    // Back to the first perimeter's start for the next layer.
    l.fast += nozzle * kSeamExtraWipeRatio + nozzle * (c.perimeters - 1);
}

int layer_count(const PaTestConfig& c) {
    if (c.layer_height_mm <= 0.0f)
        return 0;
    int n = 0;
    for (double z = c.first_layer_height_mm + c.layer_height_mm; z < c.height_mm - 1e-8;
         z += c.layer_height_mm) {
        ++n;
    }
    return n;
}

float fast_flow(const PaTestConfig& c, float nozzle) {
    return max_flow::volumetric_flow(c.fast_velocity_mm_s, c.layer_height_mm, nozzle);
}

} // namespace

int tower_seconds(const PaTestConfig& c, float nozzle, float scv_mm_s) {
    if (nozzle <= 0.0f || c.slow_velocity_mm_s <= 0.0f || c.medium_velocity_mm_s <= 0.0f ||
        c.fast_velocity_mm_s <= 0.0f) {
        return 0;
    }
    const float inner_x = c.size_x_mm - 2.0f * nozzle * static_cast<float>(c.perimeters);
    const float inner_y = c.size_y_mm - 2.0f * nozzle * static_cast<float>(c.perimeters);
    Lengths brim;
    add_brim(brim, c, nozzle, inner_x, inner_y);
    Lengths layer;
    add_layer(layer, c, nozzle, inner_x, inner_y);
    const double scv = scv_mm_s > 0.0f ? scv_mm_s : 5.0;
    const double per_layer = layer.slow / c.slow_velocity_mm_s +
                             layer.medium / c.medium_velocity_mm_s +
                             layer.fast / c.fast_velocity_mm_s + layer.scv / scv + layer.dwell_s;
    const double total = brim.slow / c.slow_velocity_mm_s + per_layer * layer_count(c);
    return static_cast<int>(std::lround(total));
}

TowerPlan plan_tower(const PaTestConfig& cfg, float nozzle_mm, float limit_mm3_s,
                     float max_velocity_mm_s, float scv_mm_s) {
    TowerPlan plan;
    plan.config = cfg;
    plan.config_flow_mm3_s = fast_flow(cfg, nozzle_mm);
    plan.config_over_limit = limit_mm3_s > 0.0f && plan.config_flow_mm3_s > limit_mm3_s;
    if (limit_mm3_s > 0.0f && nozzle_mm > 0.0f) {
        // Whole mm/s, rounded down so the flow stays within the limit.
        float fast = max_flow::whole_speed_for_flow(limit_mm3_s, cfg.layer_height_mm, nozzle_mm);
        // An unreported max_velocity is no licence to go faster than the config.
        fast = std::min(fast, max_velocity_mm_s > 0.0f ? std::floor(max_velocity_mm_s)
                                                       : cfg.fast_velocity_mm_s);
        if (fast >= kMinFastMmS && fast != cfg.fast_velocity_mm_s) {
            PaTestConfig& c = plan.config;
            c.fast_velocity_mm_s = fast;
            if (fast <= cfg.medium_velocity_mm_s && cfg.fast_velocity_mm_s > 0.0f) {
                const float scale = fast / cfg.fast_velocity_mm_s;
                c.medium_velocity_mm_s = std::floor(cfg.medium_velocity_mm_s * scale);
                c.slow_velocity_mm_s = std::floor(cfg.slow_velocity_mm_s * scale);
                // Whole mm/s can collapse a narrow ratio: keep slow < medium < fast.
                c.medium_velocity_mm_s = std::min(c.medium_velocity_mm_s, fast - 1.0f);
                c.slow_velocity_mm_s =
                    std::max(1.0f, std::min(c.slow_velocity_mm_s, c.medium_velocity_mm_s - 1.0f));
            }
            plan.changed = true;
        }
    }
    plan.flow_mm3_s = fast_flow(plan.config, nozzle_mm);
    plan.seconds = tower_seconds(plan.config, nozzle_mm, scv_mm_s);
    return plan;
}

std::string tower_velocity_params(const TowerPlan& plan) {
    if (!plan.changed)
        return {};
    // All three: the firmware checks each against the one below it, so a fast
    // velocity under the config's medium needs the lowered medium and slow too.
    const PaTestConfig& c = plan.config;
    return fmt::format(" SLOW_VELOCITY={:.0f} MEDIUM_VELOCITY={:.0f} FAST_VELOCITY={:.0f}",
                       c.slow_velocity_mm_s, c.medium_velocity_mm_s, c.fast_velocity_mm_s);
}

} // namespace helix::pa
