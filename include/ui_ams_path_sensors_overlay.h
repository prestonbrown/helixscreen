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

/// Where @p sensor sits on the path, translated, with its lane's noun: "Gate 2 exit", "Toolhead".
[[nodiscard]] std::string path_sensor_place(const PathSensor& sensor);

/// One row per sensor, in the order given: titled by place, the firmware's name beneath, what it
/// reads, and its switch. The sensor whose id is @p conflict_id is drawn in the warning style.
[[nodiscard]] std::vector<sensors::SensorRowView>
path_sensor_rows(const std::vector<PathSensor>& sensors, const std::string& conflict_id);

struct PathSensorCounts {
    size_t total = 0;
    size_t disabled = 0;
};
[[nodiscard]] PathSensorCounts path_sensor_counts(const std::vector<PathSensor>& sensors);

/// The device operations page's Sensors summary of path_sensor_counts(): "6 sensors · 1 disabled".
[[nodiscard]] std::string path_sensors_summary(const std::vector<PathSensor>& sensors);

class AmsPathSensorsOverlay : public OverlayBase {
  public:
    ~AmsPathSensorsOverlay() override;

    void register_callbacks() override;
    /// The rows and the conflict line.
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

    /// Refill the rows and the conflict line from AmsState.
    void refresh();

    /// The rows (tests).
    [[nodiscard]] settings::SensorRows* rows() const {
        return rows_.get();
    }

  protected:
    void on_deactivating(DeactivateReason reason) override;

  private:
    class Rows;

    std::unique_ptr<settings::SensorRows> rows_;
    helix::Subject conflict_text_{};
    char conflict_text_buf_[192] = {};
    helix::Subject help_open_{}; ///< the (i)'s explanation is shown
    ObserverGuard version_observer_;
    /// Declared after the subjects it deinits.
    SubjectManager subjects_;
};

inline AmsPathSensorsOverlay& get_ams_path_sensors_overlay() {
    return lazy_global<AmsPathSensorsOverlay>("AmsPathSensorsOverlay");
}

} // namespace helix::ui
