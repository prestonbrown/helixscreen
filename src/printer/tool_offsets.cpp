// SPDX-License-Identifier: GPL-3.0-or-later

#include "tool_offsets.h"

#include "indx_contract.h"
#include "json_utils.h"
#include "printer_discovery.h"
#include "toolchanger_addon.h"

#include <algorithm>
#include <cmath>
#include <cstdio>

#include "hv/json.hpp"

namespace helix::tool_offsets {

/// One firmware's per-tool offset model. The header declares it only as an
/// opaque type: an OffsetReader points at one row of the table below.
struct Provider {
    const char* name;
    /// Whether this printer uses this model.
    bool (*detect)(const PrinterDiscovery& hw);
    /// Which axes this model keeps. A false here makes read/set/save answer
    /// nothing for that axis, so a caller can loop kAllAxes blindly.
    bool (*supports_axis)(Axis axis);
    /// Status objects beyond what the tool-changer subscription already asks
    /// for. Takes the printer because an object's name can depend on how the
    /// config spells it.
    std::vector<std::string> (*status_objects)(const PrinterDiscovery& hw);
    /// Pull one axis of one tool's offset, in microns, out of a status frame.
    /// @p store_object is OffsetReader::store_object - the exact status key of
    /// a single-object store, resolved from the config-case section name once
    /// at discovery, so no read has to scan the frame for it.
    std::optional<int> (*read)(const nlohmann::json& status, const std::string& store_object,
                               Axis axis, int tool_index, const std::string& tool_name);
    /// The offset added to every tool's own; nullptr when the model keeps none.
    std::optional<int> (*read_global_z)(const nlohmann::json& status);
    /// Runtime write - takes effect now, not persisted. nullptr for a
    /// read-only model, one the printer measures and writes itself.
    std::string (*set_gcode)(const PrinterDiscovery& hw, Axis axis, int tool_index, int microns);
    /// Durable write. Self-sufficient and idempotent after set_gcode().
    std::string (*save_gcode)(const PrinterDiscovery& hw, Axis axis, int tool_index, int microns);
    /// Whether save_gcode() only stages the change, awaiting SAVE_CONFIG.
    bool persist_needs_save_config;
    /// Gcode that applies a MOUNTED tool's stored offset to the head now, for a
    /// model whose writes otherwise wait for the next tool change. nullptr when
    /// a write already takes effect on the next move.
    std::string (*activate_gcode)(const PrinterDiscovery& hw, int tool_index);
    /// The tool number the probe's z_offset belongs to, or -1 when a probe
    /// calibration does not depend on which tool is mounted.
    int probe_reference_tool;
    /// For a model with no set_gcode: gcode that stages the tool's LIVE value
    /// on this axis for SAVE_CONFIG, or empty when nothing can move the axis
    /// without staging it. nullptr on every model that needs none.
    std::string (*stage_gcode)(Axis axis, int tool_index) = nullptr;
    /// The probe reads only with probe_reference_tool mounted, so a calibration
    /// with any other tool, or none, is refused rather than asked about.
    bool probe_needs_reference_mounted = false;
};

namespace {

/// Render a double as a bare decimal literal - the form every firmware here
/// parses as a number.
std::string mm_literal(int microns) {
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%.3f", static_cast<double>(microns) / 1000.0);
    return buf;
}

/// Round rather than truncate: these values round-trip through a float, so a
/// nominal -0.150 arrives as -0.1499999 and truncation would drift by a micron
/// every time the UI echoed the value back.
std::optional<int> to_microns(const nlohmann::json& value) {
    if (!value.is_number()) {
        return std::nullopt;
    }
    return static_cast<int>(std::lround(value.get<double>() * 1000.0));
}

/// Fetch status.<object> as an object, or nullptr.
const nlohmann::json* status_object(const nlohmann::json& status, const std::string& object) {
    if (!status.is_object()) {
        return nullptr;
    }
    auto* it = helix::json_util::find_object(status, object);
    if (it == nullptr) {
        return nullptr;
    }
    return &(*it);
}

// --- MedusaHC-style: a TOOL_OFFSET macro holding every tool's offset ---------
//
// Irbis3D/MedusaHC keeps the runtime offsets as variables on one macro,
// `[gcode_macro _TOOL_OFFSET]` with `variable_t<N>_off_{x,y,z}`, and the
// durable copy in save_variables under `t<N>_gcode_{x,y,z}_offset`, which its
// controller loads into the macro at startup. The controller resolves the macro
// as `_TOOL_OFFSET` first and the unprefixed `TOOL_OFFSET` second, and so does
// this row, so either spelling is the store the machine prints with.
//
// The controller applies the mounted tool's X/Y/Z absolutely with
// SET_GCODE_OFFSET on every swap (`MHC_TOOL_OFFSET T=<n>` does the same on
// demand), so writing a variable changes nothing on the head until the next
// swap or that command. activate_gcode below is the "now" half.
//
// A MedusaHC can ALSO run klipper-toolchanger beside its controller, so it can
// match both rows and must come first. Writing klipper-toolchanger's own offset
// there would set a value the controller never reads.
//
// Detection is the macro itself rather than the machine, so any config using
// this store is covered and the row does not go stale when the hardware is
// rebranded.

/// The offset macro as printer.cfg spells it: the `_`-prefixed name when the
/// printer has it, else the plain one, else empty.
std::string tool_offset_macro_name(const PrinterDiscovery& hw) {
    for (const char* candidate : {"_TOOL_OFFSET", "TOOL_OFFSET"}) {
        std::string name = hw.macro_config_name(candidate);
        if (!name.empty()) {
            return name;
        }
    }
    return {};
}

bool detect_tool_offset_macro(const PrinterDiscovery& hw) {
    // The macro AND more than one toolhead. `TOOL_OFFSET` is a plausible name
    // for a hand-written macro on a single-extruder machine, and matching on it
    // alone would put the tool selector on such a printer and point its buttons
    // at `t0_off_z` in a macro that has no such variable and a [save_variables]
    // section that need not exist. supports_per_tool_offsets() promises false on
    // every single-toolhead printer; this is what keeps that promise.
    return !tool_offset_macro_name(hw).empty() && hw.tool_names().size() > 1;
}

std::vector<std::string> status_objects_tool_offset_macro(const PrinterDiscovery& hw) {
    // The name as printer.cfg spells it, not the uppercased one we matched on:
    // Klipper never resolves a subscription request case-insensitively, and an
    // object it cannot look up is silently absent from every frame rather than
    // an error. Asking for "gcode_macro TOOL_OFFSET" on a machine configured
    // `[gcode_macro Tool_Offset]` therefore reads empty forever.
    const std::string name = tool_offset_macro_name(hw);
    if (name.empty()) {
        return {};
    }
    return {"gcode_macro " + name};
}

/// `t<n>_off_<axis>`, the runtime variable on the offset macro.
std::string tool_offset_variable(int tool_index, Axis axis) {
    return "t" + std::to_string(tool_index) + "_off_" + axis_letter(axis);
}

std::optional<int> read_tool_offset_macro(const nlohmann::json& status,
                                          const std::string& store_object, Axis axis,
                                          int tool_index, const std::string& /*tool_name*/) {
    if (tool_index < 0) {
        return std::nullopt;
    }
    // store_object is "gcode_macro <section as printer.cfg spells it>", the
    // key Klipper actually publishes - a direct find, whatever the casing.
    const nlohmann::json* macro = status_object(status, store_object);
    if (!macro) {
        return std::nullopt;
    }
    auto it = macro->find(tool_offset_variable(tool_index, axis));
    if (it == macro->end()) {
        return std::nullopt;
    }
    return to_microns(*it);
}

std::string set_tool_offset_macro(const PrinterDiscovery& hw, Axis axis, int tool_index,
                                  int microns) {
    // MACRO= is a mux key registered on the CONFIG-case name, not the alias
    // (klippy/extras/gcode_macro.py registers `name`, not `self.alias`), so a
    // capitalised MACRO= is rejected outright on a `[gcode_macro Tool_Offset]`
    // machine - the command errors rather than silently missing.
    const std::string name = tool_offset_macro_name(hw);
    if (name.empty()) {
        return {};
    }
    return "SET_GCODE_VARIABLE MACRO=" + name +
           " VARIABLE=" + tool_offset_variable(tool_index, axis) + " VALUE=" + mm_literal(microns);
}

std::string save_tool_offset_macro(const PrinterDiscovery& hw, Axis axis, int tool_index,
                                   int microns) {
    // Both stores, so the save stands alone: SAVE_VARIABLE is the durable copy,
    // the macro variable is what the machine actually prints with. SAVE_VARIABLE
    // lands immediately - no SAVE_CONFIG, no restart.
    const std::string runtime = set_tool_offset_macro(hw, axis, tool_index, microns);
    if (runtime.empty()) {
        // No macro to write the runtime half into. Persisting alone would leave
        // the durable store and the value the machine prints with disagreeing
        // until the next restart, so write neither.
        return {};
    }
    return "SAVE_VARIABLE VARIABLE=t" + std::to_string(tool_index) + "_gcode_" + axis_letter(axis) +
           "_offset VALUE=" + mm_literal(microns) + "\n" + runtime;
}

std::string activate_tool_offset_macro(const PrinterDiscovery& hw, int tool_index) {
    // MHC_TOOL_OFFSET is the [medusahc] controller's own command; MOVE=0
    // shifts the coordinate system without moving the head over the print.
    if (!hw.has_medusahc()) {
        return {};
    }
    return "MHC_TOOL_OFFSET T=" + std::to_string(tool_index) + " MOVE=0";
}

// --- Bondtech INDX: save_variables, written by its own calibration ---------
//
// INDX's calibration macros measure each tool against tool 0 and keep the
// result in save_variables as t<n>_offset_x|y|z, plus a global_z_offset added
// to every tool. Its tool-change macros apply them; nothing else writes them,
// so the row is read-only. The INDX Suite also publishes them in
// indx_api.screen (offsets, global_z_offset), read first: null there means
// never saved.
bool supports_axis_all(Axis /*axis*/) {
    return true;
}

/// save_variables.variables, or nullptr.
const nlohmann::json* save_variables(const nlohmann::json& status) {
    const nlohmann::json* sv = status_object(status, "save_variables");
    if (!sv) {
        return nullptr;
    }
    return helix::json_util::find_object(*sv, "variables");
}

/// WonderMaker ZR: save_variables `t<n>_offset` = [x, y, z] in mm, measured
/// against T0 (whose entry is 0, 0, 0) by the printer's own calibration
/// (CALIBRATE_OFFSET_ALL_*, CALIBRATE_TOOL_Z_OFFSET on its load-cell post).
/// Its tool change applies them with SET_GCODE_OFFSET.
std::optional<int> read_wondermaker_zr(const nlohmann::json& status,
                                       const std::string& /*store_object*/, Axis axis,
                                       int tool_index, const std::string& /*tool_name*/) {
    const nlohmann::json* vars = save_variables(status);
    if (!vars || tool_index < 0) {
        return std::nullopt;
    }
    auto it = vars->find("t" + std::to_string(tool_index) + "_offset");
    if (it == vars->end() || !it->is_array() || it->size() != 3) {
        return std::nullopt;
    }
    return to_microns((*it)[static_cast<size_t>(axis_index(axis))]);
}

std::optional<int> read_indx(const nlohmann::json& status, const std::string& /*store_object*/,
                             Axis axis, int tool_index, const std::string& /*tool_name*/) {
    // The INDX Suite's screen copy first; null there (never saved) is no reading.
    if (const auto* screen =
            helix::indx::screen_tool_offset(status, tool_index, axis_letter(axis))) {
        return to_microns(*screen);
    }
    const nlohmann::json* vars = save_variables(status);
    if (!vars || tool_index < 0) {
        return std::nullopt;
    }
    const std::string key = "t" + std::to_string(tool_index) + "_offset_" + axis_letter(axis);
    auto it = vars->find(key);
    if (it == vars->end()) {
        return std::nullopt;
    }
    return to_microns(*it);
}

std::optional<int> read_global_z_indx(const nlohmann::json& status) {
    if (const auto* screen = helix::indx::screen_global_z_offset(status)) {
        return to_microns(*screen);
    }
    const nlohmann::json* vars = save_variables(status);
    if (!vars) {
        return std::nullopt;
    }
    auto it = vars->find("global_z_offset");
    if (it == vars->end()) {
        return std::nullopt;
    }
    return to_microns(*it);
}

std::vector<std::string> status_objects_none(const PrinterDiscovery& /*hw*/);

// --- viesturz/klipper-toolchanger -------------------------------------------
//
// Each `tool T<n>` object publishes gcode_x/y/z_offset, and ToolGcodeTransform
// adds all three to every move:
//
//     transformed_pos = [newpos[0] + self.tool.gcode_x_offset,
//                        newpos[1] + self.tool.gcode_y_offset,
//                        newpos[2] + self.tool.gcode_z_offset] + newpos[3:]
//
// Because the transform reads the attribute per move, SET_TOOL_PARAMETER takes
// effect on the next move - no re-select needed and no gcode_move involvement.
// It is absolute and one parameter per command, so X, Y and Z are three
// separate writes. SAVE_TOOL_PARAMETER goes through configfile.set(), i.e. a
// pending config change awaiting SAVE_CONFIG, and persists whatever the tool
// currently holds - it must follow a SET_TOOL_PARAMETER for the same name in
// the same Klipper session or the firmware rejects it.
//
// Only the offset model from the 2025.12 gcode-transform rework is supported.
// Older builds folded tool offsets into the user's gcode_move offset, where a
// baby-step and a tool change fight each other; we do not detect or paper over
// that.
bool detect_toolchanger(const PrinterDiscovery& hw) {
    return hw.has_tool_changer();
}

bool supports_axis_toolchanger(Axis /*axis*/) {
    return true;
}

/// The tool parameter (and status field - they are the same name) for an axis.
const char* toolchanger_param(Axis axis) {
    static constexpr const char* names[] = {"gcode_x_offset", "gcode_y_offset", "gcode_z_offset"};
    return names[axis_index(axis)];
}

std::optional<int> read_toolchanger(const nlohmann::json& status,
                                    const std::string& /*store_object*/, Axis axis,
                                    int /*tool_index*/, const std::string& tool_name) {
    if (tool_name.empty()) {
        return std::nullopt;
    }
    const nlohmann::json* tool = status_object(status, "tool " + tool_name);
    if (!tool) {
        return std::nullopt;
    }
    auto it = tool->find(toolchanger_param(axis));
    if (it == tool->end()) {
        return std::nullopt;
    }
    return to_microns(*it);
}

std::vector<std::string> status_objects_none(const PrinterDiscovery& /*hw*/) {
    return {};
}

std::string set_toolchanger(const PrinterDiscovery& /*hw*/, Axis axis, int tool_index,
                            int microns) {
    return "SET_TOOL_PARAMETER T=" + std::to_string(tool_index) +
           " PARAMETER=" + toolchanger_param(axis) + " VALUE=" + mm_literal(microns);
}

std::string save_toolchanger(const PrinterDiscovery& hw, Axis axis, int tool_index, int microns) {
    // SAVE_TOOL_PARAMETER persists whatever the tool currently holds, so set the
    // value first and the pair is both self-sufficient and idempotent after a
    // set_tool_offset_gcode() with the same value.
    return set_toolchanger(hw, axis, tool_index, microns) +
           "\nSAVE_TOOL_PARAMETER T=" + std::to_string(tool_index) +
           " PARAMETER=" + toolchanger_param(axis);
}

// --- Reforge (Klipper4FlashForge/firmware) on the Creator 5 ------------------
//
// ff_toolchange publishes klipper-toolchanger's `toolchanger` and `tool T<n>`
// objects, gcode_x/y/z_offset included, so it reads exactly like the row
// below. It does not register SET_TOOL_PARAMETER or SAVE_TOOL_PARAMETER
// (docs/toolchange.md: "deliberately absent"). The published offsets are
// derived, not stored: ff_toolchange._derive_offsets() computes X/Y as each
// tool's measured nozzle position minus the base tool's, and Z as the
// nozzle-to-station gap plus the tool's z_adjust. HelixScreen sets none of
// them: X and Y have no setter at all, and Z's only one, TOOL_Z_ADJUST, edits
// z_adjust rather than the published offset.
//
// Three things move them live. Calibration (TOOL_CALIBRATE_TOOL_OFFSET, run
// per tool by CALIBRATE_TOOL_OFFSETS) and TOOL_LOCATE_SENSOR stage what they
// measured with configfile.set() (ff_tool.py set_nozzle,
// ff_tool_offset.py set_station). TOOL_Z_ADJUST TOOL=<n> ADJUST=|VALUE=
// changes z_adjust live and stages it only with SAVE=1 (ff_toolchange.py
// cmd_TOOL_Z_ADJUST, ff_tool.py set_z_adjust). So a save stages Z with
// `TOOL_Z_ADJUST TOOL=<n> ADJUST=0 SAVE=1` - the live z_adjust plus zero,
// staged - and then SAVE_CONFIG commits everything (docs/calibration.md). The
// fork's configfile.set() marks the config pending even for an unchanged value.
//
// Keyed on the ff_toolchange object rather than on the machine, and ahead of
// klipper-toolchanger because it matches that row too.
constexpr const char* kReforgeChangerObject = "ff_toolchange";

std::string stage_reforge(Axis axis, int tool_index) {
    if (axis != Axis::Z) {
        return {};
    }
    return "TOOL_Z_ADJUST TOOL=" + std::to_string(tool_index) + " ADJUST=0 SAVE=1";
}

bool detect_reforge(const PrinterDiscovery& hw) {
    const auto& objects = hw.printer_objects();
    return hw.has_tool_changer() &&
           std::find(objects.begin(), objects.end(), kReforgeChangerObject) != objects.end();
}

const std::vector<Provider>& providers() {
    // Row order is match priority, as in z_offset_persistence.cpp. MedusaHC
    // before klipper-toolchanger: it can run klipper-toolchanger too, so it
    // can match both rows, and the later one would write a store its
    // controller never reads. Reforge before klipper-toolchanger for the same
    // reason: the later row would send commands its firmware does not have.
    // INDX's subscription already carries save_variables, so its row asks for
    // nothing more.
    static const std::vector<Provider> table = {
        {"INDX save_variables", &helix::indx::present, &supports_axis_all, &status_objects_none,
         &read_indx, &read_global_z_indx, nullptr, nullptr, false, nullptr, -1},
        // Read-only: the printer measures and writes these itself. Its
        // tool-changer subscription already carries save_variables. The bed
        // probe belongs to T0: Z homing and probing always mount T0, and the
        // other heads' offsets are measured against it.
        {"WonderMaker ZR save_variables", &helix::toolchanger_addon::wondermaker_zr_present,
         &supports_axis_all, &status_objects_none, &read_wondermaker_zr, nullptr, nullptr, nullptr,
         false, nullptr, 0, /*stage_gcode=*/nullptr, /*probe_needs_reference_mounted=*/true},
        {"TOOL_OFFSET macro", &detect_tool_offset_macro, &supports_axis_all,
         &status_objects_tool_offset_macro, &read_tool_offset_macro, nullptr,
         &set_tool_offset_macro, &save_tool_offset_macro, false, &activate_tool_offset_macro, -1},
        {"Reforge ff_toolchange", &detect_reforge, &supports_axis_toolchanger, &status_objects_none,
         &read_toolchanger, nullptr, nullptr, nullptr, true, nullptr,
         // T0 is the base tool X and Y are measured against. Whether a probe
         // calibration here depends on the mounted tool is not established
         // (Z carries each tool's own station gap), so this keeps the
         // klipper-toolchanger answer.
         0, &stage_reforge},
        {"klipper-toolchanger", &detect_toolchanger, &supports_axis_toolchanger,
         &status_objects_none, &read_toolchanger, nullptr, &set_toolchanger, &save_toolchanger,
         true, nullptr,
         // Each tool's gcode offsets are measured against T0 (the example
         // calibrate-offsets.cfg probes the others relative to it), and every
         // move adds the mounted tool's own, so the probe's z_offset is T0's.
         0},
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

/// The matched row when HelixScreen may write it, else nullptr.
const Provider* match_writable(const PrinterDiscovery& hw) {
    const Provider* p = match(hw);
    return p != nullptr && p->set_gcode != nullptr ? p : nullptr;
}

} // namespace

bool supports_per_tool_offsets(const PrinterDiscovery& hw) {
    return match_writable(hw) != nullptr;
}

bool supports_axis(const PrinterDiscovery& hw, Axis axis) {
    const Provider* p = match_writable(hw);
    return p != nullptr && p->supports_axis(axis);
}

bool reads_axis(const PrinterDiscovery& hw, Axis axis) {
    const Provider* p = match(hw);
    return p != nullptr && p->supports_axis(axis);
}

bool firmware_stages_axis(const PrinterDiscovery& hw, Axis axis) {
    const Provider* p = match(hw);
    return p != nullptr && p->set_gcode == nullptr && p->persist_needs_save_config &&
           p->supports_axis(axis);
}

std::vector<std::string> required_status_objects(const PrinterDiscovery& hw) {
    if (const Provider* p = match(hw)) {
        return p->status_objects(hw);
    }
    return {};
}

OffsetReader resolve_reader(const PrinterDiscovery& hw) {
    OffsetReader reader;
    reader.provider = match(hw);
    if (reader.provider) {
        // A single-object store is exactly the extra subscription the row
        // asks for, already spelled the way Klipper publishes it.
        const auto objects = reader.provider->status_objects(hw);
        if (!objects.empty()) {
            reader.store_object = objects.front();
        }
    }
    return reader;
}

std::optional<int> read_tool_offset_microns(const OffsetReader& reader,
                                            const nlohmann::json& status, Axis axis, int tool_index,
                                            const std::string& tool_name) {
    // By the resolved model, never by the frame's schema: a MedusaHC delta
    // frame carrying only `tool T0` must not be answered from
    // klipper-toolchanger's copy, and an axis the model does not keep is
    // "no news" even when some other object in the frame has a value for it.
    const Provider* p = reader.provider;
    if (!p || !p->supports_axis(axis)) {
        return std::nullopt;
    }
    return p->read(status, reader.store_object, axis, tool_index, tool_name);
}

std::optional<int> read_global_z_offset_microns(const OffsetReader& reader,
                                                const nlohmann::json& status) {
    const Provider* p = reader.provider;
    if (!p || !p->read_global_z) {
        return std::nullopt;
    }
    return p->read_global_z(status);
}

std::string set_tool_offset_gcode(const PrinterDiscovery& hw, Axis axis, int tool_index,
                                  int microns) {
    const Provider* p = match_writable(hw);
    if (!p || !p->supports_axis(axis) || tool_index < 0) {
        return {};
    }
    return p->set_gcode(hw, axis, tool_index, microns);
}

std::string save_tool_offset_gcode(const PrinterDiscovery& hw, Axis axis, int tool_index,
                                   int microns) {
    const Provider* p = match_writable(hw);
    if (!p || !p->supports_axis(axis) || tool_index < 0) {
        return {};
    }
    return p->save_gcode(hw, axis, tool_index, microns);
}

std::string stage_live_offset_gcode(const PrinterDiscovery& hw, Axis axis, int tool_index) {
    const Provider* p = match(hw);
    if (!p || !p->stage_gcode || !p->supports_axis(axis) || tool_index < 0) {
        return {};
    }
    return p->stage_gcode(axis, tool_index);
}

std::string activate_mounted_offset_gcode(const PrinterDiscovery& hw, int tool_index,
                                          int mounted_tool) {
    const Provider* p = match_writable(hw);
    if (!p || !p->activate_gcode || tool_index < 0 || tool_index != mounted_tool) {
        return {};
    }
    return p->activate_gcode(hw, tool_index);
}

bool persist_requires_save_config(const PrinterDiscovery& hw) {
    const Provider* p = match(hw);
    return p && p->persist_needs_save_config;
}

std::optional<int> probe_reference_tool(const PrinterDiscovery& hw) {
    const Provider* p = match(hw);
    if (!p || p->probe_reference_tool < 0) {
        return std::nullopt;
    }
    return p->probe_reference_tool;
}

bool probe_needs_reference_mounted(const PrinterDiscovery& hw) {
    const Provider* p = match(hw);
    return p && p->probe_reference_tool >= 0 && p->probe_needs_reference_mounted;
}

std::string provider_name(const PrinterDiscovery& hw) {
    const Provider* p = match(hw);
    return p ? p->name : std::string{};
}

} // namespace helix::tool_offsets
