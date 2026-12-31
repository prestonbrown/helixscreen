// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// The calibration catalog: which calibration steps a printer has, in what
// order, how much each matters on this printer, and what each needs from the
// owner (prerequisites, time, heat, noise, hands).
//
// Pure: it takes plain capability answers (CatalogInputs) and returns plain
// data. calibration_catalog_inputs.h fills the inputs from the live printer.
// The Calibration screen and the guided run read only this.

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace helix {
/// printer_profile_state.h defines it; declared here so the catalog stays free of LVGL.
enum class ZOffsetCalibrationStrategy;
} // namespace helix

namespace helix::calibration {

enum class StepKind : uint8_t {
    Firmware,              ///< a routine the firmware runs (calibration_routines.h)
    ZOffset,               ///< nozzle-to-bed distance
    Heaters,               ///< PID / MPC heater calibration
    BedMesh,               ///< probed bed mesh
    InputShaper,           ///< resonance measurement with an accelerometer
    PressureAdvance,       ///< measured pressure advance
    BeltCompare,           ///< compare the two belt paths with a resonance sweep
    BedScrews,             ///< bed screw adjustment (screws_tilt_adjust)
    ToolOffsets,           ///< offsets between tools
    VerticalArtifact,      ///< stepper resonance compensation for fine vertical lines
    PressureAdvanceTuning, ///< pressure advance tuned by eye on a test print
    FirstLayerCoach,       ///< Z offset tuned by eye and touch on a test print
    VibrationCheck,        ///< the print speeds that shake the printer
    TipForming,            ///< the filament system's tip forming, tuned by eye
    RotationDistance,      ///< filament fed per extruder turn, measured with a caliper
    SkewRing,              ///< XY skew and shrinkage from a printed ring's caliper readings
    TestCube,              ///< a 25 mm cube to measure and look at
    MaxFlow,               ///< the most the hotend melts, read off a test print
    WallSpeed,             ///< the outer wall speeds that show no fine lines, read off a test print
    LoadCell,              ///< the bed load cell's counts per gram, from a known weight
};

/// How much a step matters on this printer. Order is significance: Required first.
enum class Tier : uint8_t { Required, Recommended, Optional, OnRequest };

/// "required", "recommended", "optional", "on_request"; nullopt for anything else.
[[nodiscard]] std::optional<Tier> parse_tier(std::string_view text);
/// The database spelling of @p tier (the inverse of parse_tier()).
[[nodiscard]] const char* tier_id(Tier tier);

/// What the owner must have done or have at hand before a step runs.
enum Prereq : uint32_t {
    kPrereqNone = 0,
    kPrereqBedClear = 1u << 0,         ///< nothing on the bed
    kPrereqToolheadUnloaded = 1u << 1, ///< no filament in the toolhead
    kPrereqFilamentLoaded = 1u << 2,   ///< filament loaded and ready to extrude
    kPrereqBuildPlate = 1u << 3,       ///< the build plate is on the bed
    kPrereqPaper = 1u << 4,            ///< a sheet of paper for the paper test
    kPrereqAccelerometer = 1u << 5,    ///< an accelerometer is attached
    /// The bed load cell is calibrated. Nothing the owner can tick: the run waits for it.
    kPrereqLoadCell = 1u << 6,
};
using PrereqSet = uint32_t;

/// Whether the Heaters step tunes the bed: not at all (no heated bed), when the
/// owner ticks it, or always (the bed has no tuning yet).
enum class BedTuning : uint8_t { None, Optional, Required };

struct StepInfo {
    StepKind kind{};
    /// Stable key, also the calibration history key.
    const char* id = "";
    /// Untranslated English name; the UI passes it through lv_tr().
    const char* name = "";
    Tier tier = Tier::Optional;
    int minutes = 0;
    bool heats = false;
    bool loud = false;
    bool moves = false;
    bool needs_hands = false;
    /// Of `minutes`, the ones the owner takes part in when needs_hands is set;
    /// nullopt means all of them. The rest the printer runs on its own.
    std::optional<int> hands_minutes;
    bool power_cycle = false;
    PrereqSet prereqs = kPrereqNone;
    /// Position in the fixed run order; lower runs first.
    int order = 0;
    /// Heaters: whether the bed is tuned, and whether this pick tunes it.
    /// `minutes` counts the bed only while tunes_bed is set.
    BedTuning bed = BedTuning::None;
    bool tunes_bed = false;
    /// Heaters: the minutes tuning the bed adds to the nozzle's.
    int bed_minutes = 0;
};

/// A per-printer tier from the printer database: step id and tier.
using TierOverride = std::pair<std::string, Tier>;

/// Everything the catalog needs to know about one printer.
struct CatalogInputs {
    bool has_probe = false;
    /// A load cell probe's is_calibrated; unset on a printer that reports none.
    std::optional<bool> load_cell_calibrated;
    bool has_bed_mesh = false;
    bool has_accelerometer = false;
    /// Only the firmware's own routine can measure this printer's input shapers
    /// (firmware_measures_shapers()): the step runs it, or is absent without it.
    bool firmware_measures_shapers = false;
    /// The firmware routines this printer offers (available_routine_ids()).
    std::vector<std::string> routines;
    bool has_pa_cal = false;
    bool has_tool_offset_cal = false;
    bool has_screws_tilt = false;
    bool has_stepper_resonance_cal = false;
    bool supports_belt_compare = false;
    bool supports_ripple_check = false;
    /// The filament system forms tips on unloads that the screen can tune.
    bool has_tip_forming_tuning = false;
    /// The active extruder's rotation_distance is in the config, to be measured and saved.
    bool has_extruder_drive = false;
    /// A shipped skew ring fits the bed.
    bool skew_ring_fits = false;
    /// The test cube fits the bed.
    bool test_cube_fits = false;
    /// The max flow test's patches fit the bed.
    bool max_flow_test_fits = false;
    /// The wall speed test's part fits the bed.
    bool wall_speed_test_fits = false;
    /// A Z offset calibrated by hand would not hold
    /// (PrinterProfileState::z_offset_cal_refused()). Hides the Z offset step.
    bool z_offset_cal_refused = false;
    /// The tool offset calibration also sets the reference tool's Z.
    bool hide_manual_z_calibration = false;
    /// Value-initialized: PROBE_CALIBRATE.
    ZOffsetCalibrationStrategy z_strategy{};
    /// The probe measures with the nozzle itself (see probe_contacts_nozzle()).
    bool nozzle_contact_probe = false;
    /// The firmware sets the nozzle height itself: probe_sets_nozzle_height(), or a
    /// probe set up to touch the bed (ProbeSensorManager::z_probe_sets_z_by_touch()).
    bool probe_sets_nozzle_height = false;
    /// The Z offset is calibrated from the console only (console_calibration_only()).
    bool z_offset_console_only = false;
    bool has_heated_bed = false;
    /// The firmware lets the heater be calibrated (PrinterDiscovery::pid_calibrate_allowed).
    bool nozzle_tunable = true;
    bool bed_tunable = true;
    /// The config holds tuning (PID values or MPC) for the heater the Heaters
    /// step tunes: the active extruder, the bed.
    bool nozzle_tuned = false;
    bool bed_tuned = false;
    std::vector<TierOverride> tier_overrides;
    /// The Z probe scans the bed rather than touching it point by point.
    bool scanning_probe = false;
    /// Points in the last mesh's grid; 0 when the printer has none yet.
    int mesh_points = 0;
};

/// How many firmware routines calibration_routines.h knows.
inline constexpr size_t kRoutineCount = 5;
/// How many steps the catalog knows: the firmware routines, then its own.
inline constexpr size_t kStepCount = kRoutineCount + 19;
/// Every step id the catalog knows, in run order, whatever the printer has.
[[nodiscard]] const std::array<const char*, kStepCount>& all_step_ids();
/// The untranslated English name of the step @p id, or nullptr for an unknown id.
[[nodiscard]] const char* step_name(std::string_view id);

/// The steps this printer has, in run order. Heaters is Optional when every
/// heater it tunes already has tuning in the config, whatever the database
/// tier; its bed is Required while the bed has none.
[[nodiscard]] std::vector<StepInfo> applicable_steps(const CatalogInputs& in);

/// How the hub opens pressure advance: the one tile.
enum class PaEntry : uint8_t {
    None,        ///< no tile
    Measured,    ///< the measured run's panel, which offers the printed test as a secondary button
    PrintedTest, ///< the printed test directly: the printer cannot measure
};
/// The measured run when @p steps has it, else the printed test, else none.
[[nodiscard]] PaEntry pressure_advance_entry(const std::vector<StepInfo>& steps);

/// The prerequisites of every step in @p steps.
[[nodiscard]] PrereqSet prerequisites_for(const std::vector<StepInfo>& steps);
[[nodiscard]] int total_minutes(const std::vector<StepInfo>& steps);
/// Minutes of the steps the owner has to take part in.
[[nodiscard]] int hands_on_minutes(const std::vector<StepInfo>& steps);
/// Minutes of @p step the owner takes part in.
[[nodiscard]] int step_hands_minutes(const StepInfo& step);

/// A tuning run's time, split the way the run overlay shows it: what the
/// printer does on its own, and what needs the owner at the printer.
struct TimeEstimate {
    int walk_away_minutes = 0;
    int hands_minutes = 0;
    [[nodiscard]] int total_minutes() const {
        return walk_away_minutes + hands_minutes;
    }
};

/// One pressure advance tower the firmware generates (Kalico's PRINT_PA_TOWER),
/// heat and home included: measured on a Voron 0 at 31.7 minutes of printing.
inline constexpr int kFirmwarePaTowerMinutes = 32;
/// Heating and homing ahead of a tower HelixScreen generates itself.
inline constexpr int kPaTowerHeatHomeMinutes = 3;
/// Judging one finished tower: finding the best height and reading it off.
inline constexpr int kPaTowerJudgeMinutes = 2;

/// One firmware-generated tower and its judging. @p print_seconds is the
/// tower's printing (pa::tower_seconds()) plus heating and homing; 0 takes the
/// measured kFirmwarePaTowerMinutes.
[[nodiscard]] TimeEstimate firmware_pa_tower_estimate(int print_seconds = 0);
/// @p towers firmware-generated towers, each judged: the nonlinear tuner's run
/// is NonlinearProcedure::pass_count() of them, or the passes still to print.
/// @p print_seconds is one tower's, as firmware_pa_tower_estimate() takes it.
[[nodiscard]] TimeEstimate nonlinear_pa_run_estimate(int towers, int print_seconds = 0);
/// The linear K tower: @p print_seconds of printing (pa::estimate_print_seconds()
/// for its parameters) plus heating, homing and judging.
[[nodiscard]] TimeEstimate linear_pa_tower_estimate(int print_seconds);

/// Judging the First-Layer Coach's strips, one at a time, by touch.
inline constexpr int kCoachJudgeMinutes = 3;
/// The First-Layer Coach: heating and homing on its own, then @p print_seconds
/// (coach::estimate_print_seconds()) the user watches, and the judging.
[[nodiscard]] TimeEstimate first_layer_coach_estimate(int print_seconds);

/// Material temperatures the Heaters step tunes at (PLA).
inline constexpr int kRunNozzleTempC = 210;
inline constexpr int kRunBedTempC = 60;

/// One heater as the Heaters step calibrates it, for pricing the step.
struct HeaterPricing {
    /// Seconds to heat from now to the calibration temperature, from the
    /// shared thermal model (ThermalRateManager).
    float heat_seconds = 0.0f;
    /// The thermal model's whole-climb rate for this heater, seconds per degree.
    float climb_rate = 0.0f;
    bool bed = false;
    /// MPC_CALIBRATE rather than PID_CALIBRATE.
    bool mpc = false;
    /// PID_CALIBRATE repeats cycles until they agree within a TOLERANCE, rather
    /// than running a fixed number.
    bool tolerance = false;
    /// MPC also measures how the part fan cools the nozzle.
    bool measure_fan = false;
};

/// Seconds the calibration of one heater takes: heating to temperature, then
/// the cycles a PID calibration runs at the length this heater's rate gives a
/// cycle, or MPC's measurement.
[[nodiscard]] float heater_calibration_seconds(const HeaterPricing& heater);

/// Default minutes of a step the catalog prices with a fixed time (bed mesh, input
/// shaper, ...), as applicable_steps() gives them; 0 for a kind it prices otherwise.
[[nodiscard]] int step_default_minutes(StepKind kind);

/// The Heaters step's whole minutes for @p heaters, at least 1; 0 for none.
[[nodiscard]] int heaters_step_minutes(const std::vector<HeaterPricing>& heaters);

/// Prices the Heaters step @p step from @p heaters (the nozzle, then the bed
/// where there is one): `bed_minutes` is what the bed adds, `minutes` counts it
/// only while the step tunes the bed.
void price_heaters_step(StepInfo& step, const std::vector<HeaterPricing>& heaters);

/// Database `calibration.steps` entries as overrides: entries with an unknown
/// step id or tier are dropped.
[[nodiscard]] std::vector<TierOverride>
tier_overrides_from(const std::vector<std::pair<std::string, std::string>>& entries);

} // namespace helix::calibration
