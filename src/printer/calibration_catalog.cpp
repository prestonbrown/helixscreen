// SPDX-License-Identifier: GPL-3.0-or-later
#include "calibration_catalog.h"

#include "bed_mesh_probe_time.h"
#include "calibration_routines.h"
#include "first_layer_coach.h"
#include "pa_tuning.h"
#include "printer_profile_state.h"
#include "translation_loader.h"

#include <algorithm>
#include <array>
#include <cmath>

namespace helix::calibration {

namespace {

/// One row per step: its facts on a printer with no database tier for it.
/// Row order is the run order.
struct StepRow {
    StepKind kind;
    const char* id;
    const char* name;
    Tier default_tier;
    int minutes;
    bool heats;
    bool loud;
    bool moves;
    bool needs_hands;
    PrereqSet prereqs;
    bool power_cycle = false;
};

/// The catalog's own steps, which run after the firmware routines.
constexpr size_t kBuiltinCount = kStepCount - kRoutineCount;

// clang-format off
constexpr std::array<StepRow, kBuiltinCount> kBuiltin{{
    {StepKind::LoadCell, "load_cell", TR_NOOP("Load cell"), Tier::OnRequest, 5,
     false, false, false, true, kPrereqBedClear},
    {StepKind::ZOffset, "z_offset", TR_NOOP("Z offset"), Tier::Recommended, 5,
     false, false, true, false, kPrereqBedClear | kPrereqBuildPlate},
    {StepKind::Heaters, "heaters", TR_NOOP("Heaters"), Tier::Recommended, 10,
     true, false, false, false, kPrereqBuildPlate},
    {StepKind::BedMesh, "bed_mesh", TR_NOOP("Bed mesh"), Tier::Recommended, 5,
     false, false, true, false, kPrereqBedClear | kPrereqBuildPlate},
    {StepKind::InputShaper, "input_shaper", TR_NOOP("Input shaper"), Tier::Recommended, 5,
     false, true, true, false, kPrereqBedClear | kPrereqAccelerometer},
    {StepKind::PressureAdvance, "pressure_advance", TR_NOOP("Pressure advance"), Tier::Optional, 10,
     true, false, true, false, kPrereqBedClear | kPrereqBuildPlate | kPrereqFilamentLoaded},
    {StepKind::BeltCompare, "belt_compare", TR_NOOP("Belt balance"), Tier::Optional, 5,
     false, true, true, false, kPrereqBedClear | kPrereqAccelerometer},
    {StepKind::BedScrews, "bed_screws", TR_NOOP("Bed screws"), Tier::Optional, 5,
     false, false, true, true, kPrereqBedClear},
    {StepKind::ToolOffsets, "tool_offsets", TR_NOOP("Tool offsets"), Tier::Recommended, 10,
     false, false, true, false, kPrereqBedClear},
    {StepKind::VerticalArtifact, "vertical_artifact", TR_NOOP("Vertical artifact compensation"),
     Tier::OnRequest, 10, false, true, true, false, kPrereqBedClear},
    {StepKind::PressureAdvanceTuning, "pa_tuning", TR_NOOP("Pressure advance tuning"),
     Tier::OnRequest, 15, true, false, true, true,
     kPrereqBedClear | kPrereqBuildPlate | kPrereqFilamentLoaded},
    {StepKind::FirstLayerCoach, "first_layer_coach", TR_NOOP("First-layer coach"),
     Tier::OnRequest, 20, true, false, true, true,
     kPrereqBedClear | kPrereqBuildPlate | kPrereqFilamentLoaded},
    {StepKind::VibrationCheck, "vibration_check", TR_NOOP("Vertical artifact check"),
     Tier::OnRequest, 10, false, true, true, false, kPrereqBedClear | kPrereqAccelerometer},
    {StepKind::TipForming, "tip_forming", TR_NOOP("Tip forming"), Tier::OnRequest, 10,
     true, false, true, true, kPrereqNone},
    {StepKind::RotationDistance, "rotation_distance", TR_NOOP("Rotation distance"),
     Tier::OnRequest, 10, true, false, false, true, kPrereqNone},
    {StepKind::SkewRing, "skew_ring", TR_NOOP("Skew and shrinkage"), Tier::Optional, 90,
     true, false, true, true, kPrereqBedClear | kPrereqBuildPlate | kPrereqFilamentLoaded},
    {StepKind::TestCube, "test_cube", TR_NOOP("Test cube"), Tier::OnRequest, 15,
     true, false, true, false, kPrereqBedClear | kPrereqBuildPlate | kPrereqFilamentLoaded},
    {StepKind::MaxFlow, "max_flow", TR_NOOP("Max flow"), Tier::OnRequest, 15,
     true, false, true, true, kPrereqBedClear | kPrereqBuildPlate | kPrereqFilamentLoaded},
    {StepKind::WallSpeed, "wall_speed", TR_NOOP("Wall speed"), Tier::OnRequest, 30,
     true, false, true, true, kPrereqBedClear | kPrereqBuildPlate | kPrereqFilamentLoaded},
}};
// clang-format on

/// Every step in run order: the firmware routines, then the catalog's own.
const std::array<StepRow, kStepCount>& steps_table() {
    static const std::array<StepRow, kStepCount> rows = [] {
        std::array<StepRow, kStepCount> out{};
        size_t i = 0;
        for (const RoutineInfo& r : routine_infos()) {
            out[i++] = {StepKind::Firmware, r.id,      r.name,       r.tier,
                        r.minutes,          false,     r.loud,       true,
                        r.needs_hands,      r.prereqs, r.power_cycle};
        }
        for (const StepRow& row : kBuiltin) {
            out[i++] = row;
        }
        return out;
    }();
    return rows;
}

bool offers_routine(const CatalogInputs& in, std::string_view id) {
    return std::find(in.routines.begin(), in.routines.end(), id) != in.routines.end();
}

/// Mirrors the Calibration rows' capability conditions.
bool applies(const StepRow& row, const CatalogInputs& in) {
    switch (row.kind) {
    case StepKind::Firmware:
        return offers_routine(in, row.id);
    case StepKind::ZOffset:
        // A probe, or a Z endstop whose Z_ENDSTOP_CALIBRATE the strategy resolver chose.
        return (in.has_probe || in.z_strategy == ZOffsetCalibrationStrategy::ENDSTOP) &&
               !in.z_offset_cal_refused && !in.probe_sets_nozzle_height &&
               !in.z_offset_console_only &&
               !(in.has_tool_offset_cal && in.hide_manual_z_calibration);
    case StepKind::Heaters:
        return in.nozzle_tunable || (in.has_heated_bed && in.bed_tunable);
    case StepKind::PressureAdvanceTuning:
    case StepKind::FirstLayerCoach:
        return true;
    case StepKind::BedMesh:
        return in.has_bed_mesh;
    case StepKind::InputShaper:
        return in.has_accelerometer &&
               (!in.firmware_measures_shapers || offers_routine(in, row.id));
    case StepKind::PressureAdvance:
        return in.has_pa_cal;
    case StepKind::BeltCompare:
        return in.has_accelerometer && in.supports_belt_compare;
    case StepKind::BedScrews:
        return in.has_screws_tilt;
    case StepKind::ToolOffsets:
        return in.has_tool_offset_cal;
    case StepKind::VerticalArtifact:
        return in.has_stepper_resonance_cal;
    case StepKind::VibrationCheck:
        return in.supports_ripple_check;
    case StepKind::TipForming:
        return in.has_tip_forming_tuning;
    case StepKind::RotationDistance:
        return in.has_extruder_drive;
    case StepKind::SkewRing:
        return in.skew_ring_fits;
    case StepKind::TestCube:
        return in.test_cube_fits;
    case StepKind::MaxFlow:
        return in.max_flow_test_fits;
    case StepKind::WallSpeed:
        return in.wall_speed_test_fits;
    case StepKind::LoadCell:
        return in.load_cell_calibrated.has_value();
    }
    return false;
}

/// The paper test: the owner slides paper under the nozzle while Z steps down.
bool z_offset_is_paper_test(const CatalogInputs& in) {
    return in.z_strategy != ZOffsetCalibrationStrategy::FIRMWARE_MANAGED &&
           !in.nozzle_contact_probe;
}

bool heaters_all_tuned(const CatalogInputs& in) {
    return (in.nozzle_tuned || !in.nozzle_tunable) &&
           (!in.has_heated_bed || !in.bed_tunable || in.bed_tuned);
}

BedTuning heaters_bed_tuning(const CatalogInputs& in) {
    if (!in.has_heated_bed || !in.bed_tunable) {
        return BedTuning::None;
    }
    // With the nozzle locked, the bed is all the step has to tune.
    if (!in.nozzle_tunable) {
        return BedTuning::Required;
    }
    return in.bed_tuned ? BedTuning::Optional : BedTuning::Required;
}

bool known_step_id(const std::string& id) {
    const auto& rows = steps_table();
    return std::any_of(rows.begin(), rows.end(), [&](const StepRow& r) { return id == r.id; });
}

} // namespace

const std::array<const char*, kStepCount>& all_step_ids() {
    static const std::array<const char*, kStepCount> ids = [] {
        std::array<const char*, kStepCount> out{};
        const auto& rows = steps_table();
        for (size_t i = 0; i < rows.size(); ++i) {
            out[i] = rows[i].id;
        }
        return out;
    }();
    return ids;
}

const char* step_name(std::string_view id) {
    for (const StepRow& r : steps_table()) {
        if (id == r.id) {
            return r.name;
        }
    }
    return nullptr;
}

std::optional<Tier> parse_tier(std::string_view text) {
    for (Tier t : {Tier::Required, Tier::Recommended, Tier::Optional, Tier::OnRequest}) {
        if (text == tier_id(t)) {
            return t;
        }
    }
    return std::nullopt;
}

const char* tier_id(Tier tier) {
    switch (tier) {
    case Tier::Required:
        return "required";
    case Tier::Recommended:
        return "recommended";
    case Tier::Optional:
        return "optional";
    case Tier::OnRequest:
        return "on_request";
    }
    return "";
}

std::vector<StepInfo> applicable_steps(const CatalogInputs& in) {
    std::vector<StepInfo> out;
    int order = 0;
    for (const StepRow& row : steps_table()) {
        ++order;
        if (!applies(row, in)) {
            continue;
        }
        StepInfo s;
        s.kind = row.kind;
        if (row.kind == StepKind::InputShaper && in.firmware_measures_shapers) {
            // The same step on the routine screen, which a guided run leaves out.
            s.kind = StepKind::Firmware;
        }
        s.id = row.id;
        s.name = row.name;
        s.tier = row.default_tier;
        s.minutes = row.kind == StepKind::BedMesh
                        ? bed_mesh::probing_minutes(in.scanning_probe, in.mesh_points)
                        : row.minutes;
        s.heats = row.heats;
        s.loud = row.loud;
        s.moves = row.moves;
        s.needs_hands = row.needs_hands;
        s.prereqs = row.prereqs;
        s.power_cycle = row.power_cycle;
        s.order = order;
        if (row.kind == StepKind::PressureAdvanceTuning) {
            // The printer prints the tower on its own; the owner judges it.
            const TimeEstimate t =
                linear_pa_tower_estimate(pa::estimate_print_seconds(pa::TestPrintParams{}));
            s.minutes = t.total_minutes();
            s.hands_minutes = t.hands_minutes;
        }
        if (row.kind == StepKind::FirstLayerCoach) {
            // The user watches the whole print, ready to back off.
            const coach::PrintParams p;
            const auto layout = coach::fit_strips(p);
            const TimeEstimate t =
                first_layer_coach_estimate(layout ? coach::estimate_print_seconds(p, *layout) : 0);
            s.minutes = t.total_minutes();
            s.hands_minutes = t.hands_minutes;
        }
        if (row.kind == StepKind::SkewRing) {
            // The ring prints on its own; the owner starts it and measures it.
            s.hands_minutes = 10;
        }
        if (row.kind == StepKind::ZOffset && z_offset_is_paper_test(in)) {
            s.needs_hands = true;
            s.prereqs |= kPrereqPaper;
        }
        for (const auto& [id, tier] : in.tier_overrides) {
            if (id == row.id) {
                s.tier = tier;
            }
        }
        // Z will not home on an uncalibrated load cell, whatever the database says.
        if (row.kind == StepKind::LoadCell && !*in.load_cell_calibrated) {
            s.tier = Tier::Required;
        }
        if (row.kind == StepKind::Heaters) {
            // Tuning that works needs no new run; only a heater with none does.
            if (heaters_all_tuned(in)) {
                s.tier = Tier::Optional;
            }
            s.bed = heaters_bed_tuning(in);
            s.tunes_bed = s.bed == BedTuning::Required;
        }
        out.push_back(s);
    }
    return out;
}

PaEntry pressure_advance_entry(const std::vector<StepInfo>& steps) {
    const auto has = [&](StepKind kind) {
        return std::any_of(steps.begin(), steps.end(),
                           [&](const StepInfo& s) { return s.kind == kind; });
    };
    if (has(StepKind::PressureAdvance)) {
        return PaEntry::Measured;
    }
    return has(StepKind::PressureAdvanceTuning) ? PaEntry::PrintedTest : PaEntry::None;
}

PrereqSet prerequisites_for(const std::vector<StepInfo>& steps) {
    PrereqSet set = kPrereqNone;
    for (const auto& s : steps) {
        set |= s.prereqs;
    }
    return set;
}

namespace {

/// A PID cycle swings the heater a few degrees either side of its target, so
/// it lasts as long as the heater is slow to move, and a bed's mass lags far
/// more than a nozzle's. Seconds of cycle per second-per-degree of climb:
/// a 0.25 s/°C nozzle cycles in about 30 s, a 1 s/°C bed (AD5M Pro) in
/// about 3 min, a 2 s/°C 350 mm bed (K2 Plus) in about 6 min.
constexpr float kNozzleCycleSecondsPerRate = 120.0f;
constexpr float kBedCycleSecondsPerRate = 180.0f;
/// Mainline Klipper's PID_CALIBRATE runs a fixed number of cycles.
constexpr int kFixedPidCycles = 5;
/// Kalico's runs until its last cycles agree within TOLERANCE. A large bed's
/// spread roughly halves each cycle (0.70 at the fourth sample, 0.30 at the
/// fifth), so it meets its 0.15 around the sixth; a nozzle at 0.02 settles in
/// about as many of its short cycles.
constexpr int kTolerancePidCycles = 6;
/// MPC_CALIBRATE holds the heater at its target while it measures heat loss.
constexpr float kMpcMeasureSeconds = 240.0f;
/// Measuring the part fan's cooling adds MPC's fan-on holds.
constexpr float kMpcFanMeasureSeconds = 180.0f;

} // namespace

float heater_calibration_seconds(const HeaterPricing& heater) {
    const float heat = std::max(0.0f, heater.heat_seconds);
    if (heater.mpc) {
        const bool fan = heater.measure_fan && !heater.bed;
        return heat + kMpcMeasureSeconds + (fan ? kMpcFanMeasureSeconds : 0.0f);
    }
    const float per_rate = heater.bed ? kBedCycleSecondsPerRate : kNozzleCycleSecondsPerRate;
    const int cycles = heater.tolerance ? kTolerancePidCycles : kFixedPidCycles;
    return heat + per_rate * std::max(0.0f, heater.climb_rate) * static_cast<float>(cycles);
}

int step_default_minutes(StepKind kind) {
    for (const auto& row : kBuiltin) {
        if (row.kind == kind) {
            return row.minutes;
        }
    }
    return 0;
}

int heaters_step_minutes(const std::vector<HeaterPricing>& heaters) {
    if (heaters.empty()) {
        return 0;
    }
    float seconds = 0.0f;
    for (const auto& h : heaters) {
        seconds += heater_calibration_seconds(h);
    }
    return std::max(1, static_cast<int>(std::ceil(seconds / 60.0f)));
}

void price_heaters_step(StepInfo& step, const std::vector<HeaterPricing>& heaters) {
    std::vector<HeaterPricing> nozzle;
    for (const auto& h : heaters) {
        if (!h.bed) {
            nozzle.push_back(h);
        }
    }
    const int nozzle_minutes = heaters_step_minutes(nozzle);
    step.bed_minutes = std::max(0, heaters_step_minutes(heaters) - nozzle_minutes);
    step.minutes = nozzle_minutes + (step.tunes_bed ? step.bed_minutes : 0);
}

int total_minutes(const std::vector<StepInfo>& steps) {
    int total = 0;
    for (const auto& s : steps) {
        total += s.minutes;
    }
    return total;
}

int step_hands_minutes(const StepInfo& step) {
    if (!step.needs_hands) {
        return 0;
    }
    return std::clamp(step.hands_minutes.value_or(step.minutes), 0, step.minutes);
}

int hands_on_minutes(const std::vector<StepInfo>& steps) {
    int total = 0;
    for (const auto& s : steps) {
        total += step_hands_minutes(s);
    }
    return total;
}

TimeEstimate firmware_pa_tower_estimate(int print_seconds) {
    if (print_seconds <= 0) {
        return {kFirmwarePaTowerMinutes, kPaTowerJudgeMinutes};
    }
    return {(print_seconds + 59) / 60 + kPaTowerHeatHomeMinutes, kPaTowerJudgeMinutes};
}

TimeEstimate nonlinear_pa_run_estimate(int towers, int print_seconds) {
    const int n = std::max(0, towers);
    const TimeEstimate one = firmware_pa_tower_estimate(print_seconds);
    return {one.walk_away_minutes * n, one.hands_minutes * n};
}

TimeEstimate first_layer_coach_estimate(int print_seconds) {
    const int print_minutes = (std::max(0, print_seconds) + 59) / 60;
    return {kPaTowerHeatHomeMinutes, print_minutes + kCoachJudgeMinutes};
}

TimeEstimate linear_pa_tower_estimate(int print_seconds) {
    const int print_minutes = (std::max(0, print_seconds) + 59) / 60;
    return {print_minutes + kPaTowerHeatHomeMinutes, kPaTowerJudgeMinutes};
}

std::vector<TierOverride>
tier_overrides_from(const std::vector<std::pair<std::string, std::string>>& entries) {
    std::vector<TierOverride> out;
    for (const auto& [id, text] : entries) {
        const auto tier = parse_tier(text);
        if (tier && known_step_id(id)) {
            out.emplace_back(id, *tier);
        }
    }
    return out;
}

} // namespace helix::calibration
