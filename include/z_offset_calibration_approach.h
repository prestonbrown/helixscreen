// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Where the head goes before a Z-offset calibration starts.
//
// Every calibration command takes its reading at the head's CURRENT XY:
// PROBE_CALIBRATE probes there, Z_ENDSTOP_CALIBRATE and the scan-probe
// calibrations start their paper test there. Klipper's docs ask for the head
// at Z >= 5 over the bed centre first, and a printer that is already homed
// sits wherever its last command left it (a Z tilt ends over a corner), so
// the approach is always sent, homed or not.
//
// Pure: no LVGL, no I/O.

#include "axis_move.h"
#include "json_fwd.h"
#include "moonraker_types.h"
#include "printer_detector.h"
#include "printer_motion_state.h"
#include "printer_profile_state.h"
#include "probe_sensor_types.h"

#include <array>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace helix {
class ToolState;
}

namespace helix::zoffset_cal {

/// The commands whose manual probe the Z-offset page may take over: every one
/// calibration_command() sends.
inline constexpr std::string_view kProbeCalibrate = "PROBE_CALIBRATE";
inline constexpr std::string_view kEndstopCalibrate = "Z_ENDSTOP_CALIBRATE";
inline constexpr std::string_view kCartographerCalibrate = "CARTOGRAPHER_SCAN_CALIBRATE";
inline constexpr std::string_view kBeaconCalibrate = "BEACON_CALIBRATE";
inline constexpr std::string_view kEddyCalibrate = "PROBE_EDDY_CURRENT_CALIBRATE";
inline constexpr std::array<std::string_view, 5> kZOffsetCalibrateCommands = {
    kProbeCalibrate, kEndstopCalibrate, kCartographerCalibrate, kBeaconCalibrate, kEddyCalibrate};

/**
 * @brief Whether a Z offset calibration is what started the running manual probe
 *
 * Klipper's status does not say, so this reads Moonraker's console history
 * (oldest first). The newest command a client sent that is not an adjustment,
 * temperature or move line has to be one of kZOffsetCalibrateCommands. Anything
 * else, a macro included, may have started a probe of its own.
 */
bool z_offset_calibration_started(const std::vector<GcodeStoreEntry>& store);

/// Which part of the head the calibration reads at the starting XY.
enum class ReadingPoint {
    Nozzle, ///< Paper test at the nozzle (endstop, scan probes, manual gcode offset)
    Probe,  ///< Automatic probe at the probe's XY, then the nozzle moves over it
};

/// Whether @p probe_type is a scanning probe whose calibrate command builds its
/// own height model (Cartographer, Beacon, Klipper's probe_eddy_current).
bool is_scanning_probe(sensors::ProbeSensorType probe_type);

/**
 * @brief The strategy a calibration run on the Z-offset panel follows
 *
 * A scanning probe has to run its own calibrate command: its paper test and
 * coil sweep are the calibration, and a gcode offset cannot stand in for them.
 * ACCEPT stages the new model and SAVE_CONFIG alone keeps it, so the run never
 * folds the gcode offset into the probe, which is what FIRMWARE_MANAGED guards
 * against. A scanning probe therefore runs PROBE_CALIBRATE where the printer's
 * strategy is FIRMWARE_MANAGED (#1994). Every other pairing keeps @p strategy.
 */
ZOffsetCalibrationStrategy run_strategy(ZOffsetCalibrationStrategy strategy,
                                        sensors::ProbeSensorType probe_type);

/// The gcode that opens a calibration's manual probe session, and where it reads.
struct CalibrationCommand {
    std::string gcode; ///< Empty when the run sends no calibrate command
    ReadingPoint point = ReadingPoint::Nozzle;
};

/// Whether the screen has no Z offset routine to run for this pairing, so the
/// owner calibrates from the console and calibration_command() is empty.
bool console_calibration_only(ZOffsetCalibrationStrategy strategy,
                              sensors::ProbeSensorType probe_type);

/// Whether configfile's save_config_pending_items hold a z_offset for an Eddy NG
/// section, which a PROBE_CALIBRATE sent from elsewhere stages.
bool stages_unreadable_z_offset(const nlohmann::json& pending_items);

/**
 * @brief The calibrate command for @p strategy with the active probe
 *
 * Scanning probes and endstops start with a paper test at the nozzle
 * (ReadingPoint::Nozzle); a contact probe probes at its own XY first. FIRMWARE_MANAGED
 * sends nothing. @p chip is the probe_eddy_current section suffix, used only for
 * an Eddy probe.
 */
CalibrationCommand calibration_command(ZOffsetCalibrationStrategy strategy,
                                       sensors::ProbeSensorType probe_type,
                                       std::string_view chip = {});

/// Whether a calibration may start with the tool on the carriage.
enum class ToolGate {
    Proceed,
    ConfirmFirst, ///< The reference tool is not known to be mounted: ask before starting
    Refuse,       ///< The probe reads only with the reference tool, and it is not mounted
};

/**
 * @brief Gate a calibration on the reference tool being mounted
 *
 * Where the probe's z_offset belongs to one tool (tool_offsets::
 * probe_reference_tool()), a calibrate command run with another tool mounted
 * measures the wrong nozzle on a rig with one shared probe. A rig with a probe
 * per tool, or a tool number remapped by ASSIGN_TOOL, calibrates correctly with
 * any tool, so the answer is a question for the user. An unknown mounted tool
 * (-1) asks too. Only where the probe sits on the reference tool's own head is
 * it a refusal. FIRMWARE_MANAGED runs no calibrate command of ours and always
 * proceeds.
 *
 * @param reference_tool    the tool number the probe offset belongs to, or nullopt
 * @param active_tool       the mounted tool number, -1 when none or unknown
 * @param reference_required tool_offsets::probe_needs_reference_mounted()
 */
ToolGate reference_tool_gate(ZOffsetCalibrationStrategy strategy, std::optional<int> reference_tool,
                             int active_tool, bool reference_required = false);

/// reference_tool_gate() for the tool mounted in @p tools, compared as heads:
/// the reference is a printer tool, and where tools are lanes the mounted lane
/// stands for its head's printer tool (ToolState::offset_tool_for()).
ToolGate mounted_reference_gate(ZOffsetCalibrationStrategy strategy,
                                std::optional<int> reference_tool, const ToolState& tools,
                                bool reference_required = false);

/// Approach height: Klipper's minimum clearance for starting a calibration.
inline constexpr double kApproachZMm = 5.0;

struct ApproachInputs {
    bool all_homed = false;
    AxisBounds plate;        ///< preset_area(), G-code space
    AxisBounds gcode_travel; ///< PrinterMotionState::get_gcode_axis_bounds()
    bool circular_bed = false;
    ReadingPoint point = ReadingPoint::Nozzle;
    std::optional<ProbeXYOffset> probe_offset; ///< nullopt reads as a probe at the nozzle
};

struct Approach {
    /// Homing when needed, then the lift and XY move. Every line ends in '\n'.
    std::string gcode;
    /// Nozzle target in G-code space; nullopt when the plate is unknown, in
    /// which case no lift or move is in `gcode`.
    std::optional<AxisTarget> nozzle;
};

/**
 * @brief G-code that homes if needed and puts the reading point over the plate centre
 *
 * The plate centre is motion_preset_target(Center). For ReadingPoint::Probe the
 * nozzle goes to centre minus the probe offset, so the probe lands on centre.
 * The nozzle target is clamped into G-code travel, which only moves the probe
 * off centre when its offset reaches past the edge of travel.
 */
Approach calibration_approach(const ApproachInputs& in);

} // namespace helix::zoffset_cal
