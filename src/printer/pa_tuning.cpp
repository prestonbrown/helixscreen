// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "pa_tuning.h"

#include "json_utils.h"

#include <spdlog/fmt/fmt.h>

#include <algorithm>
#include <cmath>

#include "hv/json.hpp"

namespace helix::pa {

float clamp_k(float k) {
    if (!std::isfinite(k)) {
        return kMinK;
    }
    return std::clamp(k, kMinK, kMaxK);
}

std::string format_k(float k) {
    return fmt::format("{:.4f}", k);
}

std::string set_pa_gcode(const std::string& extruder, float k) {
    return fmt::format("SET_PRESSURE_ADVANCE EXTRUDER={} ADVANCE={}", extruder,
                       format_k(clamp_k(k)));
}

std::string measured_source(const std::string& provider_id) {
    return "measured:" + provider_id;
}

nlohmann::json merge_moonraker_record(const nlohmann::json& existing, const SavedK& saved) {
    nlohmann::json out = existing.is_object() ? existing : nlohmann::json::object();
    nlohmann::json entry = {{"k", std::round(saved.k * 10000.0f) / 10000.0},
                            {"extruder", saved.extruder},
                            {"material", saved.material},
                            {"nozzle_temp", saved.nozzle_temp},
                            {"spool_id", saved.spool_id},
                            {"filament_id", saved.filament_id},
                            {"filament_name", saved.filament_name},
                            {"updated", saved.updated},
                            {"source", saved.source}};
    out["version"] = 1;
    out["last"] = entry;
    if (!helix::json_util::find_object(out, "extruders")) {
        out["extruders"] = nlohmann::json::object();
    }
    if (!saved.extruder.empty()) {
        out["extruders"][saved.extruder] = entry;
    }
    if (!helix::json_util::find_object(out, "filaments")) {
        out["filaments"] = nlohmann::json::object();
    }
    if (saved.filament_id > 0) {
        out["filaments"][std::to_string(saved.filament_id)] = entry;
    }
    return out;
}

std::string extruder_for_spool(int spool_id, const std::vector<SpoolOnExtruder>& mounted,
                               const std::string& active_extruder) {
    for (const auto& m : mounted) {
        if (spool_id > 0 && m.spool_id == spool_id && !m.extruder.empty()) {
            return m.extruder;
        }
    }
    return active_extruder;
}

} // namespace helix::pa
