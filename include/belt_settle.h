// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <string>

/**
 * @file belt_settle.h
 * @brief Settling laps before a belt sweep
 *
 * After a tensioner turn the change stays mostly in the span beside the
 * tensioner until the gantry runs the belt loop through. Every sweep that can
 * follow a belt change runs these laps first (#1736). Pure: no LVGL, no I/O.
 */

namespace helix::calibration {

namespace belt_settle {
inline constexpr int kLaps = 3;
inline constexpr float kInsetMinMm = 20.0f; ///< laps stay at least this far inside the limits
inline constexpr float kInsetSpanFraction = 0.07f; ///< ...or this share of the axis span, if larger
/// With several tools, the laps keep to the central half of each axis: parked
/// tools and their docks sit inside the travel.
inline constexpr float kMultiToolInsetSpanFraction = 0.25f;
inline constexpr float kSpeedMaxMmS = 300.0f;
inline constexpr float kSpeedVelocityFraction = 0.6f; ///< of toolhead max_velocity
inline constexpr float kMinSideMm = 20.0f; ///< a shorter lap side cannot run the belt loop
/// Front clearance an AWD printer gets when the user has not chosen one: its
/// front motors sit by the front frame, inside the travel (#2327).
inline constexpr float kAwdFrontClearanceMm = 50.0f;
inline constexpr int kFrontClearanceMaxMm = 150; ///< the largest clearance a user can choose
inline constexpr uint32_t kMinTimeoutMs = 60000;
inline constexpr float kTimeoutFactor = 4.0f;                  ///< of the planned duration
inline constexpr const char* kStateName = "helix_belt_settle"; ///< SAVE_GCODE_STATE NAME=
} // namespace belt_settle

/// An XY rectangle in machine coordinates.
struct BeltSettleArea {
    float x_min = 0.0f;
    float x_max = 0.0f;
    float y_min = 0.0f;
    float y_max = 0.0f;
};

struct BeltSettleInputs {
    /// toolhead axis_minimum / axis_maximum, machine coordinates
    float x_min = 0.0f;
    float x_max = 0.0f;
    float y_min = 0.0f;
    float y_max = 0.0f;
    bool has_xy_limits = false;
    /// [resonance_tester] probe point (x, y, z), machine coordinates
    std::optional<std::array<float, 3>> probe_point;
    /// gcode_move.homing_origin: a G-code coordinate is machine minus origin
    float origin_x = 0.0f;
    float origin_y = 0.0f;
    float origin_z = 0.0f;
    float max_velocity_mm_s = 0.0f; ///< toolhead max_velocity; 0 when not yet reported
    int tool_count = 1;             ///< physical toolheads; docks are in the travel past one
    int laps = belt_settle::kLaps;  ///< rectangles to run; at least one
    /// [bed_mesh] mesh_min/mesh_max, machine coordinates: the laps stay over
    /// the probed plate. nullopt when the config declares none.
    std::optional<BeltSettleArea> plate;
    /// The laps keep at least this far behind y_min (machine); see
    /// belt_front_clearance_mm().
    float front_clearance_mm = 0.0f;
};

/// The front clearance the laps keep: the user's choice when they made one
/// (`setting_mm` > 0), else kAwdFrontClearanceMm on an AWD printer, else none.
[[nodiscard]] float belt_front_clearance_mm(int setting_mm, bool awd);

enum class BeltSettleRefusal {
    NONE,
    NO_AXIS_LIMITS,
    NO_PROBE_POINT,
    NO_VELOCITY,
    SPAN_TOO_SMALL, ///< a lap side would be under belt_settle::kMinSideMm
};

struct BeltSettlePlan {
    BeltSettleRefusal refusal = BeltSettleRefusal::NONE;
    /// One script: SAVE_GCODE_STATE, G90, Z to the probe height, `laps`
    /// rectangles, back to the probe point's X/Y, M400, RESTORE_GCODE_STATE.
    /// Empty when refused.
    std::string gcode;
    float speed_mm_s = 0.0f;
    float inset_x_mm = 0.0f;
    float inset_y_mm = 0.0f;
    BeltSettleArea lap_area; ///< the rectangle the laps run, machine coordinates
    float seconds = 0.0f;    ///< XY path length over speed; the approach move is not counted
    uint32_t timeout_ms = 0; ///< max(kMinTimeoutMs, kTimeoutFactor x seconds)
};

[[nodiscard]] BeltSettlePlan plan_belt_settle(const BeltSettleInputs& in);

} // namespace helix::calibration
