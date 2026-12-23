// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "filament_database.h"
#include "json_fwd.h"
#include "macro_param_cache.h"
#include "macro_params.h"
#include "print_lifecycle_state.h"

#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <unordered_set>

namespace helix {
class IMoonrakerAPI;
}
struct MoonrakerError;

namespace helix {

class PrinterDiscovery;

/// Build a G-code string from a macro name and parameter result.
/// Generates SET_GCODE_VARIABLE commands for variable overrides,
/// then the macro call with inline params: KEY=VALUE, or KEYVALUE when the
/// macro is a traditional command such as M604.
[[nodiscard]] std::string build_macro_gcode(const std::string& macro_name,
                                            const MacroParamResult& result);

/// Execute a macro via IMoonrakerAPI with the given parameters.
/// Builds gcode via build_macro_gcode() and sends via api->execute_gcode().
///
/// @p hw is required rather than defaulted because it decides how a FAILED rpc
/// is reported: a macro that restarts the host never acks, and calling that a
/// failure is the bug classify_macro_rpc_failure() exists to stop. A defaulted
/// parameter would let a call site added later silently opt back into it.
///
/// @param caller_tag Log tag for spdlog messages (e.g., "[MacrosPanel]")
/// @param hw         This printer's discovery, for the wrapped-restart check.
void execute_macro_gcode(IMoonrakerAPI* api, const std::string& macro_name,
                         const MacroParamResult& result, const char* caller_tag,
                         const PrinterDiscovery& hw);

/// How a whole-material preheat heats the printer.
enum class MaterialPreheatMode {
    TEMPERATURES,            ///< No macro assigned: send the preset temperatures.
    TEMPERATURES_THEN_MACRO, ///< Send the temperatures, then run the additive macro.
    MACRO_ONLY,              ///< The macro sets every temperature itself.
    MACRO_MISSING,           ///< Assigned, but this printer lacks it: send nothing, and say so.
    MACRO_UNCONFIRMED,       ///< Assigned, but the printer has not reported its macros yet:
                             ///< send nothing, and say the printer is not ready.
    MACRO_HELD_BY_JOB,       ///< Assigned, but a job holds the machine: send the temperatures.
};

struct MaterialPreheatPlan {
    MaterialPreheatMode mode;
    std::string macro; ///< Empty for TEMPERATURES.

    /// True when nothing is sent and a notice says why (MACRO_MISSING,
    /// MACRO_UNCONFIRMED). A caller that shows a selection makes nothing look
    /// selected for a plan like this.
    [[nodiscard]] bool refused() const {
        return mode == MaterialPreheatMode::MACRO_MISSING ||
               mode == MaterialPreheatMode::MACRO_UNCONFIRMED;
    }
};

/// Decide a material preheat from its override, this printer's macros and the
/// print lifecycle. Material overrides are shared across printers, so an
/// assigned macro may exist on another printer only; that plans MACRO_MISSING,
/// never a macro send. Until the printer reports its objects (PrinterDiscovery
/// ::objects_reported()), its macro list is no observation: the plan is
/// MACRO_UNCONFIRMED, whichever macros it will turn out to have. While
/// job_holds_machine(lifecycle), a macro the printer does define plans
/// MACRO_HELD_BY_JOB: the job did not ask for its G-code.
[[nodiscard]] MaterialPreheatPlan plan_material_preheat(const filament::MaterialOverride* override,
                                                        const PrinterDiscovery& hw,
                                                        PrintState lifecycle);

/// Carry out @p plan. The temperature sender runs synchronously, before an
/// additive macro, or alone for TEMPERATURES and MACRO_HELD_BY_JOB. A refused
/// plan (MaterialPreheatPlan::refused()) sends nothing and shows its notice:
/// MACRO_MISSING names the macro, since the preset was set to run it and
/// heating without it would do part of what it was told not to, and
/// MACRO_UNCONFIRMED says the printer is not ready.
/// A macro that is sent gets the pre-start limit: a soak or a wipe runs for many
/// minutes, and a timeout with the printer still busy reports nothing. A macro
/// still waiting for its answer is not sent again, so a second tap on the preset
/// while it runs changes nothing.
/// Call on the UI thread; the sender is never retained. Filament-change heating
/// and individual heater controls do not use this policy.
void execute_material_preheat(IMoonrakerAPI* api, const MaterialPreheatPlan& plan,
                              const std::function<void()>& set_temperatures, const char* caller_tag,
                              const PrinterDiscovery& hw);

/// Reaches the preheat macros a send has not answered yet, for tests.
struct MaterialPreheatTestAccess {
    /// Forgets every preheat macro in flight, as a new case needs.
    static void forget_macros_in_flight();
};

/// Commands that restart the Klipper host or halt the printer. Seeds both the
/// name check below and the macro-body analysis.
[[nodiscard]] const std::unordered_set<std::string>& dangerous_command_names();

/// Commands after which the host comes back on its own (SAVE_CONFIG and the
/// restarts). A dropped rpc from one of these is a restart in progress.
[[nodiscard]] const std::unordered_set<std::string>& host_restarting_command_names();

/// Commands after which the host stays down until someone intervenes (M112 and
/// the shutdowns). A dropped rpc from one of these is a halt, not a restart -
/// telling the user "Firmware restarting..." there promises a recovery that is
/// not coming.
[[nodiscard]] const std::unordered_set<std::string>& host_halting_command_names();

/// Macro names, uppercased, whose bodies reach one of those commands - directly
/// or through other macros.
///
/// Reads `configfile.settings`, where every `gcode_macro <name>` section carries
/// its `gcode` text, and follows the call graph to a fixpoint. A name-only check
/// cannot see a wrapped restart: ZMOD's AUTO_FULL_BED_LEVEL calls _SAVE_CONFIG
/// calls SAVE_CONFIG, so the shipped "Bed Level" button restarts klippy while
/// looking inert (ghzserg/z_ad5x@204105d). Only command-position tokens count,
/// because bodies talk about these commands in RESPOND messages.
[[nodiscard]] std::unordered_set<std::string>
analyze_host_restarting_macros(const nlohmann::json& config_settings);

/// Same call-graph walk, seeded with the halting commands instead. Separate from
/// the restarting set rather than a flag on it because a macro can reach both,
/// and the two answers differ in what the user is promised afterwards.
[[nodiscard]] std::unordered_set<std::string>
analyze_host_halting_macros(const nlohmann::json& config_settings);

/// Same call-graph walk, seeded with the LED commands (SET_LED, SET_LED_EFFECT,
/// STOP_LED_EFFECTS): the macros that set lights on their own.
[[nodiscard]] std::unordered_set<std::string>
analyze_led_driving_macros(const nlohmann::json& config_settings);

/// Check if a macro name is potentially dangerous (SAVE_CONFIG, FIRMWARE_RESTART, etc.).
[[nodiscard]] bool is_dangerous_macro(const std::string& name);

/// Same, plus this printer's own macros that reach one of those commands, as
/// recorded on PrinterDiscovery during discovery. Prefer this overload wherever
/// a confirmation is being decided; the name-only form cannot see a wrapper.
[[nodiscard]] bool is_dangerous_macro(const std::string& name, const PrinterDiscovery& hw);

/// How a macro click proceeds, decided by decide_macro_run().
enum class MacroRunAction {
    ConfirmDangerous, ///< The dangerous-macro dialog must be accepted first.
    ConfirmHeldJob,   ///< A print holds the machine: confirm the macro may move over the part.
    Run,              ///< Execute now with the returned params.
    ConfirmRun,       ///< Ask "Run X?" first, then execute with the returned params.
    Prompt,           ///< Show the parameter modal, prefilled with the returned params.
    NeedsTool,        ///< Send nothing: the macro picks a tool, none is known, and nobody is asked.
    PromptUnknown,    ///< Show the free-form modal, prefilled with the returned params.
};

/// What one caller knows about the click it is dispatching. A caller that never
/// checks a flag leaves it false.
struct MacroRunRequest {
    bool dangerous = false;           ///< is_dangerous_macro() on this printer.
    bool dangerous_confirmed = false; ///< the dangerous-macro dialog was already accepted.
    bool prompt_for_params = true;    ///< false: never raise the param modal, run with no params.
    bool confirm_plain_run = false;   ///< ask "Run X?" before a run that raises no param modal.
    /// A print, running or paused, holds the machine (job_holds_machine()).
    bool job_holds_machine = false;
    bool held_job_confirmed = false; ///< the held-job dialog was already accepted.
    /// The macro controls the job itself (StandardMacros::is_print_control_macro()):
    /// cancelling or pausing a print is what a held job needs, so it is not asked.
    bool print_control = false;
    /// Candidate values for the macro's declared parameters, keyed by name.
    std::map<std::string, std::string> known_values;
    /// The number of the tool this run is for (ToolState::gcode_tool_number()). Sent as
    /// a known value under every parameter that selects_tool(), since the macro acts on
    /// the first tool without it. Unset where the tool is not known.
    std::optional<int> tool_number;
    /// This run is for one of several toolheads. A macro that selects_tool() then runs
    /// only with a tool named, by tool_number, a saved value or the user.
    bool needs_tool = false;
    /// The macro's saved defaults (MacroParamDefaults record values), keyed by
    /// name. They prefill the prompt and ride along on unattended runs — where
    /// known_values name the same parameter, the known value wins — but they
    /// never complete a run on their own: only known_values may.
    std::map<std::string, std::string> saved_values;
};

/// The action to take plus the parameters it settled on: Run and ConfirmRun
/// carry the params to send (empty unless a full known_values prefill or a
/// saved record supplied them), Prompt carries the prefill for the modal.
struct MacroRunDecision {
    MacroRunAction action = MacroRunAction::Run;
    std::map<std::string, std::string> params;
};

/// Decide how to run a macro: confirm it as dangerous, ask "Run X?", raise the
/// parameter modal, or run it now. The one rule shared by the macro panel, the
/// favorite-macro widget, the filament router and the quick buttons; each
/// caller maps the returned action onto its own dialogs and lifetime handling.
///
/// An unconfirmed dangerous macro outranks everything; next, a held job asks
/// once whether to run anything at all, since any macro may move the toolhead
/// over the part, except a macro that controls the job itself. A dialog already accepted (either
/// one) is never followed by "Run X?". A click that will raise no param modal (prompt_for_params
/// false, or the macro takes none) is a plain run, confirmed only when asked and never twice for a
/// dangerous macro; a plain run carries the saved values overlaid by known_values (the caller's
/// computed value wins on a shared name), both filtered to the macro's declared
/// names. A macro with declared parameters runs without a prompt only when
/// known_values covers every one of them, else prompts with the names it did
/// cover plus the saved values for the rest - a full saved set still prompts,
/// because a saved value is what the user last typed, not what they chose for
/// this run. An UNKNOWN macro always prompts free-form, prefilled with its
/// saved values; its plain run sends them unfiltered, since it declares no
/// names, and never sends known_values. KNOWN_PARAMS always carries at least
/// one parameter (MacroParamCache never stores an empty list as known).
///
/// The request's tool_number counts as a known value wherever the macro takes a tool.
/// With needs_tool and no tool named, a run that raises no param modal is NeedsTool
/// instead of Run or ConfirmRun; a Prompt leaves the caller to require_tool_number().
[[nodiscard]] MacroRunDecision decide_macro_run(const CachedMacroInfo& cached,
                                                const MacroRunRequest& req);

/// Whether a macro offers a "Default Parameters" editor: a declared field list
/// (KNOWN_PARAMS) or the free-form KEY=VALUE text an UNKNOWN macro runs with.
/// A KNOWN_NO_PARAMS macro never prompts, so nothing would ever show or send
/// what it saved.
[[nodiscard]] bool macro_takes_saved_defaults(MacroParamKnowledge knowledge);

/// Make the parameter dialog insist on a tool number, and stop it showing the macro's
/// own default of 0 as the hint. For the Prompt of a needs_tool run with no tool_number.
void require_tool_number(std::vector<MacroParam>& params);

/// Split a KEY=VALUE map into a MacroParamResult following the macro's declared
/// parameter shapes: declared-variable names go to result.variables (the
/// SET_GCODE_VARIABLE path), everything else to result.params (inline
/// KEY=VALUE). For callers that run with saved values instead of a modal.
[[nodiscard]] MacroParamResult
macro_param_result_from_values(const std::vector<MacroParam>& params,
                               const std::map<std::string, std::string>& values);

/// What a macro does to the Klipper host, which decides how to read a dropped rpc.
enum class MacroHostEffect {
    None,     ///< An ordinary macro. A failed rpc is a failure.
    Restarts, ///< The host goes away and comes back (SAVE_CONFIG, RESTART).
    Halts,    ///< The host goes away and stays down (M112, SHUTDOWN, EMERGENCY_STOP).
};

/// What to tell the user when a macro's G-code RPC comes back failed.
enum class MacroFailureReport {
    Error,           ///< A genuine failure. Show it.
    ExpectedRestart, ///< The host went away mid-command and is coming back.
    ExpectedHalt,    ///< The host went away mid-command and is NOT coming back.
};

/// Which effect @p name has on this printer, name check plus its own wrappers.
///
/// Halts wins a tie. A macro whose body reaches both a restart and a halt leaves
/// the host down, and promising a restart there is the failure mode this
/// distinction exists to prevent.
[[nodiscard]] MacroHostEffect macro_host_effect(const std::string& name,
                                                const PrinterDiscovery& hw);

/// Decide which of those a failed macro RPC actually is.
///
/// Klipper's SAVE_CONFIG writes printer.cfg and then restarts the host as its
/// last act, so it NEVER acknowledges the command - Moonraker fails the pending
/// `printer.gcode.script` with 503 "Klippy Disconnected". A macro that ends in
/// one (ZMOD's AUTO_FULL_BED_LEVEL, shipped as the "Bed Level" button on eight
/// presets) therefore reports a red "Bed Level failed" toast every time it
/// SUCCEEDS. Same defect as prestonbrown/helixscreen#1359, one layer out: that
/// one was the panels taking a dropped SAVE_CONFIG rpc at face value, this is
/// the macro runner doing it.
///
/// Both halves have to hold, which is why the error is inspected rather than
/// waved through on @p macro_restarts_host alone: a macro CAN be rejected
/// outright (unknown command, unhomed axis), and Klipper's own rejection text
/// arrives as a JSON-RPC error just like the disconnect does. Only the shapes a
/// vanishing host produces are absorbed; anything carrying Klipper's own
/// complaint is still a real failure and still gets said out loud.
///
/// The halt case is why this reports three outcomes rather than two. Both are
/// absorbed - the macro did what it said - but only a restart may arm
/// begin_expected_klippy_restart(), which suppresses the recovery dialog. A halt
/// needs that dialog promptly, and needs no toast of its own: the dialog says
/// everything a toast could, and says it about a printer that has stopped.
///
/// @param effect  macro_host_effect(name, hw).
/// @param err     The error the RPC came back with.
[[nodiscard]] MacroFailureReport classify_macro_rpc_failure(MacroHostEffect effect,
                                                            const MoonrakerError& err);

/// One gcode send whose failure is reported the macro way: a host that
/// restarts or halts mid-command is absorbed per classify_macro_rpc_failure(),
/// and anything else toasts "<display_name> failed".
struct MachineGcode {
    std::string gcode;
    std::string log_name;     ///< For logs: the macro or routine sent
    std::string display_name; ///< Shown in the "<name> sent" / "<name> failed" toasts
    MacroHostEffect host_effect = MacroHostEffect::None;
    /// 0 means IMoonrakerAPI::kMacroTimeoutMs.
    uint32_t timeout_ms = 0;
    /// A macro that runs for many minutes, as a heat soak does: a timeout while
    /// the printer still reports busy is the macro still running, and is not
    /// reported as a failure.
    bool long_running = false;
    /// Runs once on the main thread when the send is over, whatever the outcome:
    /// answered, failed, absorbed, refused before sending, or homing failed.
    std::function<void()> on_finished;
};

/// Send @p cmd and report its outcome. A null @p api logs and sends nothing.
void execute_machine_gcode(IMoonrakerAPI* api, const MachineGcode& cmd, const char* caller_tag);

/// Start a calibration routine from a UI entry: refused with a toast while a
/// print holds the machine, homed first (ensure_homed_then, no prompt) when
/// @p needs_home, then execute_machine_gcode(). Main thread only.
void start_calibration_gcode(IMoonrakerAPI* api, const MachineGcode& cmd, bool needs_home,
                             const char* caller_tag);

} // namespace helix
