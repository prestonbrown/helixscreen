// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file ui_ams_path_sensors_overlay.h
 * @brief The filament path's sensors: what each reads now, with a switch where the
 *        firmware lets one be turned off
 *
 * Lists AmsState::path_sensors() as sensor_row rows (section "ams_path"). Opened from the
 * device operations page's Sensors row and from the "!" the path drawing puts beside a
 * sensor that contradicts the tracked position.
 *
 * @threading Main thread only
 */

#pragma once

#include "ui_sensor_rows.h"

#include "core/observer_guard.h"
#include "core/static_panel_registry.h"
#include "core/subject.h"
#include "overlay_base.h"
#include "sensor_manager.h"
#include "subject_managed_panel.h"

#include <memory>
#include <string>
#include <vector>

namespace helix {
struct PathSensor;
struct PathTruth;
} // namespace helix

namespace helix::ui {

/// The row a path sensor shows: its id, where it sits, what it reads, and its switch.
/// @p is_conflict marks the sensor path_truth() names; @p lane_label names its lane
/// ("Gate 2"), empty for a shared sensor.
[[nodiscard]] sensors::SensorRowView path_sensor_row(const PathSensor& sensor, bool is_conflict,
                                                     const std::string& lane_label);

/// The device operations page's Sensors summary: "6 sensors · 1 disabled".
[[nodiscard]] std::string path_sensors_summary(const std::vector<PathSensor>& sensors);

class AmsPathSensorsOverlay : public OverlayBase {
  public:
    ~AmsPathSensorsOverlay() override;

    void register_callbacks() override;
    /// The rows, the device operations summary and the conflict line.
    void init_subjects() override;

    const char* get_name() const override {
        return "Path Sensors";
    }
    const char* xml_component() const override {
        return "ams_path_sensors_overlay";
    }
    bool destroy_on_close() const override {
        return true;
    }

    lv_obj_t* create(lv_obj_t* parent) override;
    void on_activate() override;

    /// Refill the rows, the summary and the conflict line from AmsState.
    void refresh();
    /// Refill only the summary the device operations page shows.
    void refresh_summary();

    /// The rows (tests).
    [[nodiscard]] settings::SensorRows* rows() const {
        return rows_.get();
    }

  protected:
    void on_deactivating(DeactivateReason reason) override;

  private:
    class Rows;

    std::unique_ptr<settings::SensorRows> rows_;
    helix::Subject summary_{};
    char summary_buf_[96] = {};
    helix::Subject conflict_text_{};
    char conflict_text_buf_[192] = {};
    ObserverGuard version_observer_;
    /// Declared after the subjects it deinits.
    SubjectManager subjects_;
};

inline AmsPathSensorsOverlay& get_ams_path_sensors_overlay() {
    return lazy_global<AmsPathSensorsOverlay>("AmsPathSensorsOverlay");
}

} // namespace helix::ui
