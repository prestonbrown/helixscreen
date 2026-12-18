// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ams_path_sensors.h"

#include <algorithm>

namespace helix {

PathSegment path_sensor_segment(PathSensorPlace place) {
    switch (place) {
    case PathSensorPlace::LaneEntry:
        return PathSegment::PREP;
    case PathSensorPlace::LaneExit:
        return PathSegment::LANE;
    case PathSensorPlace::HubOutput:
        return PathSegment::OUTPUT;
    case PathSensorPlace::ExtruderEntry:
    case PathSensorPlace::Toolhead:
        return PathSegment::TOOLHEAD;
    case PathSensorPlace::ToolEnd:
        return PathSegment::NOZZLE;
    }
    return PathSegment::NONE;
}

std::vector<PathSensor> route_sensors(const std::vector<PathSensor>& all, int slot, int unit) {
    std::vector<PathSensor> route;
    for (const PathSensor& s : all) {
        const bool own_lane = s.slot >= 0 && s.slot == slot;
        const bool shared = s.slot < 0 && s.shared_route && (s.unit < 0 || s.unit == unit);
        if (own_lane || shared) {
            route.push_back(s);
        }
    }
    std::stable_sort(route.begin(), route.end(), [](const PathSensor& a, const PathSensor& b) {
        return static_cast<int>(a.place) < static_cast<int>(b.place);
    });
    return route;
}

namespace {

bool reads(const PathSensor& s) {
    return s.state == PathSensorState::Triggered || s.state == PathSensorState::Empty;
}

PathSegment segment_before(PathSegment seg) {
    const int v = static_cast<int>(seg);
    return v <= static_cast<int>(PathSegment::NONE) ? PathSegment::NONE
                                                    : static_cast<PathSegment>(v - 1);
}

} // namespace

PathTruth classify_path_truth(PathSegment tracked, const std::vector<PathSensor>& route, bool busy,
                              uint32_t conflict_age_ms, uint32_t idle_age_ms) {
    PathTruth out;

    int furthest_triggered = -1;
    for (int i = 0; i < static_cast<int>(route.size()); ++i) {
        if (route[static_cast<size_t>(i)].state == PathSensorState::Triggered) {
            furthest_triggered = i;
        }
    }
    int first_empty_after = -1;
    for (int i = furthest_triggered + 1; i < static_cast<int>(route.size()); ++i) {
        if (route[static_cast<size_t>(i)].state == PathSensorState::Empty) {
            first_empty_after = i;
            break;
        }
    }

    const PathSegment lo =
        furthest_triggered >= 0
            ? path_sensor_segment(route[static_cast<size_t>(furthest_triggered)].place)
            : PathSegment::NONE;
    PathSegment drawn = tracked;
    if (first_empty_after >= 0) {
        const PathSegment hi = segment_before(
            path_sensor_segment(route[static_cast<size_t>(first_empty_after)].place));
        drawn = std::min(drawn, hi);
    }
    drawn = std::max(drawn, lo);
    out.drawn = drawn;

    // The most downstream sensor whose reading disagrees with the tracked position. An empty
    // sensor upstream of one that reads filament is the strand's tail, never a conflict.
    for (int i = static_cast<int>(route.size()) - 1; i >= 0; --i) {
        const PathSensor& s = route[static_cast<size_t>(i)];
        if (!s.expected || !reads(s)) {
            continue;
        }
        const bool triggered = s.state == PathSensorState::Triggered;
        if (*s.expected && !triggered && i > furthest_triggered) {
            out.conflict = PathConflict::TrackedPastEmpty;
        } else if (!*s.expected && triggered) {
            out.conflict = PathConflict::SeenBeyondTracked;
        } else {
            continue;
        }
        out.conflict_sensor = i;
        break;
    }

    if (out.conflict != PathConflict::None) {
        const bool outlasted_busy = conflict_age_ms >= kPathConflictBusyHoldMs;
        const bool settled_idle = !busy && idle_age_ms >= kPathConflictIdleSettleMs &&
                                  conflict_age_ms >= kPathConflictIdleSettleMs;
        out.conflict_shown = outlasted_busy || settled_idle;
    }
    return out;
}

PathTruth PathTruthTracker::update(PathSegment tracked, const std::vector<PathSensor>& route,
                                   bool busy, uint32_t now_ms) {
    if (busy) {
        busy_ = true;
    } else if (busy_ || !idle_seen_) {
        busy_ = false;
        idle_seen_ = true;
        idle_since_ms_ = now_ms;
    }

    // Find the raw conflict first, ages zero, to know which one is being timed.
    const PathTruth raw = classify_path_truth(tracked, route, busy, 0, 0);
    std::string id;
    if (raw.conflict != PathConflict::None) {
        id = route[static_cast<size_t>(raw.conflict_sensor)].id;
    }
    if (raw.conflict != conflict_ || id != conflict_id_) {
        conflict_ = raw.conflict;
        conflict_id_ = id;
        conflict_since_ms_ = now_ms;
    }

    const uint32_t conflict_age = now_ms - conflict_since_ms_;
    const uint32_t idle_age = busy ? 0 : now_ms - idle_since_ms_;
    PathTruth truth = classify_path_truth(tracked, route, busy, conflict_age, idle_age);

    recheck_at_ms_.reset();
    if (truth.conflict != PathConflict::None && !truth.conflict_shown) {
        uint32_t at = conflict_since_ms_ + kPathConflictBusyHoldMs;
        if (!busy) {
            at = std::min(at,
                          std::max(conflict_since_ms_, idle_since_ms_) + kPathConflictIdleSettleMs);
        }
        recheck_at_ms_ = at;
    }
    return truth;
}

PathSensorMarks path_sensor_marks(const std::vector<PathSensor>& route, const PathTruth& truth) {
    PathSensorMarks marks;
    for (const PathSensor& s : route) {
        const PathSegment seg = path_sensor_segment(s.place);
        const uint8_t bit = static_cast<uint8_t>(1u << static_cast<unsigned>(seg));
        if (s.state == PathSensorState::Disabled) {
            marks.disabled |= bit;
        } else {
            marks.disabled &= static_cast<uint8_t>(~bit);
        }
        if (s.homing_target) {
            marks.homing = seg;
        }
    }
    if (truth.conflict_shown && truth.conflict_sensor >= 0 &&
        truth.conflict_sensor < static_cast<int>(route.size())) {
        marks.conflict =
            path_sensor_segment(route[static_cast<size_t>(truth.conflict_sensor)].place);
    }
    return marks;
}

} // namespace helix
