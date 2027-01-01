// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "start_estimator.h"

#include "core/temperature_units.h"
#include "print_time_model.h"
#include "printer_state.h"
#include "temperature_rules.h"
#include "thermal_rate_model.h"

#include <spdlog/spdlog.h>

#include <algorithm>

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

int StartEstimator::seconds(PrinterState& state, float nozzle_target, float bed_target,
                            PreprintWindow window, const PreprintPhaseOverrides& overrides) {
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

    const int estimate_s = static_cast<int>(predictor_.estimate(heating, overrides).total_seconds);
    spdlog::trace("[StartEstimator] {}s (nozzle {:.0f}->{:.0f}C, bed {:.0f}->{:.0f}C, {} starts)",
                  estimate_s, nozzle_temp, nozzle_target, bed_temp, bed_target,
                  predictor_.get_entries().size());
    return estimate_s;
}

} // namespace helix
