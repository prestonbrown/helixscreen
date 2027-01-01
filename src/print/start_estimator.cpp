// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "start_estimator.h"

#include "build_volume.h"
#include "core/temperature_units.h"
#include "gcode_parser.h"
#include "print_time_model.h"
#include "printer_state.h"
#include "temperature_rules.h"
#include "thermal_rate_model.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <cmath>

namespace helix {

std::optional<float> history_start_seconds(float bed_temp, float bed_target,
                                           PreprintWindow window) {
    if (window == PreprintWindow::HostPreStart) {
        return std::nullopt;
    }
    return active_time_model().start_seconds(
        bed_target > 0.0f ? std::optional<float>(std::max(0.0f, bed_target - bed_temp))
                          : std::nullopt);
}

std::optional<PreprintMeshPlan> adaptive_mesh_plan(const BuildVolume& volume,
                                                   const std::vector<gcode::GCodeObject>& objects) {
    const float size_x = volume.plate_x_max - volume.plate_x_min;
    const float size_y = volume.plate_y_max - volume.plate_y_min;
    if (size_x <= 0.0f || size_y <= 0.0f || volume.mesh_x_count < 3 || volume.mesh_y_count < 3) {
        return std::nullopt;
    }
    PreprintMeshPlan plan;
    plan.full = volume.mesh_x_count * volume.mesh_y_count;
    plan.adapted = plan.full;

    bool any = false;
    float lo_x = 0.0f, lo_y = 0.0f, hi_x = 0.0f, hi_y = 0.0f;
    for (const auto& object : objects) {
        for (const auto& p : object.polygon) {
            lo_x = any ? std::min(lo_x, p.x) : p.x;
            lo_y = any ? std::min(lo_y, p.y) : p.y;
            hi_x = any ? std::max(hi_x, p.x) : p.x;
            hi_y = any ? std::max(hi_y, p.y) : p.y;
            any = true;
        }
    }
    if (!any) {
        return plan;
    }
    const float margin = volume.mesh_adaptive_margin;
    const float span_x =
        std::min(hi_x + margin, volume.plate_x_max) - std::max(lo_x - margin, volume.plate_x_min);
    const float span_y =
        std::min(hi_y + margin, volume.plate_y_max) - std::max(lo_y - margin, volume.plate_y_min);
    int nx = std::max(3, static_cast<int>(std::ceil(volume.mesh_x_count * span_x / size_x)));
    int ny = std::max(3, static_cast<int>(std::ceil(volume.mesh_y_count * span_y / size_y)));
    // Klipper's bicubic mesh takes no side of 3 beside one over 6.
    if (std::max(nx, ny) > 6) {
        nx = std::max(nx, 4);
        ny = std::max(ny, 4);
    }
    plan.adapted = std::min(nx * ny, plan.full);
    return plan;
}

int StartEstimator::seconds(PrinterState& state, float nozzle_target, float bed_target,
                            PreprintWindow window, const PreprintPhaseOverrides& overrides,
                            std::optional<PreprintMeshPlan> mesh) {
    auto& temps = state.temperature_state();
    const float nozzle_temp = temperature_rules::deci_to_degrees_f(
        lv_subject_get_int(temps.get_active_extruder_temp_subject()));
    const float bed_temp =
        temperature_rules::deci_to_degrees_f(lv_subject_get_int(temps.get_bed_temp_subject()));

    auto& rates = ThermalRateManager::instance();
    PreprintHeating heating;
    heating.nozzle_seconds = rates.estimate_heating_seconds("extruder", nozzle_temp, nozzle_target);
    heating.bed_seconds = rates.estimate_heating_seconds("heater_bed", bed_temp, bed_target);
    heating.nozzle_target_known = nozzle_target > 0.0f;

    const int temp_bucket = PreprintPredictor::temp_bucket_for(bed_temp);
    if (!loaded_ || temp_bucket_ != temp_bucket || window_ != window) {
        predictor_ = PreprintPredictor{};
        predictor_.load_entries(PreprintPredictor::load_entries_from_config(), temp_bucket, window);
        temp_bucket_ = temp_bucket;
        window_ = window;
        loaded_ = true;
    }
    predictor_.set_history_total(history_start_seconds(bed_temp, bed_target, window));
    predictor_.set_mesh_plan(mesh);

    const int estimate_s = static_cast<int>(predictor_.estimate(heating, overrides).total_seconds);
    spdlog::trace("[StartEstimator] {}s (nozzle {:.0f}->{:.0f}C, bed {:.0f}->{:.0f}C, {} starts)",
                  estimate_s, nozzle_temp, nozzle_target, bed_temp, bed_target,
                  predictor_.get_entries().size());
    return estimate_s;
}

} // namespace helix
