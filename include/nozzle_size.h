// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// What nozzle is on each head, and whether the user can change it.
//
// Mainline Klipper reads `nozzle_diameter` from [extruderN] once at startup and
// has no command to change it. Some firmwares report a live diameter, accept a
// command that changes it, or keep their own per-head record. This module is
// the ONLY place that knows those mechanisms. Generic code asks nozzle_capability()
// and head_nozzle() and never names a firmware.
//
// Detection is by capability: a mechanism matches because its command or record
// is present, never because of a board name. Adding a mechanism means adding
// one branch to head_mechanism() in nozzle_size.cpp.

#include <array>
#include <functional>
#include <optional>
#include <string>
#include <vector>

#include "hv/json.hpp" // JSON_HPP_OK: ChangePlan carries the vendor call's params

namespace helix {
class IMoonrakerClient;
class PrinterState;
} // namespace helix

namespace helix::nozzle_size {

/// The diameter a consumer assumes when nothing reports one.
inline constexpr double kDefaultNozzleMm = 0.4;

/// The sizes offered where the printer accepts any value.
inline constexpr std::array<double, 9> kCommonSizes = {0.2, 0.25, 0.3, 0.4, 0.5,
                                                       0.6, 0.8,  1.0, 1.2};

/// What the printer's command list said about the nozzle-size command.
enum class CommandProbe {
    Unknown, ///< not asked yet, or the answer did not arrive
    Absent,  ///< the printer does not register it
    Present, ///< the printer registers it
};

/// How a head's size is changed.
enum class Mechanism {
    None,             ///< read-only
    ConfigEdit,       ///< edit [extruderN] nozzle_diameter, then restart Klipper
    ConfigAndCommand, ///< save nozzle_diameter to the config, then SET_NOZZLE_DIAMETER: no restart
    KlipperCommand,   ///< a registered SET_NOZZLE_DIAMETER, effective at once
    VendorRpc,        ///< the firmware's own per-head record and call
};

/// Everything the mechanisms decide from. Vectors are indexed by tool number
/// (the N of [extruderN]); a missing or unreported entry is nullopt.
struct PrinterInputs {
    /// `nozzle_diameter` of each [extruderN] in configfile.settings.
    std::vector<std::optional<double>> config_diameters;
    /// `nozzle_diameter` each extruder object reports at runtime. One entry per
    /// extruder the printer has, nullopt while it reports nothing.
    std::vector<std::optional<double>> live_diameters;
    /// The flow type each extruder reports ("" while it reports none).
    std::vector<std::string> live_volume_types;
    /// The flow type the user stated for each extruder ("standard" or "high_flow";
    /// "" while they have not). Klipper has no such setting, so HelixScreen keeps it.
    std::vector<std::string> stored_volume_types;
    /// A print is running or paused.
    bool printing = false;
    /// Klippy is ready. A config edit's RESTART does not clear a shutdown or an error
    /// (an MCU still in shutdown stays so), so the edit would time out and be reverted.
    bool klippy_ready = true;
    /// Whether the printer registers SET_NOZZLE_DIAMETER, as discovery's query found.
    /// Unknown holds every head read-only: the config is not edited on a guess.
    CommandProbe size_command = CommandProbe::Unknown;
    /// The command changes the value only until the next restart (Kalico's does:
    /// `DIAMETER=`, nothing saved), so on its own it does not set the nozzle. The
    /// config is saved as well and the command makes it effective now.
    bool size_command_runtime_only = false;
    /// The printer is of a kind that keeps a nozzle record per head, but none has
    /// reported yet: the heads stay read-only until one does.
    bool vendor_records_pending = false;
    /// Whether the firmware keeps a nozzle record per head (diameter plus flow type).
    bool vendor_records_present = false;
    /// The diameters that firmware accepts, in mm.
    std::vector<double> vendor_choices;
    /// Whether firmware owns the Klipper config, so HelixScreen may not edit it.
    bool config_supervised = false;
};

struct HeadCapability {
    int extruder_index = 0;        ///< the N of "extruderN": a head is a physical extruder
    std::string extruder;          ///< "extruder", "extruder1"
    std::optional<double> current; ///< live field if reported, else config
    bool settable = false;
    Mechanism mechanism = Mechanism::None;
    bool restart_required = false; ///< the change applies after a Klipper restart
    bool idle_only = false;        ///< refused while printing or paused
    std::vector<double> choices;   ///< sizes the user may pick
    /// Flow types the head can be set to ("Standard", "High Flow"); empty where
    /// the printer has no such choice.
    std::vector<std::string> flow_variants;
    std::string read_only_reason; ///< why the size cannot change; "" when it can; untranslated
    std::string flow_current;     ///< the variant the head is on, "" while unknown
    bool flow_changeable = false; ///< the flow type can be changed now
    std::string flow_note;        ///< why not, untranslated; "" when it can
};

struct Capability {
    std::vector<HeadCapability> heads;
};

/// The one live-over-config rule: a live diameter that is finite and positive
/// wins; otherwise the config's, if that is usable; otherwise nothing.
[[nodiscard]] std::optional<double> resolve(std::optional<double> live,
                                            std::optional<double> config);

/// The one live-over-stored rule for a flow type: a type the firmware reports
/// ("" when it reports none) wins, else the user's stored one. "" means nobody has
/// said: neither the firmware nor the user.
[[nodiscard]] std::string resolve_volume_type(const std::string& live, const std::string& stored);

/// The flow type of extruder @p extruder_index ("standard" or "high_flow") by that
/// rule; "" while it is unknown, and for a head the printer does not have.
[[nodiscard]] std::string head_volume_type(const PrinterInputs& inputs, int extruder_index);

/// Which heads the printer has and how each is changed. Pure.
[[nodiscard]] Capability nozzle_capability(const PrinterInputs& inputs);

/// The nozzle on extruder @p extruder_index: the single answer every consumer
/// reads. nullopt for a head the printer does not have or that reports nothing.
[[nodiscard]] std::optional<double> head_nozzle(const PrinterInputs& inputs, int extruder_index);

/// The nozzle behind tool @p tool. @p tool_extruders names the extruder each tool
/// heats (ToolState::extruder_name_for_tool; "" for none). Where tools are lanes
/// into one nozzle every tool resolves to that head. An empty list means a tool
/// is its own head.
[[nodiscard]] std::optional<double>
head_nozzle_for_tool(const PrinterInputs& inputs, const std::vector<std::string>& tool_extruders,
                     int tool);

/// What to do to change a head's nozzle. The caller executes it.
struct ChangePlan {
    enum class Kind {
        KlipperCommand,    ///< send @c gcode
        VendorRpc,         ///< call @c method with @c params through the filament backend
        ConfigEdit,        ///< edit @c section / @c key to @c value, then restart Klipper
        ConfigThenCommand, ///< edit @c section / @c key to @c value with no restart, then send @c
                           ///< gcode
        StoredFlow,        ///< keep @c value (a volume type) for @c extruder_index in settings
        Refused,           ///< do nothing; @c reason says why, untranslated (wrap in lv_tr)
    };
    Kind kind = Kind::Refused;
    std::string gcode; ///< KlipperCommand, ConfigThenCommand: the command to send
    std::string method;
    nlohmann::json params;
    std::string section;
    std::string key;
    std::string value;
    std::string reason;
    int extruder_index = -1;
    bool restart_required = false; ///< mirrors the head's capability
};

/// How to give extruder @p extruder_index a nozzle of @p mm. Pure.
[[nodiscard]] ChangePlan plan_change(const PrinterInputs& inputs, int extruder_index, double mm);

/// How to put extruder @p extruder_index on the flow variant named @p variant (one
/// of HeadCapability::flow_variants). Only a head whose capability lists some.
[[nodiscard]] ChangePlan plan_flow_change(const PrinterInputs& inputs, int extruder_index,
                                          const std::string& variant);

/// Whether a printer.gcode.help reply (the whole JSON-RPC envelope) lists the
/// command that changes the nozzle size; nullopt when the reply carries no list.
[[nodiscard]] std::optional<bool> help_lists_size_command(const nlohmann::json& response);

/// Asks the printer which commands it registers and records whether it has the
/// nozzle-size command (size_command_state()). Called once per discovery.
void probe_size_command(IMoonrakerClient& client);

/// What the last probe found. Safe from any thread.
[[nodiscard]] CommandProbe size_command_state();

/// Asks again when the last probe left the answer unknown and none is in flight, so a
/// printer whose first answer was lost is not read-only for the rest of the session.
void reprobe_size_command_if_unknown(IMoonrakerClient& client);

/// Called, on the main thread, each time a probe settles Absent or Present. One listener;
/// an empty function clears it.
void set_size_command_listener(std::function<void()> listener);

/// Records a probe's answer; the probe calls it, and tests set it directly.
void set_size_command_state(CommandProbe state);

/// What to ask the user before executing @p plan to @p mm; nullopt where the
/// change needs no confirmation. Untranslated (wrap in lv_tr). For a ConfigEdit
/// it is the sentence the shared config-rewrite dialog (confirm_config_rewrite)
/// puts before its "Klipper restarts" tail.
[[nodiscard]] std::optional<std::string> confirm_message(const ChangePlan& plan, double mm);

/// "0.4 mm": a size as it is shown.
[[nodiscard]] std::string size_text_mm(double mm);

/// Keeps the flow type of a StoredFlow @p plan in the settings.
void apply_stored_flow(const ChangePlan& plan);

/// PrinterInputs as the running app knows the printer.
[[nodiscard]] PrinterInputs inputs_from_state(PrinterState& state);

/// head_nozzle() of the head @p extruder (a Klipper extruder name) as the running app knows
/// it; nullopt while unknown.
[[nodiscard]] std::optional<double> nozzle_on_extruder(PrinterState& state,
                                                       const std::string& extruder);

} // namespace helix::nozzle_size
