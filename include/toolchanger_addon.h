// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Tool-changer dialects: the one place that knows each tool changer's extras -
// the add-on hardware klipper-toolchanger does not model (MedusaHC), and changer
// firmware that has no klipper-toolchanger at all (Z-Mod on the Creator 5 Pro).
//
// MedusaHC bolts a hotend changer onto klipper-toolchanger, which swaps a whole
// toolhead, and `toolchanger.tool_number` is simply whatever SELECT_TOOL last
// set. A hotend changer swaps only the hot end, which brings two things the
// toolchanger object cannot answer:
//
//   1. Which tool is PHYSICALLY on the head. MedusaHC ships toolchanger.cfg with
//      `verify_tool_pickup: False`, so klipper-toolchanger never checks; the
//      truth lives in dock sensors. A failed pickup leaves tool_number claiming
//      a tool that is not there.
//   2. A filament feeder. Only the hot end travels, so the filament is held by a
//      servo gripper on the frame that has to be released around a swap.
//
// This module is the ONLY place that knows each machine's status objects and
// swap commands. AmsBackendToolChanger and the subscription builder ask these
// functions and never name a machine.
//
// Adding a machine means adding one Provider to the table in
// toolchanger_addon.cpp - no call site changes.

#include "core/tool_number_style.h"
#include "json_fwd.h"
#include "macro_choice.h"
#include "toolhead_style.h"

#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace helix {
class PrinterDiscovery;
}

namespace helix::toolchanger_addon {

using helix::kAutoMacro;

/// Filament feeder on the frame. Default-constructed is the "no feeder" answer,
/// so a tool changer nobody told anything exposes nothing.
struct Feeder {
    bool present = false;
    std::string provider_name; ///< Machine it came from, for logs and the UI
    /// What the buttons actually send: the detected default, or the user's pick.
    std::string open_gcode;  ///< Releases the filament; empty when no feeder
    std::string close_gcode; ///< Re-grips it; empty when no feeder
    /// What detection chose, ignoring any override. Restored when the user
    /// picks "auto" again, so migrating to a controller that registers the
    /// native command is picked up without revisiting this setting.
    std::string detected_open;
    std::string detected_close;
    /// The user's stored choice: kAutoMacro, or an explicit macro name.
    std::string open_choice{kAutoMacro};
    std::string close_choice{kAutoMacro};
    /// Options for the settings picker: kAutoMacro followed by the plausible
    /// macros this printer reports. Empty when there is nothing to choose from.
    std::vector<std::string> macro_options;
};

/// What the add-on's own sensors say is on the head. Authoritative over
/// `toolchanger.tool_number` when a provider is present.
struct ToolReading {
    /// 0..N-1 mounted, -1 nothing on the head, -2 the sensors cannot tell.
    /// nullopt when this frame did not name it. Moonraker republishes only the
    /// fields that CHANGED, so a frame silent about the carriage is not a frame
    /// reporting an empty one - the same rule `docks` below is written to.
    std::optional<int> current_tool;
    /// current_tool == -2. A distinct state from "no tool": the machine does not
    /// KNOW, and acting on a guess would drive the carriage into a dock.
    bool sensor_error = false;
    /// The controller published `sensor_error` itself rather than us deriving it
    /// from -2. Only [medusahc] publishes the flag, and only the flag is a fault on
    /// its own: -2 is one value for two answers, a pin fault and "the switch
    /// pattern matches no settled configuration". A swap in flight is always the
    /// second, because the tool is between its dock and the head.
    bool sensor_error_reported = false;
    /// The frame carried the controller's `sensor_error` flag at all, true or
    /// false. Without it, sensor_error_reported = false says nothing.
    bool sensor_error_named = false;
    /// The machine's raw phase word, or empty when the frame did not say:
    /// MedusaHC's `operation` (idle/changing/dropping/picking), or Z-Mod's.
    std::string operation;
    /// Irbis3D's `last_error`: the message its last failed operation latched,
    /// empty once the next operation begins. nullopt when the frame did not
    /// name it.
    std::optional<std::string> last_error;
    /// The tool the controller's current or last operation was moving to (or,
    /// for a park, the tool being parked); -1 for none. nullopt when the frame
    /// did not name it.
    std::optional<int> target_tool;
    /// True when this frame carried a phase word that names the swap DIRECTION
    /// (dropping vs picking). False when it carried none. Available from the first
    /// status frame, unlike the phase words themselves, which only appear once a
    /// swap is already running - so this is what a caller keys on to decide what
    /// it can render BEFORE anything moves.
    bool phase_names_direction = false;
    /// 0 when this frame carried no tool count.
    int tool_count = 0;
    /// Per-dock occupancy, indexed by tool number: true seated, false empty,
    /// nullopt not reported in this frame. EMPTY when the frame carried no dock
    /// state at all - which is not the same answer as "every dock is vacant",
    /// and callers must not conflate them: Moonraker republishes only the fields
    /// that CHANGED.
    ///
    /// Spelled `sensors` ({"e":1,"t0":1,...}) on the wire.
    std::vector<std::optional<bool>> docks;
    /// Whether anything is on the head at all (`sensors.e`).
    /// nullopt when the frame did not say.
    std::optional<bool> head_loaded;
    /// Frame-side gripper released. nullopt when this machine does not report it
    /// at all. [medusahc] publishes `feeder_open`, so in practice every machine
    /// carrying it fills this in; the nullopt case is a
    /// changer with no such extra. The difference between "closed" and "never
    /// said" is what decides whether the step bar can name the release/grip
    /// phases (see AmsBackendToolChanger::get_operation_step_model).
    std::optional<bool> feeder_open;
    /// Per-head filament switch, indexed by tool number: true filament in the
    /// head, false none, nullopt not reported in this frame (WonderMaker ZR's
    /// filament<n> switches on the tool boards). Same delta rule as `docks`.
    std::vector<std::optional<bool>> head_filament;
};

/// How a swap is commanded on a machine where klipper-toolchanger is not the
/// one doing it. Default-constructed - `present` false - means the printer has
/// [toolchanger] and its SELECT_TOOL/UNSELECT_TOOL own the swap.
///
/// `present` is also the tool-mapping answer: these commands name the physical
/// tool outright, and klipper-toolchanger's ASSIGN_TOOL does not reach them,
/// so a remap has to rewrite the job file instead.
struct ToolCommands {
    bool present = false;
    std::string provider_name; ///< Machine it came from, for logs
    /// Prefixed to the tool number: "T" sends T0, T1, ... Empty when absent.
    std::string select_prefix;
    /// Unmounts whatever is on the head; may be several lines. Empty when the
    /// machine has no such command and the tool can only be swapped for another.
    std::string unselect;
    /// klipper-toolchanger runs beside these commands, so INITIALIZE_TOOLCHANGER
    /// exists even though it does not drive the swap.
    bool initialize_available = false;
    /// Homing initializes the changer, so one that is uninitialized only because nothing
    /// is homed yet takes a tool change: the change homes first.
    bool homing_initializes = false;
    /// The firmware can point T<n> at another head, so only select_prefix is sure of the head
    /// it names.
    bool remaps_tool_gcode = false;
};

/// Presence of an add-on dock sensor. When set, read_tool() is worth calling on
/// every status frame and its answer beats toolchanger.tool_number.
struct ToolSensor {
    bool present = false;
    std::string provider_name;
};

/// Material and colour for one slot, as the firmware stores them.
struct SlotMaterial {
    std::string material;             ///< Empty when the firmware has none set
    std::optional<std::uint32_t> rgb; ///< nullopt when unset or unparseable
    /// Per-head filament presence, nullopt when the frame did not say.
    std::optional<bool> filament_present;
};

/// What a firmware material source said in one status frame. Each field is
/// nullopt when the frame did not carry it: Moonraker republishes only what
/// CHANGED, so absence is never "cleared".
struct MaterialReading {
    std::optional<std::vector<std::optional<SlotMaterial>>> slots;
    std::optional<std::vector<std::string>> valid_types;
    std::optional<std::vector<std::pair<int, std::uint32_t>>> palette; ///< (index, 0xRRGGBB)
};

/// A changer whose firmware stores each slot's material and colour itself.
/// Default-constructed means HelixScreen's own store is the only one.
struct MaterialSource {
    bool present = false;
    std::string provider_name;
    /// Gcode that stores @p type and @p rgb for @p slot_index (0-based). @p type
    /// must already be one of the firmware's valid types, safe for a gcode line,
    /// and @p rgb one of its palette colours.
    std::string (*write_gcode)(int slot_index, const std::string& type,
                               std::uint32_t rgb) = nullptr;
    /// Gcode that stores "nothing set" for @p slot_index, or nullptr when the
    /// firmware keeps no such value (Z-Mod: every head is some type in some
    /// colour). Without one, a Clear writes nothing to the firmware and the lane
    /// record says the lane is unset over what the firmware states.
    std::string (*clear_gcode)(int slot_index) = nullptr;
};

/// Filament feed through a changer's own shim, where the firmware offers one.
/// Default-constructed means a head's Load is only a tool mount.
struct ToolFeed {
    bool present = false;
    std::string provider_name; ///< Machine it came from, for logs
    /// The gcode that feeds head n, indexed by head. An empty entry means the
    /// printer published nothing to feed that head with; callers refuse rather
    /// than build a command of their own.
    std::vector<std::string> head_gcode;
    /// The gcode that unloads head n, same indexing. Empty entries (or an empty
    /// vector) mean the firmware has no unload for that head.
    std::vector<std::string> head_unload_gcode;
    /// Feeding or unloading a docked head mounts it first, so each is a tool change.
    bool mounts_head = false;

    /// The unload command for @p head, or empty when there is none.
    [[nodiscard]] const std::string& unload_for(int head) const {
        static const std::string kNone;
        return head >= 0 && static_cast<size_t>(head) < head_unload_gcode.size()
                   ? head_unload_gcode[static_cast<size_t>(head)]
                   : kNone;
    }
    /// Whether any head has an unload command.
    [[nodiscard]] bool has_unload() const {
        for (const auto& g : head_unload_gcode) {
            if (!g.empty()) {
                return true;
            }
        }
        return false;
    }
};

/// What a filament feeder with one channel per lane said in one status frame. Each
/// field is empty when the frame did not carry it: Moonraker republishes only what
/// CHANGED.
struct LaneFeedReading {
    /// Tool number to the feeder channel serving it. A tool missing here is not fed.
    std::optional<std::map<int, int>> tool_channels;
    /// Filament at the feeder, by channel number. It says nothing about the nozzle:
    /// a lane can hold filament that was never fed that far.
    std::optional<std::map<int, bool>> channel_filament;
    std::optional<int> channel; ///< The channel the feeder is working on
    std::optional<bool> loading;
    std::optional<bool> unloading;
};

/// A changer whose firmware runs such a feeder. Default-constructed means none.
struct LaneFeed {
    bool present = false;
    std::string provider_name; ///< Machine it came from, for logs
    std::optional<LaneFeedReading> (*read)(const nlohmann::json& status) = nullptr;
};

/// The lane feeder this printer has, or an absent capability.
LaneFeed resolve_lane_feed(const PrinterDiscovery& hw);

/// The feed this printer offers, or an absent capability.
ToolFeed resolve_tool_feed(const PrinterDiscovery& hw);

/// Whether this printer moves filament only through the mounted tool, so a load
/// or unload has to mount the tool first (mount_feed_sequence.h).
bool feeds_through_mount(const PrinterDiscovery& hw);

/// The head this printer's add-on carries (MedusaHC's own), or AUTO when it says nothing.
ToolheadStyle head_style(const PrinterDiscovery& hw);

/// The firmware material source this printer has, or an absent capability.
MaterialSource resolve_material_source(const PrinterDiscovery& hw);

/// Pull a material reading out of a status frame. nullopt means no news.
std::optional<MaterialReading> read_materials(const nlohmann::json& status, int max_slots);

/// Whether any provider claims this printer.
bool present(const PrinterDiscovery& hw);

/// True only for a non-empty list where every name has the generated shape ("T0".."T5").
bool tools_named_by_gcode(const std::vector<std::string>& tool_names);

/// Gcode when the printer runs klipper-toolchanger (`has_tool_changer()`), every
/// `[tool]` section is named T<n>, and no provider here claims it but one whose
/// machine is labeled that way (Sovol M1D); Physical
/// otherwise. Discovery invents T<n> names for a multi-extruder printer with no
/// `[tool]` sections, and those say nothing about how the machine is labeled.
helix::ui::ToolNumberStyle tool_number_style(const PrinterDiscovery& hw);

/// Whether the Z-Mod Creator 5 changer row claims this printer: `zmod_color`
/// plus the carriage grab buttons. The AD5X Z-Mod also publishes `zmod_color`
/// but has no carriage buttons, so it cannot match. Backend selection asks this
/// to tell Z-Mod's afclite AFC shim (which publishes the `AFC` objects an AFC
/// panel wants) from a machine that is really a head changer.
bool zmod_c5_present(const PrinterDiscovery& hw);

/// Whether this is a WonderMaker ZR Ultra / ZR Ultra-S: the row whose own
/// T<n> macros swap its four heads. The tool offset model asks this too: the
/// printer keeps each head's offset in its own save_variables.
bool wondermaker_zr_present(const PrinterDiscovery& hw);

/// Whether the firmware picks each tool's lane itself at print time. Z-Mod's
/// afclite, a lane-picking shim that publishes AFC-shaped objects, asks for the
/// lanes in its own material prompt when the print starts, and refuses SET_MAP.
/// Z-Mod's built-in AFC emulation does not: it takes the print's map from the
/// print start (helix::print_start) and keeps SET_MAP's lane map.
bool firmware_picks_lanes_at_print(const PrinterDiscovery& hw);

/// The Z-Mod Creator 5 provider row's name, so callers holding machine_name()
/// or a ToolSensor's provider_name can ask whether the active row speaks the
/// Z-Mod dialect — whose swap phases arrive as gcode-response markers rather
/// than a status object's phase word.
inline constexpr const char* kZmodC5ProviderName = "Creator 5 Pro";
/// Provider name of the WonderMaker ZR Ultra row.
inline constexpr const char* kZrProviderName = "WonderMaker ZR";

/// Classify one gcode-response line from Z-Mod's Creator 5 changer macros into
/// the phase word the changer state machine consumes. Z-Mod narrates a swap
/// through respond_info lines — the grab/unload retry loops ("Grab attempt for
/// T0: 1 of 5...") and the per-head offset echoes that bracket `_T_IN` /
/// `_T_OUT` ("X-Offset: 0.0000 _T_IN") — and each marker spells the swap
/// direction, so each maps onto the picking/dropping vocabulary the MedusaHC
/// controllers publish. nullopt for every other console line. If a firmware
/// build does not echo the markers, nothing matches and the operation step bar
/// stays suppressed — a marker that never arrives cannot paint a wrong step.
std::optional<ToolReading> parse_zmod_marker(const std::string& line);

/// Classify one line of Z-Mod's T_INFO output (`T_INFO` is read-only: it
/// answers state, it moves nothing). Each tool row is one dock/carriage fact —
/// "T1: HEAD" puts tool 1 on the carriage, "T0: home" seats it in its dock,
/// "ERROR (both)" is a sensor fault, "?" is no news for that tool — so each
/// line applies on its own and no block buffering is needed. The `Offset:`
/// line closes the block (it is always last), which is the only place the
/// answer "nothing is on the carriage" can be stated: every tool row said
/// `home` and none said HEAD. nullopt for every other console line.
std::optional<ToolReading> parse_zmod_tinfo_line(const std::string& line, bool& block_ended_out);

/// One step of a changer firmware's extruder calibration, as its console lines report it.
/// Two dialects are read: Z-Mod's Creator 5 calibration (`_T_CALIBRATE_EXTRUDERS`, run by
/// `CALIBRATE_EXTRUDERS`) with its `[CALIB]` lines, and the ZR macro's save confirmation.
struct ChangerCalibrationStep {
    enum class Kind {
        Started,  ///< "[CALIB] T1: ...": measuring has begun on this target
        Skipped,  ///< "[CALIB] T1: Skipped (parameter T1=0)": left out by the T<n>=0 flag
        Measured, ///< "[CALIB] T1: X=.. Y=.. Z=..": the target's position, in microns
        Complete, ///< "Calibration complete.": offsets are written
        Stored,   ///< "T1: X=.. Y=.. Z=..", untagged: the head's position as
                  ///< extruder.json now holds it, measured this run or kept
        Saved,    ///< "Tool offsets: X, Y and Z of all tools saved": the ZR's whole run
    };
    Kind kind = Kind::Started;
    /// The head 0..3, or -1 for the calibration station ("TS") and for Complete.
    int tool = -1;
    bool station = false; ///< The line is about the station ("TS"), not a head
    std::optional<int> x_um;
    std::optional<int> y_um;
    std::optional<int> z_um;
    /// Stored: this is the summary's last line, so every head's has arrived
    bool closes_summary = false;
};

/// Classify one gcode-response line of Z-Mod's extruder calibration. The
/// station is measured first, then each head in turn; a Measured head line
/// carries the head's absolute position, which Z-Mod writes to extruder.json.
/// After the completion sentence Z-Mod echoes every head's stored position,
/// T0 through T3, skipped heads included, as untagged Stored lines: the only
/// place a client can read extruder.json back, since Moonraker serves no root
/// that holds it and the zmod_color object publishes none of it. A Stored line
/// reads like any "T<n>: X=" text, so only a caller that has just seen the
/// completion sentence may take it as one. A summary-shaped line whose numbers
/// do not read is still Stored, with those axes empty.
/// The Russian-language build words Skipped and Complete differently, so those
/// two key on the parts that are the same in both: the `T<n>=0)` tail, and the
/// English or Russian completion sentence. nullopt for every other console line.
std::optional<ChangerCalibrationStep> parse_changer_calibration_line(const std::string& line);

/// One head's offset from Z-Mod's stored summary, relative to T0, in microns.
struct ChangerHeadOffset {
    int tool = -1;
    int x_um = 0;
    int y_um = 0;
    int z_um = 0;
    /// The head every offset is measured from, zero on every axis by definition
    bool reference = false;
};

/// Each head's offset out of one run's Stored lines: its stored position minus
/// T0's, the X/Y offset Z-Mod's tool change applies (zmod_color.py _T_IN), with
/// Z on the same footing. T0 first. Nullopt unless every head the summary
/// carries (T0..T3) is there exactly once: a summary with a garbled or missing
/// line shows nothing rather than a partial or shifted table.
std::optional<std::vector<ChangerHeadOffset>>
changer_calibration_offsets(const std::vector<ChangerCalibrationStep>& stored);

/// What Z-Mod's afclite shim said in one status frame. The object is the
/// firmware's own AFC compat surface; the fields read here are the ones whose
/// semantics a boolean or the bundle evidence fixes. `current_state` is
/// deliberately carried as an opaque word: its vocabulary beyond "idle" is
/// unverified, so callers log it rather than act on it.
struct AfcStateReading {
    std::string current_state; ///< As published; empty when the frame did not say
    bool error_state = false;  ///< The shim's own fault flag
    std::string message;       ///< Its fault text, when it sent one
    /// `lanes[].map` verbatim ("T0", "T2", ...; a list joined as "T0,T2"), indexed by lane; empty
    /// when the frame carried no lane table. Read-only visibility: the lane→tool relation is the
    /// firmware's own, and what it means for head indices is exactly what a field capture has to
    /// settle before anything acts on it.
    std::vector<std::string> lane_maps;
};

/// Pull an AfcStateReading out of a Moonraker status frame carrying the
/// `zmod_afclite` (or its `AFC` alias) object, or the built-in emulation's
/// `AFC`. nullopt when the frame carried neither object.
std::optional<AfcStateReading> read_afc_state(const nlohmann::json& status);

/// One afclite lane's Spoolman spool as its `AFC_lane <name>` object publishes
/// it; spool_id 0 when the lane has none.
struct AfcLaneSpool {
    std::string lane; ///< The shim's lane name ("E0" is head 0)
    int spool_id = 0;
};

/// The `spool_id` of every `AFC_lane <name>` object a status frame carries.
/// nullopt when it carried none: a frame without the field is not a clearing.
std::optional<std::vector<AfcLaneSpool>> read_afc_lane_spools(const nlohmann::json& status);

/// The dock sensor this printer exposes, or an absent capability.
ToolSensor resolve_tool_sensor(const PrinterDiscovery& hw);

/// Gcode that brushes the mounted tool's nozzle clean, or empty when the
/// printer has no such command.
std::string clean_nozzle_gcode(const PrinterDiscovery& hw);

/// A temperature floor the controller's resume command enforces: before a
/// print it paused may resume onto a tool it must pick again, that tool's
/// nozzle must be ABOVE min_nozzle_c.
struct ResumeRule {
    int min_nozzle_c = 0; ///< 0 for a controller with no such rule
    std::string command;  ///< the controller command that enforces it
};

/// This printer's controller's resume rule, whether or not its RESUME runs it.
ResumeRule resume_rule(const PrinterDiscovery& hw);

/// Whether @p rule binds: the printer's RESUME macro, as configfile reports
/// it, runs the command that enforces it. Wiring RESUME to that command is an
/// install step the owner may skip, so a rule with no caller is no rule.
bool resume_rule_in_force(const ResumeRule& rule);

/// Each tool's extruder, in slot order, where the tools are heads that never
/// leave the machine (IDEX, several hot ends on one carriage): extruders and no
/// changer of any kind, so Klipper's active extruder is the active tool. Empty
/// for klipper-toolchanger, for any provider here, and for a printer with
/// `tool` objects of its own, whose heads may dock.
std::vector<std::string> fixed_head_extruders(const PrinterDiscovery& hw);

/// The swap commands this printer needs, or an absent capability meaning
/// klipper-toolchanger is there and owns them.
ToolCommands resolve_tool_commands(const PrinterDiscovery& hw);

/// A macro package that wraps klipper-toolchanger's SELECT_TOOL in `<prefix><n>`
/// commands (offsets, standby temperatures, a failed-change guard) and expects
/// every tool change to go through them. klipper-toolchanger still runs
/// underneath, so ASSIGN_TOOL, UNSELECT_TOOL and the tool listing are unchanged,
/// unlike ToolCommands, which replaces klipper-toolchanger's swap. Default-
/// constructed means a mount is klipper-toolchanger's own SELECT_TOOL.
struct SwapMacro {
    bool present = false;
    std::string provider_name; ///< Package it came from, for logs
    std::string select_prefix; ///< "T" sends T0, T1, ...
    /// Tool numbers whose command the printer defines.
    std::vector<int> numbers;

    /// Whether `<select_prefix><number>` exists on this printer.
    [[nodiscard]] bool has_command(int number) const;
};

/// The macro package wrapping this printer's tool change, or an absent capability.
SwapMacro resolve_swap_macro(const PrinterDiscovery& hw);

/// Machine name for logs and the AMS unit label ("MedusaHC"), or empty.
std::string machine_name(const PrinterDiscovery& hw);

/// The feeder this printer exposes, or an absent capability.
///
/// @param open_override,close_override User-chosen macro names. "auto" (or
///        empty) keeps the detected default, which prefers the controller's
///        native command when the printer has it. A name that is not actually
///        on the printer is still honoured: the user may know something
///        discovery does not, and Klipper's own error is the honest signal.
Feeder resolve_feeder(const PrinterDiscovery& hw, const std::string& open_override = "auto",
                      const std::string& close_override = "auto");

/// Macros on this printer that could plausibly drive a feeder, for the picker
/// in AMS settings. Sorted, and deliberately filtered: a printer has hundreds of
/// macros and a raw list is unusable.
std::vector<std::string> feeder_macro_candidates(const PrinterDiscovery& hw);

/// Klipper status objects that must be subscribed for read_tool() to ever
/// return a value. Empty when no provider matches.
std::vector<std::string> required_status_objects(const PrinterDiscovery& hw);

/// Pull an authoritative reading out of a Moonraker status frame. nullopt means
/// "no news" - either this printer has no add-on, or this frame simply carried
/// none of its fields. Callers must treat nullopt as no news, never as cleared:
/// Moonraker only republishes fields whose value CHANGED.
std::optional<ToolReading> read_tool(const nlohmann::json& status);

/// read_tool() for the matched provider @p provider_name (ToolSensor::provider_name).
/// Readers whose objects are not unique to their machine (WonderMaker ZR reads
/// save_variables and plain filament switches) run only for their own row.
std::optional<ToolReading> read_tool(const nlohmann::json& status, std::string_view provider_name);

/// Whether a reading's sensor_error names a fault the user must act on, rather
/// than the transitional geometry every swap produces.
///
/// `current_tool == -2` is one value for two answers upstream: a pin that read
/// neither 0 nor 1, and a switch pattern matching none of the settled
/// configurations. A tool in transit between its dock and the head is always the
/// second. So only a flag the controller published itself, or a -2 it still
/// reports once at rest, is a fault.
///
/// Irbis3D's flag is a latch on the last operation, cleared only when the next
/// one begins, while its current_tool follows the dock sensors live. At rest, a
/// flag beside a definite carriage reading (-1 or a tool) describes a past
/// failure: the sensors can tell which tool is mounted.
[[nodiscard]] bool sensor_error_is_fault(const ToolReading& reading, bool swap_in_flight);

} // namespace helix::toolchanger_addon
