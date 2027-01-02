// SPDX-License-Identifier: GPL-3.0-or-later

#include "toolchanger_addon.h"

#include "color_utils.h"
#include "core/text_io.h"
#include "json_utils.h"
#include "macro_param_cache.h"
#include "printer_discovery.h"
#include "tool_heaters.h"
#include "zmod_color_status.h"

#include <spdlog/fmt/fmt.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <string_view>

#include "hv/json.hpp"

namespace helix::toolchanger_addon {
namespace {

/// Z-Mod's own "T<n>=0)" text for a head the run skips; firmware console wording, not a label.
std::string zmod_skip_marker(int tool) {
    return "T" + std::to_string(tool) + "=0)"; // DISPLAY_NUMBERING_OK: Z-Mod console text
}

/// The heads _T_CALIBRATE_EXTRUDERS echoes after its completion sentence: T0..T3,
/// always all four.
constexpr int kCalibrationSummaryHeads = 4;

/// One axis of a calibration line ("X=12.5"), in microns.
std::optional<int> calibration_axis_microns(std::string_view body, std::string_view key) {
    const std::size_t at = body.find(key);
    if (at == std::string_view::npos) {
        return std::nullopt;
    }
    const auto mm =
        helix::text_io::parse_leading<double>(std::string(body.substr(at + key.size())));
    if (!mm) {
        return std::nullopt;
    }
    // A position is a few hundred mm at most; nan, inf or a runaway value is
    // a garbled line, not a reading.
    constexpr double kMaxPositionMm = 10000.0;
    if (!std::isfinite(*mm) || std::fabs(*mm) > kMaxPositionMm) {
        return std::nullopt;
    }
    return static_cast<int>(std::lround(*mm * 1000.0));
}

/// The summary's "// T<n>: X=.. Y=.. Z=.." line, or nullopt.
std::optional<ChangerCalibrationStep> parse_calibration_summary_line(std::string_view line) {
    constexpr std::string_view kFraming = "// ";
    if (line.substr(0, kFraming.size()) == kFraming) {
        line.remove_prefix(kFraming.size());
    }
    const std::size_t colon = line.find(':');
    if (line.empty() || line.front() != 'T' || colon == std::string_view::npos || colon < 2) {
        return std::nullopt;
    }
    const std::string_view digits = line.substr(1, colon - 1);
    if (!std::all_of(digits.begin(), digits.end(),
                     [](char c) { return std::isdigit(static_cast<unsigned char>(c)) != 0; })) {
        return std::nullopt;
    }
    const auto index = helix::text_io::parse_leading<int>(std::string(digits));
    if (!index || *index < 0 || *index >= kCalibrationSummaryHeads) {
        return std::nullopt;
    }
    const std::string_view body = line.substr(colon + 1);
    ChangerCalibrationStep step;
    step.kind = ChangerCalibrationStep::Kind::Stored;
    step.tool = *index;
    if (body.find(" X=") == std::string_view::npos) {
        return std::nullopt;
    }
    // A line shaped like the summary's whose numbers do not read is still one of
    // its lines, with the unreadable axes left empty, so the summary can end on it.
    step.x_um = calibration_axis_microns(body, " X=");
    step.y_um = calibration_axis_microns(body, " Y=");
    step.z_um = calibration_axis_microns(body, " Z=");
    step.closes_summary = step.tool == kCalibrationSummaryHeads - 1;
    return step;
}

constexpr const char* kMedusaObject = "medusahc";

/// Sanity bound on a dock index parsed out of a status key, so a malformed
/// "t9999999" cannot size a vector off a network payload.
constexpr int kMaxDockIndex = 63;

/// One machine this module knows the dialect of.
struct Provider {
    const char* name;
    /// Identifies the machine from discovered hardware.
    bool (*detect)(const PrinterDiscovery& hw);
    /// Status objects carrying its sensor state, or nullptr for a machine
    /// with no add-on sensor to read beside toolchanger.tool_number.
    std::vector<std::string> (*status_objects)(const PrinterDiscovery& hw);
    /// Feeder gcode, or nullptr for a machine without one.
    std::string (*open_gcode)(const PrinterDiscovery& hw);
    std::string (*close_gcode)(const PrinterDiscovery& hw);
    /// What drives a swap when klipper-toolchanger is not the one doing it.
    /// Prefixed to the tool number; nullptr when the machine has no such
    /// command of its own.
    const char* select_prefix;
    /// Unmounts the tool on the head, or nullptr when there is no such command.
    std::string (*unselect_gcode)(const PrinterDiscovery& hw);
    /// The machine's own commands drive the swap even beside klipper-toolchanger,
    /// whose SELECT_TOOL/UNSELECT_TOOL do not move this hardware.
    bool owns_swap;
    /// Stores a slot's material and colour in firmware, or nullptr when the
    /// firmware keeps no such record.
    std::string (*material_write_gcode)(int slot_index, const std::string& type, std::uint32_t rgb);
    /// Feeds filament into one head, or nullptr when the firmware has no such
    /// command. Returns empty when this printer does not offer it for @p head
    /// (the shim that owns it is absent, or published no lane for the head).
    std::string (*feed_gcode)(const PrinterDiscovery& hw, int head);
    /// One extruder drive serves every tool, so filament moves only through
    /// the tool on the carriage: a load or unload mounts it first.
    bool feeds_through_mount;
    /// The target tool's nozzle must be above this before the controller's
    /// resume_command picks it to continue a paused print; 0 for no such rule.
    int resume_min_nozzle_c;
    /// Brushes the mounted nozzle clean; nullptr, or empty for this printer,
    /// when there is no such command.
    std::string (*clean_gcode)(const PrinterDiscovery& hw);
    /// The controller command a RESUME macro calls to get the resume rule, or
    /// nullptr.
    const char* resume_command;
    /// [toolchanger] is the firmware's own view over its changer, not
    /// klipper-toolchanger, so INITIALIZE_TOOLCHANGER does not exist.
    bool toolchanger_is_a_view;
    /// The head the machine carries, for a printer that names no toolhead style of its own;
    /// AUTO when the add-on says nothing about the head.
    ToolheadStyle head_style;
    /// Unloads filament from one head, or nullptr when the firmware has no
    /// such command. Like feed_gcode, the firmware owns the whole operation:
    /// mounting a docked head, heating, retracting and putting the carriage
    /// back. Returns empty when this printer does not offer it for @p head.
    std::string (*unload_gcode)(const PrinterDiscovery& hw, int head);
    /// feed_gcode and unload_gcode mount a docked head themselves: each one is a
    /// tool change, which a paused print must not get.
    bool feed_mounts_head;
    /// Homing initializes [toolchanger], and a swap homes first.
    bool homing_initializes = false;
    /// Status object of a feeder with one channel per lane, and how to read it out of
    /// a status frame; nullptr for a machine without one.
    const char* lane_feed_object = nullptr;
    std::optional<LaneFeedReading> (*read_lane_feed)(const nlohmann::json& status) = nullptr;
    /// Its maker and its slicer profile call the tools by their G-code names.
    bool labeled_by_gcode = false;
    /// ToolCommands::remaps_tool_gcode.
    bool remaps_tool_gcode = false;
};

// MedusaHC
//
// A budget hotend changer (Irbis3D/MedusaHC). Its pin_watch extra reads the
// dock sensors, and the swap is always the machine's own: `T<n>` macros
// running SET, and DROP_TOOL to park. The configurations this serves:
//
//   (a) Irbis3D stock - [medusahc] + [pin_watch io], no klipper-toolchanger.
//       [medusahc].get_status() carries operation / current_tool / target_tool
//       / last_error / feeder_open / layer / sensor_error / tool_count /
//       sensors, and the controller registers the MHC_* commands that
//       MHC_macros.cfg wraps (SET, DROP_TOOL, OPEN, CLOSE, CLEAN).
//   (b) The same plus klipper-toolchanger (pin_watch sync_toolchanger: 1),
//       which only mirrors the detected tool: its existing T<n> macros are kept
//       and its UNSELECT_TOOL runs an empty dropoff_gcode, so it never moves
//       this hardware.
//   (c) The frozen legacy-macros config: [pin_watch io] + toolchanger.cfg and
//       the same T<n> / DROP_TOOL macros, no [medusahc].

bool medusa_detect(const PrinterDiscovery& hw) {
    // pin_watch is required, and alone is just the extra. Beside it,
    // [toolchanger] (any of the many klipper-toolchanger builds) or [medusahc]
    // (the Python controller, which owns the swap without klipper-toolchanger)
    // makes the machine a MedusaHC.
    return hw.has_pin_watch() && (hw.has_tool_changer() || hw.has_medusahc());
}

std::vector<std::string> medusa_status_objects(const PrinterDiscovery& hw) {
    std::vector<std::string> objects;
    // The [medusahc] object may not exist (config (a)); subscribing to an absent
    // object is harmless and it appears the moment the user migrates.
    objects.emplace_back(hw.has_medusahc() ? hw.medusahc_object_name() : kMedusaObject);
    if (!hw.pin_watch_object_name().empty()) {
        objects.push_back(hw.pin_watch_object_name());
    }
    return objects;
}

/// A failed swap mid-print pauses it (MHC_ERROR). MHC_RESUME, which the
/// upstream example RESUME calls, picks the target tool again, priming it, and
/// refuses while that tool's nozzle is at or below this.
constexpr int kMedusaResumeMinNozzleC = 190;
constexpr const char* kMedusaResumeCommand = "MHC_RESUME";

/// DROP_TOOL is a [gcode_macro] on every shipped configuration (it also closes
/// the feeder). A config that dropped it still has the controller's own pair.
std::string medusa_unselect_gcode(const PrinterDiscovery& hw) {
    if (!hw.has_macro("DROP_TOOL") && hw.has_medusahc()) {
        return "MHC_DROP\nMHC_CLOSE";
    }
    return "DROP_TOOL";
}

/// CLEAN is MHC_macros.cfg's [gcode_macro] wrapping the controller's MHC_CLEAN,
/// which brushes the mounted nozzle and does nothing with the carriage empty.
std::string medusa_clean_gcode(const PrinterDiscovery& hw) {
    return hw.has_macro("CLEAN") ? "CLEAN" : "";
}

/// The plain OPEN/CLOSE names: every configuration has them (the controller's
/// own MHC_* commands are what its OPEN/CLOSE forward to), and they work on a
/// parked tool.
std::string medusa_open_gcode(const PrinterDiscovery& /*hw*/) {
    return "OPEN";
}

std::string medusa_close_gcode(const PrinterDiscovery& /*hw*/) {
    return "CLOSE";
}

// Z-Mod on the FlashForge Creator 5 Pro
//
// Z-Mod runs FlashForge's own Klipper, which has no klipper-toolchanger. Its
// zmod_color extra mounts a head with `_T_IN T=<n>`, parks it with `_T_OUT`, and
// reads gcode_button extruder_pos1..4 (dock) and extruder_grab1..4 (carriage)
// into zmod_color.active_tool_id: 0..3 mounted, -1 nothing on the carriage, -2
// the buttons disagree. The AD5X Z-Mod publishes zmod_color too but has no
// carriage buttons, which is what keeps it out of this row.

constexpr const char* kZmodColorObject = "zmod_color";

bool printer_has_object(const PrinterDiscovery& hw, const char* name) {
    const auto& objects = hw.printer_objects();
    return std::find(objects.begin(), objects.end(), name) != objects.end();
}

bool zmod_c5_detect(const PrinterDiscovery& hw) {
    return printer_has_object(hw, kZmodColorObject) &&
           printer_has_object(hw, "gcode_button extruder_grab1");
}

std::string zmod_c5_unselect_gcode(const PrinterDiscovery& /*hw*/) {
    return "_T_OUT";
}

std::vector<std::string> zmod_c5_status_objects(const PrinterDiscovery& hw) {
    // Z-Mod's AFC objects carry the firmware's own fault flag and activity
    // word: the afclite shim's on zmod 1.7.4+, `AFC` on the built-in
    // emulation. Subscribing one on a build that does not publish it is
    // harmless (the frame simply never arrives).
    std::vector<std::string> objects = {kZmodColorObject};
    if (hw.has_zmod_afclite() || hw.has_zmod_afc()) {
        objects.emplace_back(hw.has_zmod_afclite() ? "zmod_afclite" : "AFC");
        // Each lane's spool_id: a tool that binds a spool to a head from
        // outside (SET_SPOOL_ID) restates nothing zmod_color shows when the
        // new spool's colour matches the old one's.
        for (const auto& lane : hw.afc_lane_names()) {
            objects.emplace_back("AFC_lane " + lane);
        }
    }
    return objects;
}

/// HEX and TYPE together write without opening a prompt; SILENT=1 keeps the
/// GET_ZCOLOR that CHANGE_ZCOLOR runs afterwards from opening one in
/// Mainsail/Fluidd.
std::string zmod_c5_material_write(int slot_index, const std::string& type, std::uint32_t rgb) {
    return fmt::format("CHANGE_ZCOLOR SLOT={} HEX={:06X} TYPE={} SILENT=1",
                       slot_index + 1, // DISPLAY_NUMBERING_OK: gcode wire, not a label
                       rgb & 0xFFFFFFu, type);
}

/// Z-Mod's AFC objects run `CHANGE_TOOL LANE=<lane>` as the same load the
/// COLOR dialog starts: it heats only that head and feeds it. Only the lane is
/// sent, so `_T_IN_ZCOLOR` and its SLOT/NAPR arguments stay the firmware's
/// business. The head-to-lane relation is the lane name: head n is `E<n>` on
/// the afclite shim and `lane<n+1>` on the built-in emulation, and a lane the
/// firmware did not publish yields no command.
std::string zmod_c5_feed_gcode(const PrinterDiscovery& hw, int head) {
    if (head < 0) {
        return {};
    }
    std::string lane;
    if (hw.has_zmod_afclite()) {
        lane = fmt::format("E{}", head);
    } else if (hw.has_zmod_afc()) {
        lane = fmt::format("lane{}", head + 1); // DISPLAY_NUMBERING_OK: the firmware's lane name
    } else {
        return {};
    }
    const auto& lanes = hw.afc_lane_names();
    if (std::find(lanes.begin(), lanes.end(), lane) == lanes.end()) {
        return {};
    }
    return "CHANGE_TOOL LANE=" + lane;
}

// Reforge on the FlashForge Creator 5 Pro
//
// Reforge (Klipper4FlashForge) swaps heads with its own [ff_toolchange] extra,
// which publishes `toolchanger` and `tool T<n>` as read-only views shaped like
// klipper-toolchanger's, with toolchanger.tool_number read off the dock and
// grab sensors. Its SELECT_TOOL and UNSELECT_TOOL take a tool NUMBER only
// (`T=<n>` or `TOOL=T<n>`) and reject klipper-toolchanger's quoted object name;
// a bare UNSELECT_TOOL docks whatever is mounted. There is no ASSIGN_TOOL and
// no INITIALIZE_TOOLCHANGER.

bool reforge_detect(const PrinterDiscovery& hw) {
    return printer_has_object(hw, "ff_toolchange");
}

std::string reforge_unselect_gcode(const PrinterDiscovery& /*hw*/) {
    return "UNSELECT_TOOL";
}

// WonderMaker ZR Ultra / ZR Ultra-S
//
// A four-head changer on Makerbase's Klipper, no klipper-toolchanger. Its own
// macros swap heads: T<n> (slot n, through the spare-tool remap
// box_modify_t<n>) and PARK_CURRENT_TOOL. The head on the carriage lives in
// save_variables `current_extruder` (99 = none). Each tool board carries two
// switches: `filament_switch_sensor docked<n>` (head seated in its dock) and
// `filament_switch_sensor filament<n>` (filament in the head; inserting
// filament there starts the firmware's own load). Each head has its own
// extruder drive, but extrudes only while gripped.
//
// The stock LOAD_FILAMENT / UNLOAD_FILAMENT T=<n> do not mount the head: they
// heat it and move the filament wherever the head stands, in its dock or over
// the plate. Configs that make them mount a docked head, purge and unload
// beside the bed and put the carriage back declare it with the marker macro
// _ZR_LOAD_UNLOAD_MOUNTS_TOOL (GHswitt/wondermaker-zr-ultra-s-fixes, fixes 12
// and 13). Only then does this row offer a per-head load and unload.

constexpr const char* kZrDockSensorPrefix = "filament_switch_sensor docked";
constexpr const char* kZrHeadSensorPrefix = "filament_switch_sensor filament";
/// Declares that LOAD_FILAMENT / UNLOAD_FILAMENT T=<n> mount the head themselves.
constexpr const char* kZrMountingLoadMarker = "_ZR_LOAD_UNLOAD_MOUNTS_TOOL";
/// current_extruder's "nothing on the carriage".
constexpr int kZrNoTool = 99;

bool zr_detect(const PrinterDiscovery& hw) {
    // custom_hall is the carriage hall sensor extra only this firmware ships;
    // the dock switches prove the per-tool boards.
    return printer_has_object(hw, "custom_hall") && printer_has_object(hw, "save_variables") &&
           printer_has_object(hw, "filament_switch_sensor docked0");
}

int zr_tool_count(const PrinterDiscovery& hw) {
    int count = 0;
    while (count <= kMaxDockIndex &&
           printer_has_object(hw,
                              (std::string(kZrDockSensorPrefix) + std::to_string(count)).c_str())) {
        ++count;
    }
    return count;
}

std::vector<std::string> zr_status_objects(const PrinterDiscovery& hw) {
    std::vector<std::string> objects = {"save_variables"};
    const int tools = zr_tool_count(hw);
    for (int i = 0; i < tools; ++i) {
        objects.push_back(kZrDockSensorPrefix + std::to_string(i));
        const std::string head = kZrHeadSensorPrefix + std::to_string(i);
        if (printer_has_object(hw, head.c_str())) {
            objects.push_back(head);
        }
    }
    return objects;
}

std::string zr_unselect_gcode(const PrinterDiscovery& /*hw*/) {
    return "PARK_CURRENT_TOOL";
}

std::string zr_feed_gcode(const PrinterDiscovery& hw, int head) {
    if (head < 0 || head >= zr_tool_count(hw) || !hw.has_macro(kZrMountingLoadMarker) ||
        !hw.has_macro("LOAD_FILAMENT")) {
        return {};
    }
    return "LOAD_FILAMENT T=" + std::to_string(head);
}

std::string zr_unload_gcode(const PrinterDiscovery& hw, int head) {
    if (head < 0 || head >= zr_tool_count(hw) || !hw.has_macro(kZrMountingLoadMarker) ||
        !hw.has_macro("UNLOAD_FILAMENT")) {
        return {};
    }
    return "UNLOAD_FILAMENT T=" + std::to_string(head);
}

std::string zr_clean_gcode(const PrinterDiscovery& hw) {
    return hw.has_macro("WIPE_NOZZLE") ? "WIPE_NOZZLE" : "";
}

// Sovol M1D: a fixed head plus a dock of nozzles, on klipper-toolchanger. _T_INNER, the
// macro under its T<n>, homes, parks the other carriage and picks the nozzle up;
// SELECT_TOOL alone only moves the bookkeeping and leaves the old nozzle on the carriage.
// T<n> goes through the print's nozzle map first, so T3 can pick up nozzle 5. MAP=0 names
// the nozzle itself, and stock firmware without a map ignores it. Nothing unmounts to an
// empty carriage. Its homing_override ends in INITIALIZE_TOOLCHANGER.
bool m1d_detect(const PrinterDiscovery& hw) {
    return tool_heaters::is_sovol_m1d(hw) && hw.has_tool_changer() && hw.has_macro("_T_INNER");
}

constexpr const char* kM1dFeederObject = "auxiliary_feed";

std::optional<LaneFeedReading> m1d_read_lane_feed(const nlohmann::json& status);

const std::vector<Provider>& providers() {
    static const std::vector<Provider> table = {
        // T<n> and DROP_TOOL swap tools on every MedusaHC, with or without
        // klipper-toolchanger beside the controller.
        {"MedusaHC", medusa_detect, medusa_status_objects, medusa_open_gcode, medusa_close_gcode,
         "T", medusa_unselect_gcode, /*owns_swap=*/true, nullptr, nullptr,
         /*feeds_through_mount=*/true, kMedusaResumeMinNozzleC, medusa_clean_gcode,
         kMedusaResumeCommand, /*toolchanger_is_a_view=*/false, ToolheadStyle::MEDUSAHC,
         /*unload_gcode=*/nullptr, /*feed_mounts_head=*/false},
        {kZmodC5ProviderName, zmod_c5_detect, zmod_c5_status_objects, nullptr, nullptr,
         "_T_IN T=", zmod_c5_unselect_gcode, /*owns_swap=*/true, zmod_c5_material_write,
         zmod_c5_feed_gcode, /*feeds_through_mount=*/false, /*resume_min_nozzle_c=*/0, nullptr,
         /*resume_command=*/nullptr, /*toolchanger_is_a_view=*/false, ToolheadStyle::AUTO,
         /*unload_gcode=*/nullptr, /*feed_mounts_head=*/false},
        {"Reforge", reforge_detect, /*status_objects=*/nullptr, nullptr, nullptr,
         // HEAD_LABEL_OK: the add-on's own select command for a toolchanger whose tools are its
         // heads
         "SELECT_TOOL T=", reforge_unselect_gcode, /*owns_swap=*/true, nullptr, nullptr,
         /*feeds_through_mount=*/false, /*resume_min_nozzle_c=*/0, nullptr,
         /*resume_command=*/nullptr, /*toolchanger_is_a_view=*/true, ToolheadStyle::AUTO,
         /*unload_gcode=*/nullptr, /*feed_mounts_head=*/false},
        // Its own T<n> / PARK_CURRENT_TOOL swap the heads. The firmware
        // publishes no [toolchanger]; one a config shim adds is only a view.
        {kZrProviderName, zr_detect, zr_status_objects, nullptr, nullptr, "T", zr_unselect_gcode,
         /*owns_swap=*/true, nullptr, zr_feed_gcode, /*feeds_through_mount=*/false,
         /*resume_min_nozzle_c=*/0, zr_clean_gcode, /*resume_command=*/nullptr,
         /*toolchanger_is_a_view=*/true, ToolheadStyle::AUTO, zr_unload_gcode,
         /*feed_mounts_head=*/true},
        {"Sovol M1D",
         m1d_detect,
         /*status_objects=*/nullptr,
         nullptr,
         nullptr,
         "_T_INNER MAP=0 T=",
         /*unselect_gcode=*/nullptr,
         /*owns_swap=*/true,
         nullptr,
         nullptr,
         /*feeds_through_mount=*/false,
         /*resume_min_nozzle_c=*/0,
         nullptr,
         /*resume_command=*/nullptr,
         /*toolchanger_is_a_view=*/false,
         ToolheadStyle::AUTO,
         /*unload_gcode=*/nullptr,
         /*feed_mounts_head=*/false,
         /*homing_initializes=*/true,
         kM1dFeederObject,
         m1d_read_lane_feed,
         /*labeled_by_gcode=*/true,
         /*remaps_tool_gcode=*/true},
    };
    return table;
}

const Provider* match(const PrinterDiscovery& hw) {
    for (const auto& p : providers()) {
        if (p.detect(hw)) {
            return &p;
        }
    }
    return nullptr;
}

/// Fetch an int field, tolerating the string form some Klipper extras emit.
std::optional<int> int_field(const nlohmann::json& obj, const char* key) {
    auto it = obj.find(key);
    if (it == obj.end()) {
        return std::nullopt;
    }
    if (it->is_number_integer()) {
        return it->get<int>();
    }
    if (it->is_string()) {
        return helix::text_io::parse_leading<int>(it->get<std::string>());
    }
    return std::nullopt;
}

std::optional<bool> bool_field(const nlohmann::json& obj, const char* key) {
    auto it = obj.find(key);
    if (it == obj.end()) {
        return std::nullopt;
    }
    if (it->is_boolean()) {
        return it->get<bool>();
    }
    if (it->is_number_integer()) {
        return it->get<int>() != 0;
    }
    return std::nullopt;
}

/// Tool index out of a dock key: "t3" -> 3. nullopt when the key is not one.
std::optional<int> dock_index(const std::string& key) {
    if (key.size() < 2 || key[0] != 't') {
        return std::nullopt;
    }
    const std::string digits = key.substr(1);
    if (digits.empty() || !std::all_of(digits.begin(), digits.end(),
                                       [](unsigned char c) { return std::isdigit(c); })) {
        return std::nullopt;
    }
    // All digits, but an arbitrarily long run still overflows int.
    return helix::text_io::parse_leading<int>(digits);
}

/// 1/0 and true/false both mean the same thing to these controllers.
std::optional<bool> as_bool(const nlohmann::json& v) {
    if (v.is_boolean()) {
        return v.get<bool>();
    }
    if (v.is_number_integer()) {
        return v.get<int>() != 0;
    }
    return std::nullopt;
}

/// Record dock `index` without disturbing the ones this frame did not mention.
void set_dock(std::vector<std::optional<bool>>& docks, int index, bool seated) {
    if (index < 0 || index > kMaxDockIndex) {
        return;
    }
    if (static_cast<size_t>(index) >= docks.size()) {
        docks.resize(static_cast<size_t>(index) + 1);
    }
    docks[static_cast<size_t>(index)] = seated;
}

/// Sovol's feeder serves T1-T6 from channels 1-6; the fixed head T0 has no channel.
/// `nozzle_to_channel` is keyed by nozzle number, which is the tool number, and
/// `switch_states` lists the channels in order.
std::optional<LaneFeedReading> m1d_read_lane_feed(const nlohmann::json& status) {
    const auto* feed = helix::json_util::find_object(status, kM1dFeederObject);
    if (feed == nullptr) {
        return std::nullopt;
    }
    LaneFeedReading r;
    if (const auto* map = helix::json_util::find_object(*feed, "nozzle_to_channel")) {
        r.tool_channels.emplace();
        for (const auto& [nozzle, channel] : map->items()) {
            const auto tool = helix::text_io::parse_leading<int>(nozzle);
            if (tool && channel.is_number_integer()) {
                r.tool_channels->emplace(*tool, channel.get<int>());
            }
        }
    }
    if (const auto* switches = helix::json_util::find_array(*feed, "switch_states")) {
        r.channel_filament.emplace();
        int channel = 0;
        for (const auto& closed : *switches) {
            ++channel;
            if (closed.is_boolean()) {
                r.channel_filament->emplace(channel, closed.get<bool>());
            }
        }
    }
    r.channel = int_field(*feed, "current_channel");
    r.loading = bool_field(*feed, "loading");
    r.unloading = bool_field(*feed, "unloading");
    // The object also carries pulse counts that change several times a second in a print.
    if (!r.tool_channels && !r.channel_filament && !r.channel && !r.loading && !r.unloading) {
        return std::nullopt;
    }
    return r;
}

/// Read the [medusahc] object.
std::optional<ToolReading> read_medusahc(const nlohmann::json& obj) {
    ToolReading r;
    bool saw_anything = false;

    if (auto tool = int_field(obj, "current_tool")) {
        r.current_tool = *tool;
        saw_anything = true;
    }
    if (auto count = int_field(obj, "tool_count")) {
        r.tool_count = *count;
        saw_anything = true;
    }

    // idle / changing / dropping / picking: the words name the swap direction.
    if (const auto it = helix::json_util::read_field<std::string>(obj, "operation")) {
        r.operation = *it;
        r.phase_names_direction = true;
        saw_anything = true;
    }

    if (const auto it = helix::json_util::read_field<std::string>(obj, "last_error")) {
        r.last_error = *it;
        saw_anything = true;
    }
    if (auto target = int_field(obj, "target_tool")) {
        r.target_tool = *target;
        saw_anything = true;
    }

    // sensor_error is published outright, and current_tool encodes it as -2.
    if (auto flag = bool_field(obj, "sensor_error")) {
        r.sensor_error = *flag;
        r.sensor_error_reported = *flag;
        r.sensor_error_named = true;
        saw_anything = true;
    }
    if (r.current_tool == -2) {
        r.sensor_error = true;
    }

    // Per-dock occupancy: a sensors dict keyed "e" for the toolhead and "t<n>"
    // per dock. Sergei, 2026-08-24: "e: 1 means that a tool is installed on
    // the toolhead ... tN: 1 means that the corresponding tool is seated in its
    // dock."
    auto* sensors = helix::json_util::find_object(obj, "sensors");
    if (sensors != nullptr) {
        for (const auto& [key, value] : sensors->items()) {
            auto flag = as_bool(value);
            if (!flag) {
                continue;
            }
            if (key == "e") {
                r.head_loaded = *flag;
                saw_anything = true;
            } else if (auto index = dock_index(key)) {
                set_dock(r.docks, *index, *flag);
                saw_anything = true;
            }
        }
    }
    // Left nullopt when absent on purpose: a machine that never reports the
    // gripper is not a machine whose gripper is closed.
    if (auto feeder = bool_field(obj, "feeder_open")) {
        r.feeder_open = *feeder;
        saw_anything = true;
    }

    return saw_anything ? std::optional<ToolReading>(r) : std::nullopt;
}

/// Read a pin_watch object. Its whole status is {"current_tool": int}, which is
/// the sensor truth on config (a) and the source [medusahc] itself reads.
std::optional<ToolReading> read_pin_watch(const nlohmann::json& obj) {
    auto tool = int_field(obj, "current_tool");
    if (!tool) {
        return std::nullopt;
    }
    ToolReading r;
    r.current_tool = *tool;
    r.sensor_error = (*tool == -2);
    return r;
}

/// The firmware's own -2 is reported as a sensor error, not derived here.
std::optional<ToolReading> read_zmod_color(const nlohmann::json& obj) {
    auto tool = int_field(obj, "active_tool_id");
    if (!tool) {
        return std::nullopt;
    }
    ToolReading r;
    r.current_tool = *tool;
    r.sensor_error = (*tool == -2);
    return r;
}

} // namespace

bool present(const PrinterDiscovery& hw) {
    return match(hw) != nullptr;
}

bool tools_named_by_gcode(const std::vector<std::string>& tool_names) {
    return !tool_names.empty() &&
           std::all_of(tool_names.begin(), tool_names.end(),
                       [](const std::string& n) { return helix::ui::is_generated_tool_name(n); });
}

helix::ui::ToolNumberStyle tool_number_style(const PrinterDiscovery& hw) {
    const Provider* p = match(hw);
    if (hw.has_tool_changer() && (!p || p->labeled_by_gcode) &&
        tools_named_by_gcode(hw.tool_names())) {
        return helix::ui::ToolNumberStyle::Gcode;
    }
    return helix::ui::ToolNumberStyle::Physical;
}

bool zmod_c5_present(const PrinterDiscovery& hw) {
    return zmod_c5_detect(hw);
}

bool wondermaker_zr_present(const PrinterDiscovery& hw) {
    return zr_detect(hw);
}

bool firmware_picks_lanes_at_print(const PrinterDiscovery& hw) {
    return hw.has_zmod_afclite();
}

std::optional<ToolReading> parse_zmod_marker(const std::string& line) {
    // Both spellings are respond_info output, so on the wire each arrives with
    // whatever console framing the host adds; the tokens themselves are unique
    // to the swap macros. A change runs the dropping markers first (the parked
    // head's echoes) and the picking markers second, which is the order the
    // step bar wants.
    //
    // Z-Mod's COLOR dialog lists `_T_IN_ZCOLOR` as a prompt button's gcode
    // ("// action:prompt_button Grab|_T_IN_ZCOLOR SLOT=1 ..."). A button is an
    // offer, not a swap: no idle word follows it, so reading it as `picking`
    // would leave the changer busy until the screen restarts.
    if (line.find("action:prompt") != std::string::npos) {
        return std::nullopt;
    }
    ToolReading r;
    r.phase_names_direction = true;
    if (line.find("Grab attempt for T") != std::string::npos ||
        line.find("_T_IN") != std::string::npos) {
        r.operation = "picking";
        return r;
    }
    if (line.find("Unload attempt for T") != std::string::npos ||
        line.find("_T_OUT") != std::string::npos) {
        r.operation = "dropping";
        return r;
    }
    return std::nullopt;
}

std::optional<std::vector<ChangerHeadOffset>>
changer_calibration_offsets(const std::vector<ChangerCalibrationStep>& stored) {
    std::vector<const ChangerCalibrationStep*> by_head(kCalibrationSummaryHeads, nullptr);
    for (const ChangerCalibrationStep& step : stored) {
        if (step.kind != ChangerCalibrationStep::Kind::Stored || step.tool < 0 ||
            step.tool >= kCalibrationSummaryHeads || !step.x_um || !step.y_um || !step.z_um ||
            by_head[static_cast<size_t>(step.tool)] != nullptr) {
            return std::nullopt;
        }
        by_head[static_cast<size_t>(step.tool)] = &step;
    }
    if (std::find(by_head.begin(), by_head.end(), nullptr) != by_head.end()) {
        return std::nullopt;
    }
    const ChangerCalibrationStep& base = *by_head.front();
    std::vector<ChangerHeadOffset> offsets;
    offsets.reserve(by_head.size());
    for (const ChangerCalibrationStep* head : by_head) {
        offsets.push_back({head->tool, *head->x_um - *base.x_um, *head->y_um - *base.y_um,
                           *head->z_um - *base.z_um, head == &base});
    }
    return offsets;
}

std::optional<ChangerCalibrationStep> parse_changer_calibration_line(const std::string& line) {
    using Kind = ChangerCalibrationStep::Kind;
    constexpr std::string_view kTag = "[CALIB] ";
    // "Калибровка завершена." as UTF-8.
    constexpr std::string_view kCompleteRu =
        "\xD0\x9A\xD0\xB0\xD0\xBB\xD0\xB8\xD0\xB1\xD1\x80\xD0\xBE\xD0\xB2\xD0\xBA\xD0\xB0 "
        "\xD0\xB7\xD0\xB0\xD0\xB2\xD0\xB5\xD1\x80\xD1\x88\xD0\xB5\xD0\xBD\xD0\xB0.";
    const std::string_view view = line;
    // The ZR's SAVE_MEASURED_TOOL_OFFSETS, after every head's offsets are written.
    if (view.find("Tool offsets: X, Y and Z of all tools saved") != std::string_view::npos) {
        ChangerCalibrationStep step;
        step.kind = Kind::Saved;
        return step;
    }
    const std::size_t tag = view.find(kTag);
    if (tag == std::string_view::npos) {
        if (view.find("Calibration complete.") != std::string_view::npos ||
            view.find(kCompleteRu) != std::string_view::npos) {
            ChangerCalibrationStep step;
            step.kind = Kind::Complete;
            return step;
        }
        return parse_calibration_summary_line(view);
    }

    const std::string_view rest = view.substr(tag + kTag.size());
    const std::size_t colon = rest.find(':');
    if (colon == std::string_view::npos || colon < 2 || rest.front() != 'T') {
        return std::nullopt;
    }
    ChangerCalibrationStep step;
    const std::string_view target = rest.substr(1, colon - 1);
    if (target == "S") {
        step.station = true;
    } else {
        const auto index = helix::text_io::parse_leading<int>(std::string(target));
        if (!index || *index < 0) {
            return std::nullopt;
        }
        step.tool = *index;
    }

    const std::string_view body = rest.substr(colon + 1);
    step.x_um = calibration_axis_microns(body, "X=");
    step.y_um = calibration_axis_microns(body, "Y=");
    step.z_um = calibration_axis_microns(body, "Z=");
    if (step.x_um && step.y_um && step.z_um) {
        step.kind = Kind::Measured;
    } else if (step.tool >= 0 && body.find(zmod_skip_marker(step.tool)) != std::string_view::npos) {
        step.kind = Kind::Skipped;
    } else if (body.find("...") != std::string_view::npos) {
        step.kind = Kind::Started;
    } else {
        return std::nullopt;
    }
    return step;
}

std::optional<ToolReading> parse_zmod_tinfo_line(const std::string& line, bool& block_ended_out) {
    block_ended_out = false;
    // T_INFO's rows are `T<n>: home|HEAD|?|ERROR (both)`; the trailing block is
    // Door/Top/Offset, and `Offset:` is documented last, so it is the block
    // end the "no HEAD anywhere" answer hangs off.
    std::string_view view = line;
    while (!view.empty() && (view.front() == ' ' || view.front() == '/')) {
        view.remove_prefix(1);
    }
    if (view.rfind("Offset:", 0) == 0) {
        block_ended_out = true;
        return std::nullopt;
    }
    if (view.empty() || view.front() != 'T') {
        return std::nullopt;
    }
    const std::size_t colon = view.find(':');
    if (colon == std::string_view::npos || colon < 2) {
        return std::nullopt;
    }
    const auto index = helix::text_io::parse_leading<int>(std::string(view.substr(1, colon - 1)));
    if (!index || *index < 0) {
        return std::nullopt;
    }
    const std::size_t word = view.find_first_not_of(" \t", colon + 1);
    if (word == std::string_view::npos) {
        return std::nullopt;
    }
    ToolReading r;
    if (view.compare(word, 4, "HEAD") == 0) {
        r.current_tool = *index;
    } else if (view.compare(word, 4, "home") == 0) {
        r.docks.resize(static_cast<size_t>(*index) + 1);
        r.docks[static_cast<size_t>(*index)] = true;
    } else if (view.compare(word, 5, "ERROR") == 0) {
        // "ERROR (both)": the tool reads home AND on the head, which is the
        // same disagreeing-sensors fault a -2 active_tool_id is.
        r.sensor_error = true;
    } else {
        // "?" (undefined) says nothing for this tool; anything unrecognised is
        // treated the same way rather than guessed at.
        return std::nullopt;
    }
    return r;
}

/// Read the WonderMaker ZR's own state: save_variables `current_extruder`
/// (99 = no tool) and the per-tool switches docked<n> / filament<n>.
static std::optional<ToolReading> read_zr(const nlohmann::json& status) {
    ToolReading r;
    bool saw_anything = false;

    const auto sv = status.find("save_variables");
    if (sv != status.end() && sv->is_object()) {
        const auto vars = sv->find("variables");
        if (vars != sv->end() && vars->is_object()) {
            if (auto tool = int_field(*vars, "current_extruder")) {
                // 99 is the firmware's "none"; anything else outside the dock
                // range is no tool this screen can name either.
                r.current_tool =
                    (*tool >= 0 && *tool <= kMaxDockIndex && *tool != kZrNoTool) ? *tool : -1;
                saw_anything = true;
            }
        }
    }

    auto read_switches = [&status](std::string_view prefix, std::vector<std::optional<bool>>& out) {
        bool any = false;
        for (auto it = status.begin(); it != status.end(); ++it) {
            const std::string& key = it.key();
            if (key.size() <= prefix.size() || key.compare(0, prefix.size(), prefix) != 0 ||
                !it.value().is_object()) {
                continue;
            }
            const std::string digits = key.substr(prefix.size());
            if (!std::all_of(digits.begin(), digits.end(),
                             [](unsigned char c) { return std::isdigit(c); })) {
                continue;
            }
            const auto index = helix::text_io::parse_leading<int>(digits);
            const auto detected = bool_field(it.value(), "filament_detected");
            if (!index || !detected || *index < 0 || *index > kMaxDockIndex) {
                continue;
            }
            set_dock(out, *index, *detected);
            any = true;
        }
        return any;
    };
    saw_anything = read_switches(kZrDockSensorPrefix, r.docks) || saw_anything;
    saw_anything = read_switches(kZrHeadSensorPrefix, r.head_filament) || saw_anything;

    if (!saw_anything) {
        return std::nullopt;
    }
    return r;
}

std::optional<AfcStateReading> read_afc_state(const nlohmann::json& status) {
    if (!status.is_object()) {
        return std::nullopt;
    }
    // The afclite shim registers itself as `zmod_afclite` and aliases `AFC`;
    // either can carry a delta. The built-in emulation publishes `AFC` alone.
    const nlohmann::json* obj = helix::json_util::find_object(status, "zmod_afclite");
    if (obj == nullptr) {
        obj = helix::json_util::find_object(status, "AFC");
    }
    if (obj == nullptr) {
        return std::nullopt;
    }
    AfcStateReading r;
    if (const auto state = helix::json_util::read_field<std::string>(*obj, "current_state")) {
        r.current_state = *state;
    }
    if (const auto err = helix::json_util::read_field<bool>(*obj, "error_state")) {
        r.error_state = *err;
    }
    if (const auto msg = helix::json_util::read_field<std::string>(*obj, "message")) {
        r.message = *msg;
    }
    if (auto* lanes = helix::json_util::find_array(*obj, "lanes")) {
        for (const auto& lane_name : *lanes) {
            if (!lane_name.is_string()) {
                continue;
            }
            const std::string key = "AFC_lane " + lane_name.get<std::string>();
            auto* lane = helix::json_util::find_object(status, key);
            if (lane == nullptr) {
                continue;
            }
            // The afclite shim sends one "Tn"; the built-in emulation a list of them.
            const auto map = lane->find("map");
            if (map != lane->end() && map->is_string()) {
                r.lane_maps.push_back(map->get<std::string>());
            } else if (map != lane->end() && map->is_array()) {
                std::string joined;
                for (const auto& tool : *map) {
                    if (tool.is_string()) {
                        joined += (joined.empty() ? "" : ",") + tool.get<std::string>();
                    }
                }
                r.lane_maps.push_back(joined);
            }
        }
    }
    return r;
}

std::optional<std::vector<AfcLaneSpool>> read_afc_lane_spools(const nlohmann::json& status) {
    if (!status.is_object()) {
        return std::nullopt;
    }
    constexpr std::string_view kPrefix = "AFC_lane ";
    std::vector<AfcLaneSpool> spools;
    for (auto it = status.begin(); it != status.end(); ++it) {
        if (it.key().rfind(kPrefix, 0) != 0 || !it.value().is_object()) {
            continue;
        }
        const auto id = it.value().find("spool_id");
        if (id == it.value().end()) {
            continue;
        }
        AfcLaneSpool spool;
        spool.lane = it.key().substr(kPrefix.size());
        if (id->is_number_integer()) {
            spool.spool_id = std::max(0, id->get<int>());
        }
        spools.push_back(std::move(spool));
    }
    if (spools.empty()) {
        return std::nullopt;
    }
    return spools;
}

std::string machine_name(const PrinterDiscovery& hw) {
    const Provider* p = match(hw);
    return p ? p->name : std::string();
}

ToolSensor resolve_tool_sensor(const PrinterDiscovery& hw) {
    const Provider* p = match(hw);
    if (!p || !p->status_objects) {
        return {};
    }
    return ToolSensor{true, p->name};
}

std::string clean_nozzle_gcode(const PrinterDiscovery& hw) {
    const Provider* p = match(hw);
    return p && p->clean_gcode ? p->clean_gcode(hw) : std::string();
}

ResumeRule resume_rule(const PrinterDiscovery& hw) {
    const Provider* p = match(hw);
    if (!p || p->resume_min_nozzle_c <= 0 || p->resume_command == nullptr) {
        return {};
    }
    return ResumeRule{p->resume_min_nozzle_c, p->resume_command};
}

bool resume_rule_in_force(const ResumeRule& rule) {
    return rule.min_nozzle_c > 0 && !rule.command.empty() &&
           MacroParamCache::instance().macro_runs("RESUME", rule.command);
}

std::vector<std::string> fixed_head_extruders(const PrinterDiscovery& hw) {
    if (hw.has_tool_changer() || hw.tool_objects_reported() || present(hw)) {
        return {};
    }
    // The order ToolState::init_tools() numbers the same extruders in.
    std::vector<std::string> extruders = hw.tool_extruder_names();
    std::sort(extruders.begin(), extruders.end());
    return extruders;
}

ToolCommands resolve_tool_commands(const PrinterDiscovery& hw) {
    const Provider* p = match(hw);
    // klipper-toolchanger present means SELECT_TOOL/UNSELECT_TOOL exist and are
    // the machine's own answer, unless the provider swaps the hardware itself
    // or takes different arguments for them.
    if (hw.has_tool_changer() && !(p && p->owns_swap)) {
        return {};
    }
    // Otherwise T<n> is what every multi-tool machine answers to: Klipper maps
    // it to ACTIVATE_EXTRUDER, and a changer extra registers its own T<n> over
    // that. So the table only has to name what DIFFERS, which is the unmount -
    // a machine whose tools are plain extruders has none, and its tool can only
    // be swapped for another.
    ToolCommands c;
    c.present = true;
    c.provider_name = p ? p->name : std::string();
    c.select_prefix = (p && p->select_prefix) ? p->select_prefix : "T";
    c.unselect = (p && p->unselect_gcode) ? p->unselect_gcode(hw) : "";
    c.initialize_available = hw.has_tool_changer() && !(p && p->toolchanger_is_a_view);
    c.homing_initializes = p && p->homing_initializes;
    c.remaps_tool_gcode = p && p->remaps_tool_gcode;
    return c;
}

// Macro packages over klipper-toolchanger
//
// VRTX (Slimohan/VRTX) defines T0..T9 over `_VRTX_T`, which wraps SELECT_TOOL in
// the tool's offsets, standby handling and a guard that refuses the next change
// after a failed one. It has no unmount command of its own: its dock engine runs
// from the [toolchanger] pickup/dropoff gcode, so UNSELECT_TOOL stays.

namespace {

struct SwapMacroRow {
    const char* name;
    /// The package's marker macro.
    const char* marker_macro;
    const char* select_prefix;
};

constexpr SwapMacroRow kSwapMacroRows[] = {
    {"VRTX", "_VRTX_T", "T"},
};

/// Sanity bound on tool numbers probed for a command.
constexpr int kMaxSwapMacroNumber = 63;

} // namespace

bool SwapMacro::has_command(int number) const {
    return present && std::find(numbers.begin(), numbers.end(), number) != numbers.end();
}

SwapMacro resolve_swap_macro(const PrinterDiscovery& hw) {
    if (!hw.has_tool_changer()) {
        return {};
    }
    for (const auto& row : kSwapMacroRows) {
        if (!hw.has_macro(row.marker_macro)) {
            continue;
        }
        SwapMacro rule;
        rule.present = true;
        rule.provider_name = row.name;
        rule.select_prefix = row.select_prefix;
        for (int n = 0; n <= kMaxSwapMacroNumber; ++n) {
            if (hw.has_macro(rule.select_prefix + std::to_string(n))) {
                rule.numbers.push_back(n);
            }
        }
        return rule;
    }
    return {};
}

std::vector<std::string> feeder_macro_candidates(const PrinterDiscovery& hw);

Feeder resolve_feeder(const PrinterDiscovery& hw, const std::string& open_override,
                      const std::string& close_override) {
    const Provider* p = match(hw);
    if (!p || !p->open_gcode) {
        return {};
    }
    Feeder f;
    f.present = true;
    f.provider_name = p->name;
    f.detected_open = p->open_gcode(hw);
    f.detected_close = p->close_gcode(hw);
    f.open_gcode = resolve_macro_choice(open_override, f.detected_open);
    f.close_gcode = resolve_macro_choice(close_override, f.detected_close);
    f.open_choice = macro_choice_or_auto(open_override);
    f.close_choice = macro_choice_or_auto(close_override);

    auto candidates = feeder_macro_candidates(hw);
    if (!candidates.empty()) {
        f.macro_options.emplace_back(kAutoMacro);
        f.macro_options.insert(f.macro_options.end(), candidates.begin(), candidates.end());
    }
    return f;
}

std::vector<std::string> feeder_macro_candidates(const PrinterDiscovery& hw) {
    std::vector<std::string> out;
    const Provider* p = match(hw);
    if (!p || !p->open_gcode) {
        return out;
    }
    // A feeder macro is one of the controller's own MHC_* commands, or a macro
    // whose name says what it does. Everything else on the printer would be
    // noise in a picker.
    for (const auto& macro : hw.macros()) {
        const bool native = macro.rfind("MHC_", 0) == 0;
        const bool named =
            macro.find("OPEN") != std::string::npos || macro.find("CLOSE") != std::string::npos ||
            macro.find("FEEDER") != std::string::npos || macro.find("GRIP") != std::string::npos;
        if (native || named) {
            out.push_back(macro);
        }
    }
    std::sort(out.begin(), out.end());
    return out;
}

std::vector<std::string> required_status_objects(const PrinterDiscovery& hw) {
    const Provider* p = match(hw);
    std::vector<std::string> objects =
        p && p->status_objects ? p->status_objects(hw) : std::vector<std::string>{};
    if (resolve_lane_feed(hw).present) {
        objects.emplace_back(p->lane_feed_object);
    }
    return objects;
}

LaneFeed resolve_lane_feed(const PrinterDiscovery& hw) {
    const Provider* p = match(hw);
    if (!p || !p->read_lane_feed || !printer_has_object(hw, p->lane_feed_object)) {
        return {};
    }
    return LaneFeed{true, p->name, p->read_lane_feed};
}

ToolFeed resolve_tool_feed(const PrinterDiscovery& hw) {
    const Provider* p = match(hw);
    if (!p || !p->feed_gcode) {
        return {};
    }
    ToolFeed feed;
    feed.provider_name = p->name;
    feed.mounts_head = p->feed_mounts_head;
    // Z-Mod feeds per AFC lane; a changer whose firmware feeds each head
    // directly (WonderMaker ZR) publishes no lanes, so its heads are its tools.
    const auto& lanes = hw.afc_lane_names();
    const int heads = static_cast<int>(lanes.empty() ? hw.tool_names().size() : lanes.size());
    for (int head = 0; head < heads; ++head) {
        feed.head_gcode.push_back(p->feed_gcode(hw, head));
        feed.head_unload_gcode.push_back(p->unload_gcode ? p->unload_gcode(hw, head)
                                                         : std::string());
    }
    feed.present = std::any_of(feed.head_gcode.begin(), feed.head_gcode.end(),
                               [](const std::string& g) { return !g.empty(); });
    return feed;
}

ToolheadStyle head_style(const PrinterDiscovery& hw) {
    const Provider* p = match(hw);
    return p ? p->head_style : ToolheadStyle::AUTO;
}

bool feeds_through_mount(const PrinterDiscovery& hw) {
    const Provider* p = match(hw);
    return p && p->feeds_through_mount;
}

MaterialSource resolve_material_source(const PrinterDiscovery& hw) {
    const Provider* p = match(hw);
    if (!p || !p->material_write_gcode) {
        return {};
    }
    MaterialSource s;
    s.present = true;
    s.provider_name = p->name;
    s.write_gcode = p->material_write_gcode;
    return s;
}

std::optional<MaterialReading> read_materials(const nlohmann::json& status, int max_slots) {
    if (!status.is_object()) {
        return std::nullopt;
    }
    auto* it = helix::json_util::find_object(status, kZmodColorObject);
    if (it == nullptr) {
        return std::nullopt;
    }
    MaterialReading r;
    if (auto slots = zmod_color::parse_slots(*it, max_slots)) {
        std::vector<std::optional<SlotMaterial>> out(slots->size());
        for (size_t i = 0; i < slots->size(); ++i) {
            if (!(*slots)[i]) {
                continue;
            }
            SlotMaterial m;
            m.material = (*slots)[i]->material;
            m.rgb = parse_hex_color((*slots)[i]->hex);
            m.filament_present = (*slots)[i]->filament_present;
            out[i] = std::move(m);
        }
        r.slots = std::move(out);
    }
    r.valid_types = zmod_color::parse_valid_types(*it);
    r.palette = zmod_color::parse_palette(*it);
    if (!r.slots && !r.valid_types && !r.palette) {
        return std::nullopt;
    }
    return r;
}

std::optional<ToolReading> read_tool(const nlohmann::json& status) {
    if (!status.is_object()) {
        return std::nullopt;
    }
    // [medusahc] wins when present: it reads pin_watch itself and adds the
    // operation phase and the explicit sensor_error flag on top.
    auto* medusa = helix::json_util::find_object(status, kMedusaObject);
    if (medusa != nullptr) {
        if (auto r = read_medusahc(*medusa)) {
            return r;
        }
    }
    for (const auto& [key, value] : status.items()) {
        if ((key == "pin_watch" || key.rfind("pin_watch ", 0) == 0) && value.is_object()) {
            if (auto r = read_pin_watch(value)) {
                return r;
            }
        }
    }
    auto* zmod = helix::json_util::find_object(status, kZmodColorObject);
    if (zmod != nullptr) {
        if (auto r = read_zmod_color(*zmod)) {
            return r;
        }
    }
    return std::nullopt;
}

std::optional<ToolReading> read_tool(const nlohmann::json& status, std::string_view provider_name) {
    if (provider_name == kZrProviderName) {
        if (!status.is_object()) {
            return std::nullopt;
        }
        return read_zr(status);
    }
    return read_tool(status);
}

bool sensor_error_is_fault(const ToolReading& reading, bool swap_in_flight) {
    if (!reading.sensor_error) {
        return false;
    }
    if (reading.sensor_error_reported) {
        const bool carriage_known = reading.current_tool && *reading.current_tool >= -1;
        return swap_in_flight || !carriage_known;
    }
    return !swap_in_flight;
}

} // namespace helix::toolchanger_addon
