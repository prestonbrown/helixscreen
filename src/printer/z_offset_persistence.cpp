// SPDX-License-Identifier: GPL-3.0-or-later

#include "z_offset_persistence.h"

#include "config.h"
#include "json_utils.h"
#include "printer_discovery.h"
#include "spdlog/spdlog.h"
#include "toolchanger_addon.h"

#include <cmath>
#include <string>

namespace helix::zoffset {
namespace {

/// One firmware that stores the z-offset outside gcode_move.
struct Provider {
    const char* name;
    /// Whether this printer's objects list identifies the firmware.
    bool (*detect)(const PrinterDiscovery& hw);
    /// Status objects that carry the stored value.
    std::vector<std::string> status_objects;
    /// One-shot command that turns persistence on, or nullptr.
    const char* enable_gcode;
    /// Command clearing a stale probe delta the firmware subtracts before
    /// persisting an adjustment, or nullptr when it has no such variable.
    const char* stale_delta_clear_gcode;
    /// Pull the stored offset, in microns, out of a status frame.
    std::optional<int> (*read)(const nlohmann::json& status);
    /// Read whether enable_gcode's setting is already on, or nullptr where the
    /// firmware exposes no such flag. Must answer nullopt when the frame does
    /// not carry the key: absence is silence, not an off.
    std::optional<bool> (*read_enabled)(const nlohmann::json& status);
    /// Predicate a status frame must satisfy to PROVE this row's storage is
    /// absent - i.e. that the detect macro matched something other than this
    /// firmware. nullptr where the detect macro is unambiguous and the match
    /// therefore cannot be wrong. Must answer false for "no news": a frame
    /// that simply does not carry the store is not evidence of absence.
    bool (*refuted_by)(const nlohmann::json& status);
    /// Whether this firmware, on this machine, sets the mounted head's offset
    /// absolutely at every tool pickup and saves a Z_ADJUST against that head
    /// alone. nullptr where the firmware keeps one machine-wide offset.
    bool (*offset_per_head)(const PrinterDiscovery& hw);
    /// Command that stores the live offset where the firmware keeps it, sent
    /// after an adjustment made while idle, or nullptr where the firmware's own
    /// SET_GCODE_OFFSET handling already stores every adjustment.
    const char* idle_store_gcode;
    /// idle_store_gcode stores only offsets below this many microns and skips
    /// the rest without a word; nullopt where it stores any offset.
    std::optional<int> idle_store_limit_microns;
};

/// Fetch status.<object>.<member> as an object, or nullptr.
const nlohmann::json* nested_object(const nlohmann::json& status, const char* object,
                                    const char* member) {
    if (!status.is_object()) {
        return nullptr;
    }
    auto* outer = helix::json_util::find_object(status, object);
    if (outer == nullptr) {
        return nullptr;
    }
    auto* inner = helix::json_util::find_object(*outer, member);
    if (inner == nullptr) {
        return nullptr;
    }
    return &(*inner);
}

/// Read a firmware on/off flag out of an already-located variables dict.
/// nullopt for a missing key or a type we cannot read - the frame is silent
/// about the setting, which no caller may treat as an off.
std::optional<bool> read_flag(const nlohmann::json* variables, const char* key) {
    if (!variables) {
        return std::nullopt;
    }
    auto it = variables->find(key);
    if (it == variables->end()) {
        return std::nullopt;
    }
    // Both spellings are live: a firmware that stores the flag as a Python bool
    // serialises true/false, one that stores it as an int serialises 0/1, and
    // Forge-X emits BOTH - the integer for a param still at its declared
    // default, the bool once something has set it explicitly.
    if (it->is_boolean()) {
        return it->get<bool>();
    }
    if (it->is_number()) {
        return it->get<double>() != 0.0;
    }
    return std::nullopt;
}

// ZMOD (AD5M / AD5X and friends)
//
// ZMOD's SET_GCODE_OFFSET override writes every offset the user dials in to the
// `gcode_offsets` save-variable, its END_PRINT/CANCEL_PRINT zero the live
// gcode_move offset, and START_PRINT re-applies the stored one via
// LOAD_GCODE_OFFSET, gated on the load_zoffset save-variable that
// read_enabled_zmod() below reads.
//
// The write is `z - _TEST_POINT.temp_z_offset`: mid-print that subtraction is
// the point, excluding the per-print probe delta START_PRINT stashed in the
// variable. Through ZMOD 1.7.2 the variable is zeroed only at
// BED_MESH_CALIBRATE, _MESH_TEST, SAVE_ZMOD_DATA and boot - not at
// END_PRINT/CANCEL_PRINT - so an adjustment sent while idle AFTER a print
// stores the intended value minus the last print's delta (ghzserg/zmod#699).
// ghzserg/z_ad5x@6a0adf3 zeroes it in _COMMON_END_PRINT, which both END_PRINT and
// CANCEL_PRINT call, and no release carries that yet. Callers clear the
// variable right before an idle adjustment: load-bearing on firmware without
// that zeroing, a write of zero over zero on firmware with it. The command lives here because only
// ZMOD has the variable.
//
// That zeroing also covers the live gcode_move offset at print end in the
// alt-screen config, so post-print the live offset reads 0 while the stored
// value stands. Reading the stored one is exactly what this provider is for.
std::optional<int> read_zmod(const nlohmann::json& status) {
    const nlohmann::json* variables = nested_object(status, "save_variables", "variables");
    if (!variables) {
        return std::nullopt;
    }
    // ZMOD stores a per-axis dict; LOAD_GCODE_OFFSET iterates it, so sibling
    // axes are legal and only z concerns us.
    auto* offsets = helix::json_util::find_object(*variables, "gcode_offsets");
    if (offsets == nullptr) {
        return std::nullopt;
    }
    auto z = offsets->find("z");
    if (z == offsets->end() || !z->is_number()) {
        // Seeded as {'z': None} before the first SET_GCODE_OFFSET.
        return std::nullopt;
    }
    // Round rather than truncate: the stored value is an accumulation of
    // relative Z_ADJUST deltas, so a nominal -0.150 arrives as -0.1499999.
    return static_cast<int>(std::lround(z->get<double>() * 1000.0));
}

// ZMOD ships no load_zoffset key. Its `start_led` delayed_gcode runs
// GET_ZMOD_DATA ten seconds after every Klipper start, which reads
// `save_variables.variables['load_zoffset']|default(1)|int` and writes the
// result straight back - and Klipper's Jinja is non-strict, so an absent key
// really does take the default. The setting therefore comes up ON by itself and
// a 0 here is always a deliberate user choice. Two consequences for the enable
// gate: sending the gcode buys nothing on a healthy ZMOD box, and the ten-second
// window before the key exists must read as unknown rather than off.
std::optional<bool> read_enabled_zmod(const nlohmann::json& status) {
    return read_flag(nested_object(status, "save_variables", "variables"), "load_zoffset");
}

// Forge-X (FlashForge Adventurer 5M / Pro mod)
//
// The mod's klippy plugin keeps its parameters - z-offset among them - in its
// own INI store, not klipper's save_variables, and mirrors them into the
// `mod_params` status object. Its SET_GCODE_OFFSET override persists every
// offset the user dials in; print start re-applies the stored one only when
// the load_zoffset param is on, hence the enable command.
std::optional<int> read_forge_x(const nlohmann::json& status) {
    const nlohmann::json* variables = nested_object(status, "mod_params", "variables");
    if (!variables) {
        return std::nullopt;
    }
    const auto z = helix::json_util::read_field<double>(*variables, "z_offset");
    if (!z) {
        // Not written until the firmware's first SET_GCODE_OFFSET Z=.
        return std::nullopt;
    }
    // Same accumulate-and-round treatment as ZMOD: the stored value is the sum
    // of relative Z_ADJUST deltas, so a nominal -0.150 arrives as -0.1499999.
    return static_cast<int>(std::lround(*z * 1000.0));
}

// The mod's plugin populates every declared param when it loads, so once
// mod_params is subscribed the key is always present; the declared default in
// mod_params.json is 0. An off here is thus the shipped state rather than a user
// decision, which is what makes the one enable write worth sending on this
// firmware and not on ZMOD.
std::optional<bool> read_enabled_forge_x(const nlohmann::json& status) {
    return read_flag(nested_object(status, "mod_params", "variables"), "load_zoffset");
}

// Helper-Script save-zoffset (Creality K1/K1C/K1 Max and friends)
//
// Guilouz's Helper-Script ships save-zoffset.cfg: it wraps SET_GCODE_OFFSET
// (rename_existing: _SET_GCODE_OFFSET), mirrors every offset into the
// `zoffset` save-variable, and a boot-time delayed_gcode re-applies that value
// 2s after every Klipper start. The module IS a z-offset persistence provider:
// the offset survives restarts without any probe fold.
//
// That is exactly why our "Save Z Offset" is dangerous on these boxes
// (prestonbrown/helixscreen#1401): Z_OFFSET_APPLY_PROBE folds the gcode offset
// into the probe's z_offset, SAVE_CONFIG restarts Klipper, and the boot gcode
// re-applies the SAME offset on top - the probe value grows by the full offset
// on every save cycle (observed 0.060 -> 2.515mm over five cycles, ending in
// nozzle-on-bed). Detection flips the save path to firmware-managed, the same
// treatment ZMOD and Forge-X already get.
std::optional<int> read_helper_script(const nlohmann::json& status) {
    const nlohmann::json* variables = nested_object(status, "save_variables", "variables");
    if (!variables) {
        return std::nullopt;
    }
    auto* zoffset = helix::json_util::find_object(*variables, "zoffset");
    if (zoffset == nullptr) {
        return std::nullopt;
    }
    auto z = zoffset->find("z");
    if (z == zoffset->end() || !z->is_number()) {
        // Seeded as {'z': None} before the first wrapped SET_GCODE_OFFSET.
        return std::nullopt;
    }
    return static_cast<int>(std::lround(z->get<double>() * 1000.0));
}

// The detect macro for this row is the WRAPPER, not a vendor-unique name, so
// the match proves only that SOMETHING shadows SET_GCODE_OFFSET. Wrapping it to
// log, clamp, or fan out per-tool offsets is a standard Voron / Klippain /
// toolchanger pattern, and such a wrapper stores nothing. This is the frame
// that tells the two apart: save-zoffset.cfg SAVE_VARIABLEs `zoffset` on every
// wrapped call and its boot delayed_gcode reads it straight back, so a
// save_variables store delivered WITH its variables member and carrying no
// `zoffset` key at all is positive evidence the module is not installed.
//
// The distinction that keeps this on the safe side of #1401: `zoffset` present
// but seeded as {'z': None} is the module installed and not yet used, which is
// emphatically NOT a refutation. Only total absence of the key refutes.
bool refuted_helper_script(const nlohmann::json& status) {
    const nlohmann::json* variables = nested_object(status, "save_variables", "variables");
    if (!variables) {
        // No news. save_variables is delta-only, and it can arrive without its
        // variables member; neither shape proves anything either way.
        return false;
    }
    return variables->find("zoffset") == variables->end();
}

// QIDI stock firmware (Q2, Plus4, Q1 Pro)
//
// QIDI keeps the offset in klipper's save_variables as a flat `z_offset`
// float. Its PRINT_START zeroes the live offset, probes, and then runs
// `set_zoffset`, an absolute `SET_GCODE_OFFSET Z=` of the stored value.
// PRINT_END and CANCEL_PRINT run `save_zoffset`, which stores the live
// homing_origin.z back (only below 0.5 mm). PRINT_END leaves the live offset
// standing, so after a print Klipper's live offset is non-zero and equals the
// stored one.
//
// That is what makes a probe fold dangerous here: Z_OFFSET_APPLY_PROBE folds
// the live offset into the probe's z_offset, and the next PRINT_START applies
// the stored offset on top, so the nozzle sits the offset too high or low
// (prestonbrown/helixscreen#2234).
//
// The stock firmware wraps nothing, so an adjustment made while idle reaches
// only the live offset and the next PRINT_START replaces it with the stored
// one. Running the firmware's own `save_zoffset` after an idle adjustment
// stores it the way PRINT_END would. Mid-print the firmware's PRINT_END and
// CANCEL_PRINT do that.
//
// The reader requires `power_resume_z`, QIDI's power-loss-recovery variable,
// beside `z_offset`: the read runs by schema on every printer that subscribes
// save_variables, and `z_offset` alone is a name any user macro might store.
std::optional<int> read_qidi(const nlohmann::json& status) {
    const nlohmann::json* variables = nested_object(status, "save_variables", "variables");
    if (!variables || !variables->contains("power_resume_z")) {
        return std::nullopt;
    }
    auto z = variables->find("z_offset");
    if (z == variables->end() || !z->is_number()) {
        return std::nullopt;
    }
    return static_cast<int>(std::lround(z->get<double>() * 1000.0));
}

// `save_zoffset` and `set_zoffset` are ordinary macro names that another
// config could use for something that stores nothing. QIDI ships `z_offset` in
// its default saved_variables.cfg and every PRINT_END writes it, so a complete
// variables dict without the key proves the store is absent.
bool refuted_qidi(const nlohmann::json& status) {
    const nlohmann::json* variables = nested_object(status, "save_variables", "variables");
    if (!variables) {
        return false;
    }
    return variables->find("z_offset") == variables->end();
}

// SAVE_ZMOD_DATA alone is not Z-Mod: a compatibility layer can define it so that
// Z-Mod G-code runs. Z-Mod's SET_GCODE_OFFSET reads _TEST_POINT, and this row
// writes to it.
bool detect_zmod(const PrinterDiscovery& hw) {
    return hw.has_macro("SAVE_ZMOD_DATA") && hw.has_macro("_TEST_POINT");
}

// SET_MOD and its siblings are commands the mod_params plugin registers, not
// gcode macros, so objects/list never names them; the plugin's own status
// object is the signature. Presence comes from objects/list only: Z-Mod's
// Moonraker answers objects/query for mod_params with an empty status.
bool detect_forge_x(const PrinterDiscovery& hw) {
    return hw.has_mod_params();
}

bool detect_helper_script(const PrinterDiscovery& hw) {
    return hw.has_macro("SET_GCODE_OFFSET");
}

bool detect_qidi(const PrinterDiscovery& hw) {
    return hw.has_macro("SAVE_ZOFFSET") && hw.has_macro("SET_ZOFFSET");
}

const std::vector<Provider>& providers() {
    // Row order is match priority: a box exposing two firmwares' signatures
    // resolves to the first hit. Forge-X stays above Helper-Script, because
    // the mod also wraps SET_GCODE_OFFSET.
    static const std::vector<Provider> table = {
        {"ZMOD",
         &detect_zmod,
         {"save_variables"},
         "SAVE_ZMOD_DATA LOAD_ZOFFSET=1",
         "SET_GCODE_VARIABLE MACRO=_TEST_POINT VARIABLE=temp_z_offset VALUE=0",
         &read_zmod,
         &read_enabled_zmod,
         // SAVE_ZMOD_DATA belongs to one firmware and means one thing.
         nullptr,
         // On the Creator 5 head changer Z-Mod's _T_IN sets the picked head's
         // offset absolutely from that head's own stored value, and its
         // SET_GCODE_OFFSET override saves a Z_ADJUST for the mounted head.
         // An absolute Z= is applied and never saved, and the gcode_offsets
         // save-variable is not read back on this machine at all.
         &toolchanger_addon::zmod_c5_present,
         // The override stores every SET_GCODE_OFFSET.
         nullptr,
         std::nullopt},
        {"Forge-X",
         &detect_forge_x,
         {"mod_params"},
         "SET_MOD PARAM=\"load_zoffset\" VALUE=1",
         nullptr,
         &read_forge_x,
         &read_enabled_forge_x,
         // Likewise mod_params: the mod's own plugin registers it, nothing else.
         nullptr,
         nullptr,
         nullptr,
         std::nullopt},
        // Above Helper-Script: a QIDI box that also wraps SET_GCODE_OFFSET
        // still stores the offset QIDI's PRINT_START applies.
        {"QIDI",
         &detect_qidi,
         {"save_variables"},
         nullptr,
         nullptr,
         &read_qidi,
         nullptr,
         &refuted_qidi,
         nullptr,
         "SAVE_ZOFFSET",
         // save_zoffset is guarded by `homing_origin.z < 0.5`.
         500},
        // Keyed on the WRAPPER object. Klipper exposes a builtin command as a
        // printer object ONLY when a [gcode_macro] shadows it (and shadowing a
        // builtin requires rename_existing), so `gcode_macro
        // SET_GCODE_OFFSET` in objects/list is exactly "a renaming wrapper
        // exists" - stock Klipper never lists it. The renamed original the
        // wrapper creates is a bare command, not an object: a real printer's
        // object list carried SET_GCODE_OFFSET and no _SET_GCODE_OFFSET. Must stay below
        // ZMOD, which also wraps the command.
        //
        // That signature proves a wrapper exists, NOT that it persists
        // anything, so this is the one row that carries a refutation - see
        // refuted_helper_script().
        {"Helper-Script",
         &detect_helper_script,
         {"save_variables"},
         nullptr,
         nullptr,
         &read_helper_script,
         // The module's boot delayed_gcode re-applies the stored offset
         // unconditionally; there is no setting to enable and none to read.
         nullptr,
         &refuted_helper_script,
         nullptr,
         nullptr,
         std::nullopt},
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

/// Where the "already sent" record lives. Scoped to the active printer: the
/// setting belongs to that printer's firmware, so a second printer on the same
/// install still gets its own one send. Named here once so the read and the
/// write cannot drift apart.
std::string enable_sent_key(const Config& config) {
    return config.df() + "zoffset_persistence_enable_sent";
}

} // namespace

std::vector<std::string> required_status_objects(const PrinterDiscovery& hw) {
    if (const Provider* p = match(hw)) {
        return p->status_objects;
    }
    return {};
}

std::optional<int> read_persisted_offset_microns(const nlohmann::json& status) {
    // Fast path for the overwhelming majority: the subscription builder only
    // subscribes save_variables / mod_params when a provider matched, so a
    // frame carrying NEITHER object belongs to a printer with no persistence
    // firmware and the per-frame schema probes below are pure waste. (A frame
    // that DOES carry one of them for unrelated reasons simply falls through
    // to the probes and misses — the gate is a skip, never an answer.)
    if (!status.is_object()) {
        return std::nullopt;
    }
    const bool carries_schema_object =
        status.contains("save_variables") || status.contains("mod_params");
    if (!carries_schema_object) {
        return std::nullopt;
    }
    // Read by schema rather than by detected firmware: this runs on the status
    // path, which has no PrinterDiscovery to hand, and the schemas are distinct
    // enough to identify themselves. A printer without the firmware never
    // carries the keys, so it simply never matches.
    for (const auto& p : providers()) {
        if (auto microns = p.read(status)) {
            return microns;
        }
    }
    return std::nullopt;
}

std::string persistence_enable_gcode(const PrinterDiscovery& hw) {
    const Provider* p = match(hw);
    if (p && p->enable_gcode) {
        return p->enable_gcode;
    }
    return {};
}

std::optional<bool> persistence_already_enabled(const PrinterDiscovery& hw,
                                                const nlohmann::json& status) {
    const Provider* p = match(hw);
    if (!p || !p->read_enabled) {
        return std::nullopt;
    }
    return p->read_enabled(status);
}

std::string stale_probe_delta_clear_gcode(const PrinterDiscovery& hw) {
    const Provider* p = match(hw);
    // Where the offset is kept per head the same variable feeds every pickup's
    // absolute offset and the per-head save base, so zeroing it moves the next
    // head instead of clearing a leftover.
    if (p && p->offset_per_head && p->offset_per_head(hw)) {
        return {};
    }
    if (p && p->stale_delta_clear_gcode) {
        return p->stale_delta_clear_gcode;
    }
    return {};
}

std::string idle_store_gcode(const PrinterDiscovery& hw) {
    const Provider* p = match(hw);
    if (p && p->idle_store_gcode) {
        return p->idle_store_gcode;
    }
    return {};
}

std::string calibration_reset_gcode(const PrinterDiscovery& hw) {
    // A row with an idle store is one whose SET_GCODE_OFFSET stores nothing.
    if (idle_store_gcode(hw).empty()) {
        return {};
    }
    return "SET_GCODE_OFFSET Z=0 MOVE=0";
}

std::optional<int> idle_store_limit_microns(const PrinterDiscovery& hw) {
    const Provider* p = match(hw);
    if (p && p->idle_store_gcode) {
        return p->idle_store_limit_microns;
    }
    return std::nullopt;
}

bool firmware_persists_z_offset(const PrinterDiscovery& hw) {
    return match(hw) != nullptr;
}

bool firmware_applies_z_offset_per_head(const PrinterDiscovery& hw) {
    const Provider* p = match(hw);
    return p && p->offset_per_head && p->offset_per_head(hw);
}

bool status_refutes_persistence(const PrinterDiscovery& hw, const nlohmann::json& status) {
    const Provider* p = match(hw);
    // No provider: nothing latched, nothing to refute. A provider whose detect
    // macro is unambiguous carries no refutation and can never be talked out of
    // the match by a status frame.
    if (!p || !p->refuted_by) {
        return false;
    }
    return p->refuted_by(status);
}

bool claim_persistence_enable(Config* config, const PrinterDiscovery& hw,
                              const nlohmann::json* status, bool print_active) {
    if (!config) {
        return false;
    }
    const std::string key = enable_sent_key(*config);
    const std::optional<bool> already_enabled =
        status ? persistence_already_enabled(hw, *status) : std::nullopt;
    if (!should_enable_persistence(!persistence_enable_gcode(hw).empty(), print_active,
                                   config->get<bool>(key, false), already_enabled)) {
        // Nothing recorded on a no: a print in progress or an already-enabled
        // firmware must leave the one shot unspent for a later discovery.
        return false;
    }
    config->set<bool>(key, true);
    // set() writes the in-memory document only. Without the save the record is
    // gone at the next launch and the command is re-sent for the life of the
    // install.
    config->save();
    return true;
}

void release_persistence_enable(Config* config) {
    if (!config) {
        return;
    }
    const std::string key = enable_sent_key(*config);
    if (!config->get<bool>(key, false)) {
        return; // never claimed, or already given back
    }
    config->set<bool>(key, false);
    config->save();
    spdlog::info("[ZOffset] Persistence enable did not land; the one shot is available again");
}

std::string persistence_provider_name(const PrinterDiscovery& hw) {
    const Provider* p = match(hw);
    return p ? p->name : std::string{};
}

} // namespace helix::zoffset
