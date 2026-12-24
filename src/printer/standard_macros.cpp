// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "standard_macros.h"

#include "config.h"
#include "core/static_subject_registry.h"
#include "core/text_io.h"
#include "core/update_queue.h"
#include "i_moonraker_api.h"
#include "lvgl.h"
#include "macro_patterns.h"
#include "printer_detector.h"
#include "printer_discovery.h"
#include "state/subject_macros.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <cstring>
#include <string_view>

using namespace helix;

const char* StandardMacroInfo::translated_name() const {
    return lv_tr(display_name.c_str());
}

// Slot Definition Data

namespace {

/**
 * @brief Detection patterns for each slot
 *
 * Patterns are matched case-insensitively against available macros.
 * First match wins, so order patterns by specificity.
 */
struct SlotPatterns {
    StandardMacroSlot slot;
    std::vector<std::string> patterns;
};

// clang-format off
const std::vector<SlotPatterns> kDetectionPatterns = {
    // M604 ranks last: it is QIDI's stock load, the macro their own screen
    // drives, and it means nothing in Marlin (which has no M604 at all). A
    // printer that defines a conventionally-named load macro keeps it — this
    // only reaches printers where nothing else matched, which on stock Q2
    // firmware is every one of them: it ships no LOAD_FILAMENT, LOAD_MATERIAL
    // or M701 for the earlier patterns to find (#1030).
    {StandardMacroSlot::LoadFilament,   {"LOAD_FILAMENT", "LOAD_MATERIAL", "M701", "M604"}},
    // HELIX_UNLOAD_FILAMENT (from our macro pack) deliberately outranks
    // Creality's QUIT_MATERIAL — that stock macro purges filament forward and
    // retracts only part of it (a melt-zone clearer for manually-cut
    // filament), not a true unload. A printer's own native unload macros and
    // the MMU M702 keep priority over the override.
    //
    // M603 is M604's counterpart and ranks last for the same reason. Marlin's
    // M603 configures a filament change rather than running one, so the tail
    // position also keeps that reading from ever winning a slot.
    {StandardMacroSlot::UnloadFilament, {"UNLOAD_FILAMENT", "UNLOAD_MATERIAL", "M702", "HELIX_UNLOAD_FILAMENT", "QUIT_MATERIAL", "M603"}},
    // Purge, HeatSoak, CleanNozzle and ParkToolhead share their names with
    // PrinterDiscovery's capability scan; see include/macro_patterns.h.
    {StandardMacroSlot::Purge,          helix::macro_patterns::purge()},
    {StandardMacroSlot::Pause,          {"PAUSE", "M601"}},
    {StandardMacroSlot::Resume,         {"RESUME", "M602"}},
    {StandardMacroSlot::Cancel,         {"CANCEL_PRINT"}},
    {StandardMacroSlot::BedMesh,        {"BED_MESH_CALIBRATE", "G29"}},
    {StandardMacroSlot::BedLevel,       {"QUAD_GANTRY_LEVEL", "QGL", "Z_TILT_ADJUST"}},
    // The bare command ranks FIRST on purpose. ZMOD's BED_LEVEL_SCREWS_TUNE does
    // more (homes, heats 130/80, waits, tares, then calls SCREWS_TILT_CALCULATE),
    // but auto-selecting it would silently turn a ~90s operation into a
    // multi-minute heat cycle for every existing ZMOD user. Probe preparation
    // supplies the tare already (see include/probe_preparation.h), so the wrapper
    // is an opt-in the user picks in Settings rather than a detection default.
    {StandardMacroSlot::ScrewsTilt,     {"SCREWS_TILT_CALCULATE", "BED_LEVEL_SCREWS_TUNE"}},
    {StandardMacroSlot::CleanNozzle,    helix::macro_patterns::clean_nozzle()},
    {StandardMacroSlot::HeatSoak,       helix::macro_patterns::heat_soak()},
    {StandardMacroSlot::ParkToolhead,   helix::macro_patterns::park_toolhead()},
};
// clang-format on

/**
 * @brief HELIX fallback macros for each slot
 *
 * These are installed by HelixScreen's macro installer.
 * Empty string means no fallback is available.
 */
// clang-format off
const std::map<StandardMacroSlot, std::string> kFallbackMacros = {
    {StandardMacroSlot::LoadFilament,   ""},
    {StandardMacroSlot::UnloadFilament, "HELIX_UNLOAD_FILAMENT"},
    {StandardMacroSlot::Purge,          ""},
    {StandardMacroSlot::Pause,          ""},
    {StandardMacroSlot::Resume,         ""},
    {StandardMacroSlot::Cancel,         ""},
    {StandardMacroSlot::BedMesh,        "HELIX_BED_MESH_IF_NEEDED"},
    {StandardMacroSlot::BedLevel,       ""},
    {StandardMacroSlot::ScrewsTilt,     ""},
    {StandardMacroSlot::CleanNozzle,    "HELIX_CLEAN_NOZZLE"},
    {StandardMacroSlot::HeatSoak,       ""},
    {StandardMacroSlot::ParkToolhead,   "HELIX_PARK_TOOLHEAD"},
    {StandardMacroSlot::NozzleOffsetCal, ""},
};
// clang-format on

struct SlotMeta {
    std::string name;         ///< Config key: "load_filament"
    std::string display_name; ///< UI label: "Load Filament"
};

// clang-format off
const std::map<StandardMacroSlot, SlotMeta> kSlotMetadata = {
    {StandardMacroSlot::LoadFilament,   {"load_filament",   "Load Filament"}},
    {StandardMacroSlot::UnloadFilament, {"unload_filament", "Unload Filament"}},
    {StandardMacroSlot::Purge,          {"purge",           "Purge"}},
    {StandardMacroSlot::Pause,          {"pause",           "Pause Print"}},
    {StandardMacroSlot::Resume,         {"resume",          "Resume Print"}},
    {StandardMacroSlot::Cancel,         {"cancel",          "Cancel Print"}},
    {StandardMacroSlot::BedMesh,        {"bed_mesh",        "Bed Mesh"}},
    {StandardMacroSlot::BedLevel,       {"bed_level",       "Bed Level"}},
    {StandardMacroSlot::ScrewsTilt,     {"screws_tilt",     "Bed Screw Adjustment"}},
    {StandardMacroSlot::CleanNozzle,    {"clean_nozzle",    "Clean Nozzle"}},
    {StandardMacroSlot::HeatSoak,       {"heat_soak",       "Heat Soak"}},
    {StandardMacroSlot::ParkToolhead,   {"park_toolhead",   "Park Toolhead"}},
    {StandardMacroSlot::NozzleOffsetCal, {"nozzle_offset_cal", "Nozzle Offset Calibration"}},
};
// clang-format on

} // namespace

// StandardMacros Implementation

StandardMacros& StandardMacros::instance() {
    static StandardMacros instance;
    return instance;
}

StandardMacros::StandardMacros() {
    init_slot_definitions();
}

namespace {

/// A sequence the printer database ships, and whether it prepares the machine itself.
struct ShippedSequence {
    std::string script;
    bool self_prepares = false;
};

/// The sequence the printer database ships for @p slot on @p printer, or an empty one.
///
/// One row per slot a printer may override. Adding a row is the entire cost of
/// letting printers ship their own sequence for that operation: the priority
/// rule, the Settings UI and every dispatch site already handle the tier.
ShippedSequence shipped_sequence_for(const std::string& printer, StandardMacroSlot slot) {
    if (printer.empty()) {
        return {};
    }
    switch (slot) {
    case StandardMacroSlot::BedMesh:
        return {PrinterDetector::get_bed_mesh_calibrate_gcode(printer),
                PrinterDetector::get_bed_mesh_self_prepares(printer)};
    case StandardMacroSlot::ScrewsTilt:
        return {PrinterDetector::get_screws_tilt_gcode(printer),
                PrinterDetector::get_screws_tilt_self_prepares(printer)};
    default:
        return {};
    }
}

constexpr std::string_view kScrewsTiltBuiltin = "{screws_tilt_builtin}";

/// Replace every @p placeholder in @p script with @p value. Inserted text is never
/// rescanned, so a value that spells a placeholder is kept verbatim.
void substitute(std::string& script, std::string_view placeholder, const std::string& value) {
    for (size_t pos = script.find(placeholder); pos != std::string::npos;
         pos = script.find(placeholder, pos + value.size())) {
        script.replace(pos, placeholder.size(), value);
    }
}

} // namespace

namespace helix {

ResolvedMacroScript resolve_macro_script(const StandardMacroInfo& info,
                                         const helix::MacroScriptValues& values,
                                         bool accept_fallback) {
    ResolvedMacroScript out;
    const MacroSource source = info.get_source();
    if (!accept_fallback && source == MacroSource::FALLBACK) {
        return out;
    }
    if (source == MacroSource::SHIPPED && values.screws_tilt_builtin.empty() &&
        info.shipped_macro.find(kScrewsTiltBuiltin) != std::string::npos) {
        // The sequence bypasses a wrapper this printer does not have, so the
        // command it would wrap is the stock one: the next tier decides.
        StandardMacroInfo without_shipped = info;
        without_shipped.shipped_macro.clear();
        return resolve_macro_script(without_shipped, values, accept_fallback);
    }
    out.script = info.get_macro();
    out.shipped = source == MacroSource::SHIPPED;
    out.self_prepares = out.shipped && info.shipped_self_prepares;

    out.takes_profile_arg = out.script.find("{profile_arg}") != std::string::npos;

    // The temperature first: a profile name is free text and may spell a placeholder.
    substitute(out.script, "{bed_temp}", std::to_string(values.bed_temp_c));
    substitute(out.script, kScrewsTiltBuiltin, values.screws_tilt_builtin);
    substitute(out.script, "{profile_arg}", values.profile_arg);
    return out;
}

} // namespace helix

void StandardMacros::init_slot_definitions() {
    slots_.clear();
    slots_.reserve(static_cast<size_t>(StandardMacroSlot::COUNT));

    for (int i = 0; i < static_cast<int>(StandardMacroSlot::COUNT); ++i) {
        auto slot = static_cast<StandardMacroSlot>(i);
        StandardMacroInfo info;
        info.slot = slot;

        auto meta_it = kSlotMetadata.find(slot);
        if (meta_it != kSlotMetadata.end()) {
            info.slot_name = meta_it->second.name;
            info.display_name = meta_it->second.display_name;
        }

        auto fallback_it = kFallbackMacros.find(slot);
        if (fallback_it != kFallbackMacros.end()) {
            info.fallback_macro = fallback_it->second;
        }

        slots_.push_back(std::move(info));
    }
}

void StandardMacros::init_subjects(bool register_xml) {
    if (subjects_initialized_) {
        spdlog::debug("[StandardMacros] Subjects already initialized, skipping");
        return;
    }

    INIT_SUBJECT_INT(macros_version, 0, subjects_, register_xml);

    subjects_initialized_ = true;

    // Self-register cleanup — ensures deinit runs before lv_deinit()
    StaticSubjectRegistry::instance().register_deinit(
        "StandardMacros", []() { StandardMacros::instance().deinit_subjects(); });

    spdlog::trace("[StandardMacros] Subjects initialized (register_xml={})", register_xml);
}

void StandardMacros::deinit_subjects() {
    if (!subjects_initialized_) {
        return;
    }

    subjects_.deinit_all();
    subjects_initialized_ = false;

    spdlog::trace("[StandardMacros] Subjects deinitialized");
}

void StandardMacros::bump_version() {
    if (!subjects_initialized_) {
        return;
    }
    // init() runs inside a queue_update() drain on the main thread (see
    // PrinterDiscovery), so setting the subject here is main-thread safe.
    lv_subject_set_int(&macros_version_, lv_subject_get_int(&macros_version_) + 1);
}

void StandardMacros::reset() {
    spdlog::debug("[StandardMacros] Resetting");
    for (auto& slot : slots_) {
        slot.detected_macro.clear();
        // Don't clear configured_macro - that's user config
        // Don't clear fallback_macro - that's static
        // Don't clear missing_macro - it still holds user config the last
        // connected printer could not resolve; the next init() re-decides.
    }
    initialized_ = false;
    bump_version();
}

const StandardMacroInfo& StandardMacros::get(StandardMacroSlot slot) const {
    auto index = static_cast<size_t>(slot);
    if (index >= slots_.size()) {
        spdlog::error("[StandardMacros] Invalid slot index: {}", index);
        static StandardMacroInfo empty_info;
        return empty_info;
    }
    return slots_[index];
}

bool StandardMacros::has_configured_macro(StandardMacroSlot slot,
                                          const helix::PrinterDiscovery& hardware) const {
    const auto& info = get(slot);
    return !info.configured_macro.empty() && hardware.has_macro(info.configured_macro);
}

bool StandardMacros::is_print_control_macro(const std::string& macro_name) const {
    const std::string name = helix::text_io::to_upper(macro_name);
    if (name.empty()) {
        return false;
    }
    if (name == "CANCEL_PRINT" || name == "PAUSE" || name == "RESUME") {
        return true;
    }
    for (const StandardMacroSlot slot :
         {StandardMacroSlot::Cancel, StandardMacroSlot::Pause, StandardMacroSlot::Resume}) {
        if (helix::text_io::to_upper(get(slot).get_macro()) == name) {
            return true;
        }
    }
    return false;
}

std::optional<StandardMacroSlot> StandardMacros::slot_from_name(const std::string& name) {
    for (const auto& [slot, meta] : kSlotMetadata) {
        if (meta.name == name) {
            return slot;
        }
    }
    return std::nullopt;
}

std::string StandardMacros::slot_to_name(StandardMacroSlot slot) {
    auto it = kSlotMetadata.find(slot);
    if (it != kSlotMetadata.end()) {
        return it->second.name;
    }
    return "";
}

void StandardMacros::set_macro(StandardMacroSlot slot, const std::string& macro) {
    auto index = static_cast<size_t>(slot);
    if (index >= slots_.size()) {
        spdlog::error("[StandardMacros] set_macro: invalid slot index {}", index);
        return;
    }

    auto& info = slots_[index];
    info.configured_macro = macro;
    // Settings > Macro Buttons offers only names read off this printer
    // (api->hardware().macros()), so a fresh pick resolves by construction. The
    // next init() re-validates it against whatever the printer reports then.
    info.missing_macro.clear();

    spdlog::info("[StandardMacros] Set {} = '{}'", info.slot_name, macro);
    save_to_config();
    bump_version();
}

void StandardMacros::load_from_config() {
    auto* config = Config::get_instance();

    for (auto& slot : slots_) {
        std::string path = "/standard_macros/" + slot.slot_name;
        slot.configured_macro = config->get<std::string>(path, "");
        // The stored name is a candidate again until validate_configured() has
        // checked it against the printer that is connected now.
        slot.missing_macro.clear();
        if (!slot.configured_macro.empty()) {
            spdlog::debug("[StandardMacros] Loaded config: {} = {}", slot.slot_name,
                          slot.configured_macro);
        }
    }
}

void StandardMacros::save_to_config() {
    auto* config = Config::get_instance();

    for (const auto& slot : slots_) {
        std::string path = "/standard_macros/" + slot.slot_name;
        // Persist what the user asked for, not what resolved: init() demotes a
        // configured macro the printer lacks into missing_macro, and this writes
        // every slot, so using configured_macro alone would silently delete the
        // other slots' settings the first time any one of them is changed.
        config->set<std::string>(path, slot.requested_macro());
    }

    if (!config->save()) {
        spdlog::error("[StandardMacros] Failed to save config");
    }
}

bool StandardMacros::execute(StandardMacroSlot slot, IMoonrakerAPI* api, SuccessCallback on_success,
                             ErrorCallback on_error, uint32_t timeout_ms,
                             bool suppress_auto_toast) {
    return execute(slot, api, {}, std::move(on_success), std::move(on_error), timeout_ms,
                   suppress_auto_toast);
}

bool StandardMacros::execute(StandardMacroSlot slot, IMoonrakerAPI* api,
                             const std::map<std::string, std::string>& params,
                             SuccessCallback on_success, ErrorCallback on_error,
                             uint32_t timeout_ms, bool suppress_auto_toast) {
    const auto& info = get(slot);

    if (info.is_empty()) {
        spdlog::debug("[StandardMacros] Slot {} is empty, cannot execute", info.slot_name);
        return false;
    }

    std::string macro_name = info.get_macro();
    if (!api) {
        spdlog::error("[StandardMacros] Cannot execute {}: API is null", macro_name);
        return false;
    }

    // A shipped tier is a sequence, not a macro name: it is resolved and sent
    // whole, and a caller's params have nowhere to go in it.
    bool send_as_script = false;
    if (info.get_source() == MacroSource::SHIPPED) {
        helix::MacroScriptValues values;
        values.screws_tilt_builtin = api->hardware().screws_tilt_builtin();
        const helix::ResolvedMacroScript resolved = helix::resolve_macro_script(info, values);
        if (resolved.script.empty()) {
            spdlog::debug("[StandardMacros] Slot {} resolves to nothing here", info.slot_name);
            return false;
        }
        macro_name = resolved.script;
        send_as_script = resolved.shipped;
    }

    spdlog::info("[StandardMacros] Executing {} via {}", info.slot_name, macro_name);
    // Callers toast, which is main-thread only, while the printer's answer
    // arrives on the WebSocket thread. A null callback stays
    // null: whether one exists is what tells the API who reports the error.
    if (on_success) {
        on_success = [cb = std::move(on_success)]() {
            helix::ui::run_on_main("StandardMacros::on_success", cb);
        };
    }
    if (on_error) {
        on_error = [cb = std::move(on_error)](const MoonrakerError& err) {
            helix::ui::run_on_main("StandardMacros::on_error", [cb, err]() { cb(err); });
        };
    }
    // suppress_auto_toast is CallerIntent::silent — see rpc_error_policy.h.
    if (send_as_script) {
        api->execute_gcode(macro_name, std::move(on_success), std::move(on_error),
                           timeout_ms > 0 ? timeout_ms : helix::IMoonrakerAPI::kMacroTimeoutMs,
                           /*silent=*/suppress_auto_toast);
        return true;
    }
    api->advanced().execute_macro(macro_name, params, std::move(on_success), std::move(on_error),
                                  timeout_ms, suppress_auto_toast);
    return true;
}

void StandardMacros::init(const helix::PrinterDiscovery& hardware,
                          const std::string& printer_type) {
    spdlog::debug("[StandardMacros] Initializing with hardware discovery");

    // Reset detected macros and restore fallbacks from static table
    for (auto& slot : slots_) {
        slot.detected_macro.clear();
        ShippedSequence shipped = shipped_sequence_for(printer_type, slot.slot);
        slot.shipped_macro = std::move(shipped.script);
        slot.shipped_self_prepares = shipped.self_prepares;

        // Restore fallback from static definition
        auto fallback_it = kFallbackMacros.find(slot.slot);
        if (fallback_it != kFallbackMacros.end()) {
            slot.fallback_macro = fallback_it->second;
        }
    }

    load_from_config();

    // A configured name is only usable if this printer defines it
    validate_configured(hardware);

    // Run auto-detection
    auto_detect(hardware);

    learn_clean_nozzle(hardware);

    // A command a Klipper extra registers is the printer's own as much as a macro
    // is, so it ranks with detection, ahead of the HELIX fallback.
    if (auto& clean = slots_[static_cast<size_t>(StandardMacroSlot::CleanNozzle)];
        clean.detected_macro.empty()) {
        clean.detected_macro = clean_nozzle_.command;
    }

    // Check which fallbacks are actually available on this printer
    for (auto& slot : slots_) {
        if (!slot.fallback_macro.empty()) {
            if (!hardware.has_helix_macro(slot.fallback_macro)) {
                spdlog::trace("[StandardMacros] Fallback {} not installed for {}",
                              slot.fallback_macro, slot.slot_name);
                slot.fallback_macro.clear();
            }
        }
        // Without a brush the macro only retracts, which is not a clean.
        if (slot.slot == StandardMacroSlot::CleanNozzle && !clean_nozzle_.fallback_cleans) {
            slot.fallback_macro.clear();
        }
    }

    initialized_ = true;

    int configured = 0, shipped = 0, detected = 0, fallback = 0, empty = 0;
    for (const auto& slot : slots_) {
        switch (slot.get_source()) {
        case MacroSource::CONFIGURED:
            configured++;
            break;
        case MacroSource::SHIPPED:
            shipped++;
            break;
        case MacroSource::DETECTED:
            detected++;
            break;
        case MacroSource::FALLBACK:
            fallback++;
            break;
        case MacroSource::NONE:
            empty++;
            break;
        }
    }
    spdlog::debug(
        "[StandardMacros] Initialized: {} configured, {} shipped, {} detected, {} fallback, {} "
        "empty",
        configured, shipped, detected, fallback, empty);

    bump_version();
}

void StandardMacros::learn_clean_nozzle(const helix::PrinterDiscovery& hardware) {
    auto* config = Config::get_instance();
    const std::string printer =
        config->df() + config->get<std::string>(config->df() + "moonraker_host", "");
    if (clean_nozzle_.printer != printer) {
        clean_nozzle_ = {printer, {}, false};
    }
    if (const auto& command = hardware.nozzle_clean_command()) {
        clean_nozzle_.command = *command;
    }
    if (const auto cleans = hardware.helix_clean_nozzle_cleans()) {
        clean_nozzle_.fallback_cleans = *cleans;
    }
}

void StandardMacros::validate_configured(const helix::PrinterDiscovery& hardware) {
    // Printer presets seed the configured macros from a template machine, so a
    // Voron set up from the FlashForge AD5M preset carries CLEAR_NOZZLE,
    // AUTO_FULL_BED_LEVEL, LOAD_FILAMENT and UNLOAD_FILAMENT — none of which its
    // Klipper defines. Taken at face value those names outrank auto-detection,
    // the HELIX fallbacks and (for load/unload) the whole dispatch ladder, so
    // the buttons rendered as working and the only feedback on a tap was an
    // "Unknown command" rejection from the printer.
    //
    // Mirrors the fallback check further down init(): the printer's own macro
    // list is the authority for every source, not just the HELIX_* ones.
    for (auto& slot : slots_) {
        if (slot.configured_macro.empty()) {
            continue;
        }
        if (hardware.has_macro(slot.configured_macro)) {
            continue;
        }

        spdlog::warn("[StandardMacros] Configured {} macro '{}' is not defined on this printer — "
                     "treating the slot as unassigned",
                     slot.slot_name, slot.configured_macro);
        slot.missing_macro = slot.configured_macro;
        slot.configured_macro.clear();
    }
}

void StandardMacros::auto_detect(const helix::PrinterDiscovery& hardware) {
    spdlog::debug("[StandardMacros] Running auto-detection on {} macros", hardware.macro_count());

    for (const auto& pattern_def : kDetectionPatterns) {
        auto detected = try_detect(hardware, pattern_def.slot, pattern_def.patterns);
        if (!detected.empty()) {
            auto index = static_cast<size_t>(pattern_def.slot);
            if (index < slots_.size()) {
                slots_[index].detected_macro = detected;
                spdlog::trace("[StandardMacros] Detected {} -> {}", slots_[index].slot_name,
                              detected);
            }
        }
    }
}

std::string StandardMacros::try_detect(const helix::PrinterDiscovery& hardware,
                                       [[maybe_unused]] StandardMacroSlot slot,
                                       const std::vector<std::string>& patterns) {
    const auto& macros = hardware.macros();

    for (const auto& pattern : patterns) {
        std::string upper_pattern = helix::text_io::to_upper(pattern);
        if (macros.find(upper_pattern) != macros.end()) {
            // Return the pattern as-is (Klipper macros are case-insensitive)
            return pattern;
        }
    }

    return "";
}
