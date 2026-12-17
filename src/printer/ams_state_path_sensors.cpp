// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file ams_state_path_sensors.cpp
 * @brief AmsState's copy of the backend's path sensors and the active lane's verdict on them
 */

#include "ams_path_sensors.h"
#include "ams_state.h"

#include <spdlog/spdlog.h>

namespace helix {

void AmsState::sync_path_sensors(AmsBackend* backend, const AmsSystemInfo& info) {
    const IPathSensors* sensors = backend ? backend->as<IPathSensors>() : nullptr;
    std::vector<PathSensor> all = sensors ? sensors->path_sensors() : std::vector<PathSensor>{};

    // The active lane's route, judged against the tracked segment. A lane is judged only while
    // one is selected: the bypass and an unknown gate have no route of sensors to read.
    const int slot = info.current_slot;
    std::vector<PathSensor> route;
    PathTruth truth;
    if (slot >= 0 && !all.empty()) {
        const AmsUnit* unit = info.unit_for_slot(slot);
        route = route_sensors(all, slot, unit ? unit->unit_index : -1);
        const bool busy = ams_action_holds_system(info.action);
        truth =
            path_truth_tracker_.update(backend->get_filament_segment(), route, busy, lv_tick_get());
    } else {
        path_truth_tracker_ = PathTruthTracker{};
    }

    const bool changed = all != path_sensors_ || route != path_truth_route_ ||
                         slot != path_truth_slot_ || truth.drawn != path_truth_.drawn ||
                         truth.conflict != path_truth_.conflict ||
                         truth.conflict_sensor != path_truth_.conflict_sensor ||
                         truth.conflict_shown != path_truth_.conflict_shown;
    if (truth.conflict_shown && !path_truth_.conflict_shown) {
        spdlog::warn("[AMS State] Sensor {} contradicts the tracked position ({})",
                     route[static_cast<size_t>(truth.conflict_sensor)].id,
                     truth.conflict == PathConflict::TrackedPastEmpty
                         ? "tracked past it, reads empty"
                         : "reads filament short of the tracked position");
    }
    path_sensors_ = std::move(all);
    path_truth_route_ = std::move(route);
    path_truth_ = truth;
    path_truth_slot_ = slot;

    lv_subject_set_int(&ams_path_sensor_count_, static_cast<int>(path_sensors_.size()));
    lv_subject_set_int(&ams_path_sensor_conflict_, path_truth_.conflict_shown ? 1 : 0);
    if (changed) {
        lv_subject_set_int(&ams_path_sensors_version_,
                           lv_subject_get_int(&ams_path_sensors_version_) + 1);
    }

    // A conflict still inside its window shows without another status frame to wake us.
    path_truth_recheck_timer_.reset();
    const auto recheck = path_truth_tracker_.recheck_at_ms();
    if (recheck && lv_is_initialized()) {
        const uint32_t now = lv_tick_get();
        const uint32_t delay = *recheck > now ? *recheck - now : 1;
        lv_timer_t* timer = lv_timer_create(
            [](lv_timer_t*) {
                AmsState& self = AmsState::instance();
                self.path_truth_recheck_timer_.reset();
                if (AmsBackend* b = self.get_backend()) {
                    self.sync_path_sensors(b, *self.read_system_info());
                }
            },
            delay, nullptr);
        lv_timer_set_repeat_count(timer, 1);
        path_truth_recheck_timer_.reset(timer);
    }
}

AmsError AmsState::set_path_sensor_enabled(const std::string& id, bool enabled) {
    AmsBackend* backend = get_backend();
    IPathSensors* sensors = backend ? backend->as<IPathSensors>() : nullptr;
    if (!sensors) {
        return AmsErrorHelper::not_supported("path sensors");
    }
    return sensors->set_path_sensor_enabled(id, enabled);
}

} // namespace helix
