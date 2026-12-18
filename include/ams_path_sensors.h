// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file ams_path_sensors.h
 * @brief The sensors on the filament path, and what the drawn path may show given their readings
 *
 * Sensors are ground truth for the drawn filament. A backend publishes every presence sensor
 * on its path through IPathSensors (reached with AmsBackend::as<IPathSensors>()); the path
 * canvas and the sensors readout read only this model. classify_path_truth() decides how far
 * a lane's filament is drawn and which sensor, if any, contradicts the backend's tracked
 * position.
 */

#pragma once

#include "ams_error.h"
#include "ams_types.h"

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace helix {

/// What a path sensor reads now.
enum class PathSensorState : uint8_t {
    Unknown,   ///< fitted, no reading yet
    Empty,     ///< enabled, reads no filament
    Triggered, ///< enabled, reads filament
    Disabled,  ///< fitted but switched off: its reading means nothing
};

/// Where a sensor stands on the path, in path order, upstream first.
enum class PathSensorPlace : uint8_t {
    LaneEntry,     ///< per lane: Happy Hare mmu_entry (v3 mmu_pre_gate), AFC prep
    LaneExit,      ///< per lane: Happy Hare mmu_exit (v3 mmu_gear), AFC load
    HubOutput,     ///< per unit: Happy Hare mmu_shared_exit (v3 mmu_gate), AFC hub
    ExtruderEntry, ///< per toolhead: Happy Hare extruder, AFC tool_start
    Toolhead,      ///< per toolhead: Happy Hare toolhead (past the extruder gears)
    ToolEnd,       ///< per toolhead: AFC tool_end
};

/// The segment a reading at @p place proves the filament has reached.
[[nodiscard]] PathSegment path_sensor_segment(PathSensorPlace place);

/// One presence sensor on the filament path, as a backend publishes it.
struct PathSensor {
    std::string id; ///< the backend's own name for it; what set_path_sensor_enabled() takes
    PathSensorPlace place = PathSensorPlace::LaneEntry;
    int slot = -1; ///< global slot of a per-lane sensor; -1 for a shared one
    int unit = -1; ///< unit it belongs to; -1 for one every unit shares
    PathSensorState state = PathSensorState::Unknown;
    /// What the backend's tracked position says this sensor should read: nullopt where the
    /// backend's position says nothing about it (or is itself read from the sensors).
    std::optional<bool> expected;
    /// A shared sensor every lane of its unit passes. False for one only some lanes reach (one
    /// toolhead of several): listed, but on no lane's route.
    bool shared_route = true;
    bool can_toggle = false;    ///< set_path_sensor_enabled() works on it
    bool homing_target = false; ///< a homing move is seeking this sensor now

    bool operator==(const PathSensor& o) const {
        return id == o.id && place == o.place && slot == o.slot && unit == o.unit &&
               state == o.state && expected == o.expected && shared_route == o.shared_route &&
               can_toggle == o.can_toggle && homing_target == o.homing_target;
    }
    bool operator!=(const PathSensor& o) const {
        return !(*this == o);
    }
};

/// A filament system that reads presence sensors along its path.
class IPathSensors {
  public:
    /// Every path sensor, in path order (per-lane sensors by slot, then the shared ones).
    [[nodiscard]] virtual std::vector<PathSensor> path_sensors() const = 0;

    /// Enable or disable one sensor (PathSensor::can_toggle), persistently where the
    /// firmware keeps it. Sends the command; the new state arrives with the next status.
    virtual AmsError set_path_sensor_enabled(const std::string& id, bool enabled) = 0;

  protected:
    ~IPathSensors() = default;
};

/// How a sensor contradicts the tracked position.
enum class PathConflict : uint8_t {
    None,
    TrackedPastEmpty,  ///< the position says filament is here, the sensor reads none
    SeenBeyondTracked, ///< the sensor reads filament the position says has not got here
};

/// What one lane's route shows once its sensors have had their say.
struct PathTruth {
    PathSegment drawn = PathSegment::NONE; ///< how far to draw the filament
    int conflict_sensor = -1;              ///< index into the route, -1 for none
    PathConflict conflict = PathConflict::None;
    bool conflict_shown = false; ///< the conflict has outlasted its transient window
};

/// How long a conflict must hold before it is shown, by whether the system is busy.
inline constexpr uint32_t kPathConflictIdleSettleMs = 2000;
inline constexpr uint32_t kPathConflictBusyHoldMs = 15000;

/// The sensors on @p slot's route, in path order: its own lane sensors, its unit's hub
/// sensor, then the toolhead's (shared ones with shared_route). @p unit is the slot's unit.
[[nodiscard]] std::vector<PathSensor> route_sensors(const std::vector<PathSensor>& all, int slot,
                                                    int unit);

/**
 * @brief The drawn extent of a lane's filament and the sensor contradicting its tracked position
 *
 * - The tip is drawn at least to the furthest Triggered sensor, and short of the first
 *   Empty sensor downstream of it; between those bounds it follows @p tracked.
 * - Disabled and Unknown sensors bound nothing and contradict nothing.
 * - An Empty sensor upstream of a Triggered one is the strand's tail (a runout), not a bound.
 * - A conflict is a sensor whose reading disagrees with its `expected`; the most downstream
 *   one is reported.
 * - It is shown once it has held (@p conflict_age_ms) kPathConflictBusyHoldMs, or, not @p busy,
 *   once both it and idle (@p idle_age_ms) have held kPathConflictIdleSettleMs. A load or
 *   unload flips a sensor before the tracked position catches up; the window hides that.
 */
[[nodiscard]] PathTruth classify_path_truth(PathSegment tracked,
                                            const std::vector<PathSensor>& route, bool busy,
                                            uint32_t conflict_age_ms, uint32_t idle_age_ms);

/**
 * @brief The clock behind classify_path_truth(): how long the current conflict and idle have held
 *
 * A conflict is the same one while the same sensor disagrees the same way; any update in which
 * it is gone, or another takes its place, restarts its clock. The idle clock starts when an
 * update first finds the system not busy.
 */
/// What a lane's drawing shows of its route's sensors, one per band: bit (1 << segment) of
/// `disabled` for a band whose sensor is switched off, the band of a shown conflict, the band
/// a homing move seeks. Where two sensors share a band (extruder entry and toolhead), the
/// downstream one speaks for it.
struct PathSensorMarks {
    uint8_t disabled = 0;
    PathSegment conflict = PathSegment::NONE;
    PathSegment homing = PathSegment::NONE;
    bool operator==(const PathSensorMarks& o) const {
        return disabled == o.disabled && conflict == o.conflict && homing == o.homing;
    }
};
[[nodiscard]] PathSensorMarks path_sensor_marks(const std::vector<PathSensor>& route,
                                                const PathTruth& truth);

class PathTruthTracker {
  public:
    PathTruth update(PathSegment tracked, const std::vector<PathSensor>& route, bool busy,
                     uint32_t now_ms);
    /// When a pending conflict crosses its window and update() must run again, or nullopt.
    [[nodiscard]] std::optional<uint32_t> recheck_at_ms() const {
        return recheck_at_ms_;
    }

  private:
    std::string conflict_id_;
    PathConflict conflict_ = PathConflict::None;
    uint32_t conflict_since_ms_ = 0;
    bool busy_ = false;
    bool idle_seen_ = false;
    uint32_t idle_since_ms_ = 0;
    std::optional<uint32_t> recheck_at_ms_;
};

} // namespace helix
