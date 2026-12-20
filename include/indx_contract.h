// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Bondtech INDX: the one place that knows its macro contract.
//
// INDX publishes no tool-changer status object. The tool on the head, the
// latch, the tool count and the per-tool settings live in save_variables and
// in variables of Bondtech's upstream macros (BondtechAB/INDX, macros/*.cfg).
// Those macros are the contract: this module reads only the variables listed
// in docs/devel/FILAMENT_BACKEND_INDX.md and sends only the commands named
// there. A printer that lacks part of it is reported as not recognized, never
// guessed at.
//
// Pure functions, no I/O: AmsBackendIndx owns the state and the sends.

#include "json_fwd.h"

#include <array>
#include <cstdint>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace helix {
class PrinterDiscovery;
}

namespace helix::indx {

/// The most tools shown: all the INDX Suite counts (indx_api.screen bounds its per-tool
/// lists there), a lane row of more than fit at a usable size scrolling sideways on the AMS
/// panel, the path and nozzle row with it. The ESP32 holds 12: every tool is a slot
/// widget, and its heap has no room for 64.
#if defined(HELIX_PLATFORM_ESP32)
inline constexpr int kMaxTools = 12;
#else
inline constexpr int kMaxTools = 64;
#endif

/// One entry of `gcode_macro LOAD_FILAMENT.filament_presets`.
struct FilamentPreset {
    float temp_c = 0.0f;
    float density = 0.0f;
    float heat_capacity = 0.0f;

    // Spelled out: the ESP32 image builds as C++17, which has no defaulted comparisons.
    bool operator==(const FilamentPreset& o) const {
        return temp_c == o.temp_c && density == o.density && heat_capacity == o.heat_capacity;
    }
    bool operator!=(const FilamentPreset& o) const {
        return !(*this == o);
    }
};

/// Whether a screen action would run now, and why not: a hint from the
/// INDX Suite's status. The command still decides and refuses in its own words.
struct ActionHint {
    bool allowed = true;
    std::string why; ///< INDX's one English sentence; empty when allowed or unsaid

    bool operator==(const ActionHint& o) const {
        return allowed == o.allowed && why == o.why;
    }
    bool operator!=(const ActionHint& o) const {
        return !(*this == o);
    }
};

/// One entry of `indx_api.screen.actions` (the INDX Suite, API 1.2).
struct ScreenAction {
    std::string cmd;                         ///< the line to send, placeholders unfilled
    std::optional<std::string> confirmed;    ///< the line for a screen that asked the user itself
    ActionHint hint;                         ///< the action as a whole
    std::map<int, ActionHint> tools;         ///< the tools that differ from `hint`
    std::map<std::string, ActionHint> modes; ///< the speed modes that differ, lower-case

    bool operator==(const ScreenAction& o) const {
        return cmd == o.cmd && confirmed == o.confirmed && hint == o.hint && tools == o.tools &&
               modes == o.modes;
    }
    bool operator!=(const ScreenAction& o) const {
        return !(*this == o);
    }
};

/// One entry of `indx_api.tools` (the INDX Suite): INDX's record of the tool,
/// the saved t<n>_material and t<n>_color that INDX_SET_MATERIAL and a load write.
struct ToolRecord {
    /// docked, on_head, heating, ready, frozen or attention, as INDX names it.
    std::string state;
    /// The material recorded; empty when INDX records the tool empty.
    std::string material;
    /// The color recorded (six hex digits); nullopt when none is.
    std::optional<std::uint32_t> color_rgb;

    bool operator==(const ToolRecord& o) const {
        return state == o.state && material == o.material && color_rgb == o.color_rgb;
    }
    bool operator!=(const ToolRecord& o) const {
        return !(*this == o);
    }
};

/// `indx_api.stop`: the last time INDX stopped since Klipper started.
struct StopRecord {
    std::string reason; ///< INDX's own sentence
    std::string source; ///< "indx", or the extension whose hook stopped INDX
    std::string check;  ///< the check that stopped it ("seat", "dock_park", ...); may be empty
    int tool = -1;      ///< the tool on the head then; -1 empty or unknown
    double time = 0.0;  ///< the host's wall clock, seconds; the record's identity

    /// No stop since Klipper started (the status's null).
    [[nodiscard]] bool none() const {
        return reason.empty() && time == 0.0;
    }
    bool operator==(const StopRecord& o) const {
        return reason == o.reason && source == o.source && check == o.check && tool == o.tool &&
               time == o.time;
    }
    bool operator!=(const StopRecord& o) const {
        return !(*this == o);
    }
};

/// `indx_api.last_pickup` or `.last_park`: the last load-cell check of a
/// pickup or a park. tool -1 when INDX has none.
struct ToolCheck {
    int tool = -1;
    bool ok = true;
    std::string reason; ///< the pickup check's own words; parks carry none

    bool operator==(const ToolCheck& o) const {
        return tool == o.tool && ok == o.ok && reason == o.reason;
    }
    bool operator!=(const ToolCheck& o) const {
        return !(*this == o);
    }
};

/// The screen actions this module sends, by INDX's names.
enum class Op {
    Change,        ///< "change"
    Park,          ///< "park"
    Load,          ///< "load"
    Unload,        ///< "unload"
    SeatByHand,    ///< "seat_by_hand"
    ReleaseByHand, ///< "release_by_hand"
    TestAllTools,  ///< "test_all_tools"
    HeaterCal,     ///< "heater_cal"
    FanCal,        ///< "fan_cal"
    Speed,         ///< "speed"
    Heat,          ///< "heat"
    Setup,         ///< "setup"
    SupportBundle, ///< "support_bundle"
    Status,        ///< "status"
};

using Presets = std::map<std::string, FilamentPreset>;

/// What one status frame said. Every field is nullopt (or empty) when the
/// frame did not carry it: Moonraker republishes only what changed, so absence
/// is no news, never a clearing.
struct Reading {
    std::optional<int> active_tool;        ///< save_variables active_tool; -1 = empty head
    std::optional<int> seat_suspect;       ///< save_variables seat_suspect; -1 = clear
    std::optional<int> toolchange_count;   ///< save_variables toolchange_count
    std::optional<int> toolhead_state;     ///< _TOOLCHANGE_VARS.toolhead_state: 0 locked, 2 open
    std::optional<std::string> speed_mode; ///< _TOOLCHANGE_VARS.mode
    std::optional<int> tool_count;         ///< TOOL_POSITIONS.tool_count
    std::optional<std::set<int>> no_heat_tools; ///< TOOL_POSITIONS.no_heat_tools
    /// indx_api.screen.docks_calibrated, INDX's own answer (the INDX Suite).
    /// TOOL_POSITIONS.docks_calibrated is never read: on the Suite it only
    /// says whether to trust indx.cfg's dock positions, and INDX Macros'
    /// docking macros refuse on it themselves.
    std::optional<bool> docks_calibrated;
    /// LOAD_FILAMENT.filament_presets, keyed as the printer writes them.
    std::optional<std::map<std::string, FilamentPreset>> presets;
    std::optional<int> api;       ///< indx_api.api: changes only when something changes meaning
    std::optional<int> api_minor; ///< indx_api.api_minor: goes up when something is added
    /// indx_api.screen.actions by INDX's name; screen is republished whole, so
    /// a frame that carries it replaces every action.
    std::optional<std::map<std::string, ScreenAction>> actions;
    /// indx_api.screen.speed_modes, as INDX names them (lower-case).
    std::optional<std::vector<std::string>> speed_modes;
    /// The spool per tool: save_variables t<n>_spool (INDX_SET_SPOOL's
    /// record), or T<n>.spool_id where the T<n> macro declares one (not
    /// upstream; only macro sets that track a spool per tool). 0 when it names
    /// none (None, 0 or a negative id).
    std::map<int, int> tool_spool_ids;
    /// indx_api.tools, one per tool in tool order; Klipper sends the list whole.
    std::optional<std::vector<ToolRecord>> tools;
    /// indx_api.stop; a null reads as a StopRecord that is none().
    std::optional<StopRecord> stop;
    /// indx_api.last_pickup and .last_park; a null reads as tool -1.
    std::optional<ToolCheck> last_pickup;
    std::optional<ToolCheck> last_park;
    /// indx_api.screen.printing: a print is running or paused.
    std::optional<bool> printing;

    bool operator==(const Reading& o) const {
        return active_tool == o.active_tool && seat_suspect == o.seat_suspect &&
               toolchange_count == o.toolchange_count && toolhead_state == o.toolhead_state &&
               speed_mode == o.speed_mode && tool_count == o.tool_count &&
               no_heat_tools == o.no_heat_tools && docks_calibrated == o.docks_calibrated &&
               presets == o.presets && tool_spool_ids == o.tool_spool_ids && api == o.api &&
               api_minor == o.api_minor && actions == o.actions && speed_modes == o.speed_modes &&
               tools == o.tools && stop == o.stop && last_pickup == o.last_pickup &&
               last_park == o.last_park && printing == o.printing;
    }
    bool operator!=(const Reading& o) const {
        return !(*this == o);
    }
};

/// The Suite's screen API is there and a version this module reads: `api` 1,
/// `api_minor` 2 or later, with `screen.actions` seen.
[[nodiscard]] bool screen_api(const Reading& state);

/// The screen action for @p op; nullptr without the screen API, or when this
/// install leaves the action out (it cannot run it).
[[nodiscard]] const ScreenAction* screen_action(const Reading& state, Op op);

/// Whether @p op exists on this printer: the screen action with the screen
/// API, else the macro contract (@p macro_has).
[[nodiscard]] bool offers(const Reading& state, Op op, bool macro_has);

/// The hint for @p tool (a tool that differs, else the action's own).
[[nodiscard]] ActionHint hint_for_tool(const ScreenAction& action, int tool);

/// The hint for speed @p mode, in any case.
[[nodiscard]] ActionHint hint_for_mode(const ScreenAction& action, std::string_view mode);

/// A hint as a refusal: empty when allowed, else INDX's sentence or a generic one.
[[nodiscard]] std::string hint_reason(const ActionHint& hint);

/// Values for an action's placeholders.
struct ActionParams {
    std::optional<int> tool;
    std::optional<std::string> type;
    std::optional<int> temp;
    std::optional<std::string> mode;
};

/// The line to send for @p action: `confirmed` when @p user_asked and INDX has
/// one, else `cmd`, with its placeholders filled. nullopt when a placeholder is
/// unknown, has no value, or its value is not safe on a G-code line: such a
/// line is never sent.
[[nodiscard]] std::optional<std::string> action_line(const ScreenAction& action,
                                                     const ActionParams& params, bool user_asked);

/// Pull a reading out of a status frame. nullopt when the frame held nothing
/// this module reads.
[[nodiscard]] std::optional<Reading> read_status(const nlohmann::json& status);

/// indx_api.screen.offsets[@p tool].<@p axis> (x, y or z, millimeters) in
/// @p status, or nullptr when the frame does not carry it or INDX has never
/// saved it (null). The Suite publishes the same values save_variables keeps.
[[nodiscard]] const nlohmann::json* screen_tool_offset(const nlohmann::json& status, int tool,
                                                       char axis);

/// The frame carries indx_api.screen.offsets[@p tool].<@p axis> as null: INDX
/// holds no saved value for it now.
[[nodiscard]] bool screen_tool_offset_cleared(const nlohmann::json& status, int tool, char axis);

/// indx_api.screen.global_z_offset in @p status, or nullptr (absent or null).
[[nodiscard]] const nlohmann::json* screen_global_z_offset(const nlohmann::json& status);

/// The frame carries indx_api.screen.global_z_offset as null.
[[nodiscard]] bool screen_global_z_offset_cleared(const nlohmann::json& status);

/// Fold @p update into @p into: every field the update carried replaces the
/// held one, every field it did not carry is kept.
void merge(Reading& into, const Reading& update);

/// Whether discovery found the INDX host module: `indx` in
/// printer.objects.list (mainline indx_klipper) or an `[indx]` section in
/// configfile.config (Kalico).
[[nodiscard]] bool present(const PrinterDiscovery& hw);

/// The macro surface a printer exposes, checked against the contract.
struct Contract {
    /// Everything required is there; nothing is sent to the printer otherwise.
    bool recognized = false;
    /// Required objects that are absent, in contract order, for logs and the
    /// error text.
    std::vector<std::string> missing;
    /// LOAD_FILAMENT is there to load a tool.
    bool has_load_filament = false;
    /// MODE_STEALTH, MODE_NORMAL and MODE_SPORT are all there.
    bool has_speed_modes = false;
    /// TC_CYCLE_ALL is there.
    bool has_cycle_all = false;
    /// MANUAL_TOOL_REMOVE and MANUAL_TOOL_SEAT are both there.
    bool has_manual_tool_recovery = false;
    /// MANUAL_TOOL_SEAT is there.
    bool has_manual_tool_seat = false;
    /// SET_TOOL_FILAMENT is there to update a tool's heater model.
    bool has_set_tool_filament = false;
    /// INDX_SET_SPOOL is there: INDX records each tool's spool itself
    /// (save_variables t<n>_spool).
    bool has_set_spool = false;
    /// INDX_SET_MATERIAL is there to record a tool's material and color.
    bool has_set_material = false;
    /// LOAD_FILAMENT takes MEASURE=1 (measured_load()).
    bool has_measured_load = false;
};

/// The missing objects as one comma-separated line, for logs and the error.
[[nodiscard]] std::string missing_text(const Contract& contract);

/// Check the discovered objects against the contract.
[[nodiscard]] Contract check_contract(const PrinterDiscovery& hw);

/// Whether a load can measure the filament's heat capacity for its tool: the
/// Suite's _INDX_FIL_LOAD, which LOAD_FILAMENT hands its parameters to, reads
/// `MEASURE`. The INDX Macros' LOAD_FILAMENT reads it too but applies the
/// result to the printer, not the tool, and the next pickup drops it, so it
/// does not count. Reads the MacroParamCache, which discovery fills from
/// configfile.
[[nodiscard]] bool measured_load(const PrinterDiscovery& hw);

/// @p material as the Suite takes it in TYPE=: the preset it names, else one
/// upper-cased word; nullopt when it is neither.
[[nodiscard]] std::optional<std::string>
material_word(const std::string& material, const std::map<std::string, FilamentPreset>& presets);

/// INDX's recorded material of @p tool (indx_api.tools); empty without a record.
[[nodiscard]] std::string recorded_material(const Reading& state, int tool);

/// Whether the printer's own tool-change macros switch the Spoolman active
/// spool: a T<n> or CHANGE_TOOL template calling SET_ACTIVE_SPOOL. Reads the
/// MacroParamCache, which discovery fills from configfile.
[[nodiscard]] bool macros_set_active_spool(const PrinterDiscovery& hw);

/// `variable_tool_count` from the TOOL_POSITIONS config (MacroParamCache), so
/// the slots exist before the first status frame. 0 when absent.
[[nodiscard]] int config_tool_count();

/// Status objects to subscribe, with field allowlists. Empty unless @p hw is
/// an INDX printer.
[[nodiscard]] nlohmann::json required_status_objects(const PrinterDiscovery& hw);

/// The swap command for @p tool: `T<n>` when that macro exists (@p tool_macro,
/// has_tool_macro()), so a user's wrapper runs exactly as for a slicer change, else
/// `CHANGE_TOOL TOOL=<n>`.
[[nodiscard]] std::string change_tool_gcode(bool tool_macro, int tool);
/// Whether @p hw defines the `T<n>` macro for @p tool.
[[nodiscard]] bool has_tool_macro(const PrinterDiscovery& hw, int tool);

/// The park command.
[[nodiscard]] std::string park_gcode();

/// `LOAD_FILAMENT TOOL=<n> TYPE=<preset>` when @p material names a preset
/// (helix::match_material: case, then filament family), with the preset key as
/// the printer wrote it; else `LOAD_FILAMENT TOOL=<n> TEMP=<temp_c>`, which is
/// also the answer for a material that is not safe on a gcode line.
[[nodiscard]] std::string load_gcode(int tool, const std::string& material, int temp_c,
                                     const std::map<std::string, FilamentPreset>& presets);

/// Why the nozzle may not be heated, or empty when it may. INDX's own
/// M104/M109 refuse the same two cases; this is what a direct
/// SET_HEATER_TEMPERATURE would otherwise bypass.
[[nodiscard]] std::string heat_blocked_reason(int active_tool, const std::set<int>& no_heat_tools);

/// Why @p op (a tool change by default) may not be sent now, or empty when it
/// may. With the screen API, INDX's own hint for the action (for @p tool when
/// given); without it, the macro contract's rules: a half-seated tool, then
/// docks INDX says are not calibrated.
[[nodiscard]] std::string motion_blocked_reason(const Contract& contract, const Reading& state,
                                                Op op = Op::Change, int tool = -1);

/// "Tool 3 (T2) may be half seated...", or empty with no seat fault.
[[nodiscard]] std::string seat_fault_reason(const Reading& state);

/// The tool a standing fault is about: the half-seated tool, else the first
/// tool INDX marks `attention` (on the head when a restart cut its change
/// off). -1 when none is.
[[nodiscard]] int fault_tool(const Reading& state);

/// Why fault_tool() needs a hand: the seat fault's sentence, else INDX's own
/// refusal of a change (its words for a change a restart cut off), else ours.
/// Empty when no tool needs one.
[[nodiscard]] std::string fault_reason(const Reading& state);

/// `INDX_SET_MATERIAL TOOL=<n> TYPE=<type>`, with ` COLOR=rrggbb` when
/// @p rgb is given and ` TEMP=<c>` when @p temp_c is. @p type must already be
/// safe on a G-code line.
[[nodiscard]] std::string set_material_gcode(int tool, const std::string& type,
                                             std::optional<std::uint32_t> rgb,
                                             std::optional<int> temp_c);

/// "Tool 4 (T3)": the app's full tool name, safe off the main thread.
[[nodiscard]] std::string tool_text(int tool);

/// A heater calibration runs the full fit with the nozzle heating to 200C and
/// back; the rpc must outlive it.
inline constexpr uint32_t kCalibrationTimeoutMs = 1800000;

/// Tool-change speed, the upstream MODE_* macros.
enum class SpeedMode { Stealth, Normal, Sport };
inline constexpr std::array<SpeedMode, 3> kSpeedModes = {SpeedMode::Stealth, SpeedMode::Normal,
                                                         SpeedMode::Sport};

/// The dropdown option for @p mode, untranslated ("Stealth").
[[nodiscard]] const char* speed_mode_option(SpeedMode mode);

/// `_TOOLCHANGE_VARS.mode` or a dropdown option, in any case; nullopt for a
/// mode this module does not know.
[[nodiscard]] std::optional<SpeedMode> parse_speed_mode(std::string_view text);

/// A speed mode as INDX names it ("race"), as the dropdown shows it ("Race").
[[nodiscard]] std::string speed_mode_display(std::string_view mode);

/// `MODE_STEALTH`, `MODE_NORMAL` or `MODE_SPORT`.
[[nodiscard]] std::string speed_mode_gcode(SpeedMode mode);

/// Pick up and park every tool in turn; the head ends empty.
[[nodiscard]] std::string cycle_all_gcode();

/// Open the latch so the tool on the head can be taken off by hand.
[[nodiscard]] std::string manual_remove_gcode();

/// Lock the latch onto @p tool, held on the head by hand, and record it as mounted.
[[nodiscard]] std::string manual_seat_gcode(int tool);

/// The two fits of the induction heater's safety model.
enum class HeaterCalibration { Heater, Fan };

/// The screen action for @p which.
[[nodiscard]] Op calibration_op(HeaterCalibration which);

/// `INDX_CALIBRATE` or `INDX_FAN_CALIBRATE`, the macro contract's fits.
[[nodiscard]] std::string calibration_gcode(HeaterCalibration which);

/// Why @p which may not start now, or empty when it may. With the screen API,
/// INDX's hint for its guided step. Otherwise the contract and a half-seated
/// tool first (uncalibrated docks do not matter: nothing docks),
/// then a mounted tool with a hotend, then for the heater fit a nozzle target
/// of zero.
[[nodiscard]] std::string calibration_blocked_reason(const Contract& contract, const Reading& state,
                                                     HeaterCalibration which,
                                                     double nozzle_target_c);

/// The preset key @p material names, spelled as the printer wrote it
/// (helix::match_material: case, then filament family); nullopt for no match
/// or a material that is not safe on a gcode line.
[[nodiscard]] std::optional<std::string>
preset_for_material(const std::string& material,
                    const std::map<std::string, FilamentPreset>& presets);

/// `INDX_SET_SPOOL TOOL=<n> ID=<id>`, 0 for no spool.
[[nodiscard]] std::string set_spool_gcode(int tool, int spool_id);

/// `SET_TOOL_FILAMENT TOOL=<n> DENSITY=<d> HEAT_CAPACITY=<hc>`.
[[nodiscard]] std::string set_tool_filament_gcode(int tool, const FilamentPreset& preset);

/// The guided flow that seats a tool held on the head by hand.
inline constexpr const char* kSeatByHandFlowId = "indx_seat_by_hand";

/// An INDX with a recognized contract whose macros can seat a tool by hand
/// (MANUAL_TOOL_SEAT): the one answer for the Tool Offsets entry and the
/// seat_by_hand device action.
[[nodiscard]] bool supports_seat_by_hand(const PrinterDiscovery& hw);

/// Confirm text before MANUAL_TOOL_SEAT for @p tool.
[[nodiscard]] std::string seat_confirm_message(int tool);

/// Confirm text before MANUAL_TOOL_REMOVE with @p tool on the head.
[[nodiscard]] std::string remove_confirm_message(int tool);

} // namespace helix::indx
