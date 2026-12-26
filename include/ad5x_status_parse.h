// include/ad5x_status_parse.h
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "json_fwd.h"
#include "zmod_direct_feed.h"

#include <array>
#include <map>
#include <optional>
#include <string>
#include <utility>
#include <vector>

/**
 * @file ad5x_status_parse.h
 * @brief The AD5X IFS's status objects, gcode responses and files, read into
 *        plain structs.
 *
 * Moonraker sends deltas, so a field a frame may omit is a std::optional and an
 * omitted one reads as nullopt. A parse never decides anything about slots, the
 * head or actions; AmsBackendAd5xIfs applies the result under its lock. Pure:
 * no I/O, no locks, no logging, no AmsState.
 */
namespace helix::ad5x {

/// Ports on one IFS. Z-Mod's `color_limit` raises the count past it when an IFS
/// Jacker joins several IFS units into one bus; the lessWaste / bambufy plugin
/// tables stay this wide whatever the count.
constexpr int kDefaultPorts = 4;
constexpr int kToolMapSize = 16;
/// The most ports a firmware may report: one per addressable slicer tool.
constexpr int kMaxPorts = kToolMapSize;
/// tool_map value for a tool no port feeds.
constexpr int kUnmappedPort = 0;
/// The lessWaste / bambufy `_tools` table's own "no port" value.
constexpr int kPluginUnmappedPort = kDefaultPorts + 1;

/// The port count a firmware's `color_limit` stands for: never fewer than one
/// IFS, never more than kMaxPorts.
[[nodiscard]] constexpr int clamp_port_count(int color_limit) {
    return color_limit < kDefaultPorts ? kDefaultPorts
                                       : (color_limit > kMaxPorts ? kMaxPorts : color_limit);
}

/// One slot of a GET_ZCOLOR answer, or of a zmod_color / ifs_materials object.
struct ZColorSlot {
    std::string material;
    std::string hex;       // Empty for old-format zmod responses (no /HEX).
    bool no_color = false; // The firmware says it holds none, not merely nothing.
};

/// What one GET_ZCOLOR SILENT=1 / IFS_STATUS response, or one native status
/// frame, said about the IFS.
struct ZColorSilentResult {
    bool is_prompt_fallback = false; // Response was an action:prompt dialog
    bool is_old_format = false;      // Slot lines had no /HEX segment
    bool ifs_active = false;         // "IFS: True" in summary line
    bool saw_valid_response = false; // Matched at least one summary or slot line
    // True when a genuine GET_ZCOLOR summary or slot line was parsed (as
    // opposed to ONLY the IFS_STATUS JSON). Proves SILENT actually works on
    // this device, which retires the false prompt-demotion (#981).
    bool saw_silent_content = false;
    // True only when the GET_ZCOLOR "// Extruder: ..." summary line was parsed
    // (the line that feeds extruder_slot). Slot lines also set
    // saw_silent_content but carry no Extruder field, so this distinguishes a
    // definitive head reading (extruder_slot reflects "N" or "None") from a
    // frame that simply lacked the summary line — without it a slot-line-only
    // frame would have extruder_slot == nullopt and falsely clear head state.
    bool saw_extruder_summary = false;
    std::optional<int> current_channel;
    std::optional<int> extruder_slot; // 0-based, absent when "None"
    // Seated/engaged channel from IFS_STATUS "Chan" (1-based, 0 = none).
    // Distinct from current_channel (the stale "(N)" paren form, unused) and
    // from extruder_slot (the live "Extruder:" feed view, which reads "None"
    // while loaded-idle). Chan persists at the physically seated port, so it
    // is the seated-channel authority for active_tool_/current_slot.
    std::optional<int> ifs_chan;
    // IFS_STATUS "State", for the diagnostic log line only.
    std::optional<int> ifs_state;
    // Per-port presence from IFS_STATUS "Ports" (RS-485 silk sensors, 1 entry
    // per port, index 0 = port 1). The sensor-backed presence truth — present
    // whenever IFS_STATUS returns clean JSON, independent of the GET_ZCOLOR
    // SILENT slot lines and of the persisted ffmColor cache. When set, it is
    // the presence authority (apply_zcolor_result), which makes empty-channel
    // resurrection from a stale ffmColor structurally impossible (#981).
    std::optional<std::vector<bool>> ifs_ports;
    std::array<std::optional<ZColorSlot>, kMaxPorts> slots;
    /// `color_limit` of a zmod_ifs / zmod_color object: how many ports the
    /// firmware drives. nullopt when the frame did not say.
    std::optional<int> port_count;
    /// zmod_ifs `available`: false while the IFS does not answer on its serial
    /// link, when Ports and Chan still hold the reading from before the drop.
    /// nullopt when the frame did not say (a diff frame, or a firmware that
    /// does not publish it).
    std::optional<bool> ifs_available;
};

/// Parse a GET_ZCOLOR SILENT=1 response, with the IFS_STATUS JSON line that
/// shares its buffer.
[[nodiscard]] ZColorSilentResult parse_zcolor_silent(const std::vector<std::string>& lines);

/// Read one IFS_STATUS-shaped JSON object (the dict cmd_IFS_STATUS dumps, and
/// the dict zmod_ifs.get_status() returns - same keys by construction) into
/// @p result.
void read_ifs_status_object(const nlohmann::json& obj, ZColorSilentResult& result);

/// Fold a `zmod_color` status object into @p result. Its slots[] carry the
/// same ID/Material/HEX the GET_ZCOLOR SILENT=1 slot lines do. FFMInfo.channel
/// is handed back in @p channel rather than applied.
/// @return true if the object carried usable slot content.
bool read_zmod_color_object(const nlohmann::json& obj, ZColorSilentResult& result,
                            std::optional<int>& channel);

/// Normalize a colour from the standalone module's `ifs_materials.slots`
/// ("#RRGGBB" or "#RGB", with or without the '#') into bare upper-case
/// 6-digit hex ("A03CF7"). Empty when the value is not a colour.
[[nodiscard]] std::string normalize_module_color_hex(const std::string& value);

/// Read one `ifs_materials` status object into @p result. Its `slots` dict
/// (STRING keys - Moonraker serialises dict keys that way) carries the same
/// material/colour data the zmod_color slots array does.
/// @return true if the object carried usable slot content.
bool read_ifs_materials_object(const nlohmann::json& obj, ZColorSilentResult& result);

/// The standalone module's `ifs` status object.
struct IfsModuleObject {
    /// loaded_channels as per-port presence; nullopt when absent or when any
    /// entry is not an integer. Channels outside 1..kDefaultPorts are ignored:
    /// the module drives one IFS.
    std::optional<std::array<bool, kDefaultPorts>> loaded_ports;
    std::optional<int> active_channel; ///< 1-based, the zmod Chan equivalent
    std::optional<std::string> activity;
    std::optional<std::string> error;
};

[[nodiscard]] IfsModuleObject parse_ifs_module_object(const nlohmann::json& obj);

/// The sensor and extruder objects of one status frame.
struct SensorFrame {
    /// `filament_switch_sensor _ifs_port_sensor_<N>`, the lessWaste plugin's
    /// sensors, for ports 1..kDefaultPorts.
    std::array<std::optional<bool>, kDefaultPorts> port_detected;
    /// The IFS motion sensor, stock section first, then the zmod namespace.
    std::optional<bool> motion_detected;
    /// The toolhead switch sensor: stock section, zmod namespace, then the
    /// standalone module's `toolhead`.
    std::optional<bool> head_detected;
    bool has_extruder = false; ///< the frame carried an `extruder` object
    std::optional<double> extruder_target;
    std::optional<double> extruder_temperature;
};

/// A sensor object counts only when it carries a boolean filament_detected:
/// Moonraker can return a stock section as an empty {} while the zmod
/// namespace carries the real reading.
[[nodiscard]] SensorFrame parse_sensor_frame(const nlohmann::json& status);

/// The `save_variables.variables` dict.
struct SaveVariables {
    /// "bambufy" or "less_waste", when the frame carries that plugin's
    /// `_colors` or `_tools` row (bambufy checked first).
    std::optional<std::string> prefix;
    /// `bambufy_custom_types` when it is an array: its non-empty strings.
    std::optional<std::vector<std::string>> custom_types;
    /// The standalone module's `ifs_at_hub`; 0 when absent or not an integer.
    int module_at_hub = 0;
    /// The module's `ifs_loaded` (1-based, 0 = none, out of range reads 0);
    /// nullopt when absent or not an integer.
    std::optional<int> module_loaded;

    // The plugin rows below are read under the effective prefix: this frame's
    // detection, else the one the caller already knows.

    /// Both plugins' `_tools` arrays are present and disagree.
    bool tools_conflict = false;
    /// `<prefix>_tools`: index = tool, value = port 1..kDefaultPorts, or
    /// kUnmappedPort for the plugin's kPluginUnmappedPort.
    std::array<std::optional<int>, kToolMapSize> tools;
    /// lessWaste only: the first of `_colors` / `_types` that is an array
    /// shorter than kToolMapSize, and its length.
    std::optional<std::pair<std::string, size_t>> short_tool_list;
    std::optional<int> current_tool; ///< -1 = none, 0-15
    std::optional<bool> external;    ///< bypass mode
    /// Stock Z-Mod's direct-feed settings, read whatever the prefix.
    zmod_direct_feed::Settings zmod_feed;
};

[[nodiscard]] SaveVariables parse_save_variables(const nlohmann::json& vars,
                                                 const std::string& known_prefix);

/// The `_IFS_VARS` macro's get_status() dict. Both variables accept a bool or
/// the jinja int form.
struct IfsVarsMacro {
    std::optional<bool> backup;
    std::optional<bool> unlock_after_boot;
};

/// nullopt for the empty dict Klipper returns for a macro that does not exist.
[[nodiscard]] std::optional<IfsVarsMacro> parse_ifs_vars_macro(const nlohmann::json& macro_status);

/// tool_map[tool] = port (1..kMaxPorts, kUnmappedPort when nothing routes it).
using ToolMap = std::array<int, kToolMapSize>;

/// The `tool_map` of a `printer.ifs` status object, whose presence is both the
/// table and the remap capability. Wire shape, as the module serialises it:
///   "tool_map": {"0": 1, "1": 2, "2": 3, "3": 4}
/// Keys are STRING tool numbers (0-based, the T<n> a slicer writes; a JSON
/// object's keys are strings whatever Python held). Values are INT lanes,
/// 1-BASED, the numbering IFS_LOAD SLOT= and loaded_channels speak. A frame
/// carries the COMPLETE table, so entries it omits unmap. nullopt when the
/// object has no such table. The module drives one IFS: lanes 1..kDefaultPorts.
[[nodiscard]] std::optional<ToolMap> parse_ifs_tool_map(const nlohmann::json& ifs_object);

/// The objects of one status frame that AmsBackendAd5xIfs applies under its
/// lock, each nullopt when the frame does not state it.
struct StatusFrame {
    std::optional<SaveVariables> save_variables; ///< `save_variables.variables`
    std::optional<IfsVarsMacro> ifs_vars_macro;  ///< `gcode_macro _ifs_vars`
    std::optional<ToolMap> ifs_tool_map;         ///< `ifs.tool_map`
    SensorFrame sensors;
};

/// @p known_prefix is the plugin prefix the caller already knows, as in
/// parse_save_variables().
[[nodiscard]] StatusFrame parse_status_frame(const nlohmann::json& status,
                                             const std::string& known_prefix);

/// filament.json: per-material {filament_tube_length, filament_ifs_speed}.
struct FilamentEjectTable {
    /// The "default" entry, else 1000/1200.
    std::pair<int, int> default_params{1000, 1200};
    /// Each material's pair, missing fields resolved against default_params.
    std::map<std::string, std::pair<int, int>> materials;
};

/// nullopt when the body is not a JSON object.
[[nodiscard]] std::optional<FilamentEjectTable> parse_filament_json(const std::string& content);

/// One port of Adventurer5M.json's FFMInfo.
struct FfmPort {
    std::string hex;  ///< bare upper-case hex, "808080" when the file has none
    std::string type; ///< material, empty for none or the '?' sentinel
    /// ffmColor was non-empty: the pre-SILENT presence signal.
    bool has_color = false;
};

struct AdventurerFile {
    bool has_ffm = false; ///< the file has an FFMInfo object
    /// Ports 1..kMaxPorts at index 0..15; nullopt when the file names neither
    /// ffmColor<N> nor ffmType<N>.
    std::array<std::optional<FfmPort>, kMaxPorts> ports;
    /// FFMInfo.channel as written (1-based, 0 = none) when it is an integer.
    std::optional<int> channel;
};

/// nullopt when the body is not JSON.
[[nodiscard]] std::optional<AdventurerFile> parse_adventurer_json(const std::string& content);

/// The NAME tokens of `[zmod_ifs] filament_<NAME>: <TEMP>` lines in a user.cfg
/// body, as written (e.g. "PLA+").
[[nodiscard]] std::vector<std::string> parse_user_cfg_filament_types(const std::string& body);

} // namespace helix::ad5x
