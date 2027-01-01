// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// Pressure advance (K) values and where a result is recorded, and what the nonlinear tuner's
// towers print with. Pure: no LVGL, no network.

#include "json_fwd.h"
#include "tuning_test_print.h"

#include <string>
#include <vector>

namespace helix::pa {

/// Klipper accepts any non-negative K; this ceiling only stops a runaway
/// stepper from asking for a value no extruder can use.
inline constexpr float kMinK = 0.0f;
inline constexpr float kMaxK = 2.0f;

float clamp_k(float k);

/// K formatted the way tuning guides and slicers quote it: four decimals.
std::string format_k(float k);

/// The print_stats filename the firmware's own tower (PRINT_PA_TOWER) prints under.
inline constexpr const char* kFirmwareTowerPrintName = tuning::kFirmwarePaTowerPrintName;

using tuning::is_tuner_print;

/// The command that sets K on one extruder. smooth_time is left alone.
std::string set_pa_gcode(const std::string& extruder, float k);

enum class ExtruderKind : int { DirectDrive = 0, Bowden = 1 };

using tuning::JobEnd;
using tuning::machine_finish_lines;
using tuning::machine_ready_lines;

/// What the firmware's towers print with. The machine setup's heater is the extruder the
/// model is tuned on.
struct TestPrintParams : tuning::MachineSetup {
    float nozzle_diameter_mm = 0.4f;
    /// The most the hotend melts of @c material, mm³/s (helix::max_flow::limit_for());
    /// 0 when unknown.
    float max_flow_mm3_s = 0.0f;
    /// The limit is the head's cap rather than the material's.
    bool max_flow_is_hotend_cap = false;
};

/// Where a tuned K is published in Moonraker's database, for other clients
/// (a slicer plugin) to read. Schema: docs/devel/PRESSURE_ADVANCE_TUNING.md.
inline constexpr const char* kMoonrakerNamespace = "helix-screen";
inline constexpr const char* kMoonrakerKey = "pressure_advance";

inline constexpr const char* kSourceTuned = "tuned";

/// The `source` of a K the printer measured with `provider_id`'s procedure.
std::string measured_source(const std::string& provider_id);

/// One result, as published.
struct SavedK {
    float k = 0.0f;
    std::string extruder;
    std::string material;
    int nozzle_temp = 0;
    /// Spoolman ids, 0 when no spool was active.
    int spool_id = 0;
    int filament_id = 0;
    std::string filament_name;
    /// ISO 8601 UTC.
    std::string updated;
    /// How the value was found: kSourceTuned for a tower the user judged,
    /// measured_source(provider id) for a printer that measured it.
    std::string source = kSourceTuned;
};

/// `existing` (the key's current value, or null) with `saved` recorded as the
/// latest result, as the extruder's latest, and as its filament's when it has
/// one. Other entries are kept.
nlohmann::json merge_moonraker_record(const nlohmann::json& existing, const SavedK& saved);

/// A spool mounted on a specific extruder (a tool changer's per-tool assignment).
struct SpoolOnExtruder {
    int spool_id = 0;
    std::string extruder;
};

/// The extruder a newly active spool feeds: the one whose tool holds it, else
/// the active extruder (a single hotend, or lanes into one).
std::string extruder_for_spool(int spool_id, const std::vector<SpoolOnExtruder>& mounted,
                               const std::string& active_extruder);

} // namespace helix::pa
