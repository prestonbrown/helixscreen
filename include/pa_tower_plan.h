// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// The firmware pressure advance tower ([pa_test], PRINT_PA_TOWER): its knobs,
// how long it prints, and the FAST_VELOCITY that keeps its flow within the
// hotend's limit. The geometry and defaults mirror the firmware's tower
// generator (Kalico klippy/extras/pa_test.py), which extrudes every wall line
// as wide as the nozzle, so its flow is speed x layer height x nozzle.

#include <optional>
#include <string>

namespace helix::pa {

/// [pa_test] as the tower prints it. Each default is the firmware's own.
struct PaTestConfig {
    float size_x_mm = 50.0f;
    float size_y_mm = 40.0f;
    float height_mm = 50.0f;
    float layer_height_mm = 0.2f;
    float first_layer_height_mm = 0.2f;
    int perimeters = 2;
    float brim_width_mm = 10.0f;
    float slow_velocity_mm_s = 25.0f;
    float medium_velocity_mm_s = 50.0f;
    float fast_velocity_mm_s = 80.0f;
};

/// Seconds the tower prints for @p cfg on a @p nozzle_mm nozzle, heat-up
/// excluded: every move at its commanded speed (acceleration ignored, so a
/// lower bound) plus the generator's dwells. @p scv_mm_s is the toolhead's
/// square_corner_velocity, which the generator uses for its notch tips.
[[nodiscard]] int tower_seconds(const PaTestConfig& cfg, float nozzle_mm, float scv_mm_s = 5.0f);

/// What the tower prints with under a flow limit.
struct TowerPlan {
    PaTestConfig config;            ///< the knobs to send (only the velocities change)
    float flow_mm3_s = 0.0f;        ///< the fast sections' flow with those knobs
    float config_flow_mm3_s = 0.0f; ///< the fast sections' flow with the config's own knobs
    bool config_over_limit = false; ///< the config's own fast flow exceeds the limit
    bool changed = false;           ///< the velocities differ from the config's
    int seconds = 0;                ///< tower_seconds() of @c config
};

/// The velocities that keep the tower's fast sections within @p limit_mm3_s
/// (0 = unknown: the config stands). FAST_VELOCITY becomes the speed the
/// limit allows, never above @p max_velocity_mm_s, nor above the config's own
/// while @p max_velocity_mm_s is unknown (0). Where that is not above the
/// config's medium velocity, the medium and slow velocities scale down with it,
/// keeping the config's ratios, since the firmware wants slow < medium < fast.
/// A limit too low for that (under 3 mm/s) leaves the config's velocities, and
/// config_over_limit still says so. Pure.
[[nodiscard]] TowerPlan plan_tower(const PaTestConfig& cfg, float nozzle_mm, float limit_mm3_s,
                                   float max_velocity_mm_s, float scv_mm_s = 5.0f);

/// The PRINT_PA_TOWER parameters that carry @p plan's velocities, each with a
/// leading space ("" when the config's stand).
[[nodiscard]] std::string tower_velocity_params(const TowerPlan& plan);

} // namespace helix::pa
