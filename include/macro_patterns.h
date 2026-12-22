// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

/**
 * @file macro_patterns.h
 * @brief Canonical macro-name tables shared by every consumer of a capability
 *
 * A capability that is recognised by macro name has exactly ONE list of names,
 * and it lives here. Both the discovery-time scan (PrinterDiscovery, which walks
 * the printer's object list once) and the slot resolver (StandardMacros, which
 * picks a macro per semantic slot) read the same table, so the two cannot
 * disagree about what counts as, say, a nozzle-clean macro.
 *
 * Names are stored UPPERCASE. Klipper macro names are case-insensitive and both
 * consumers upper-case before comparing, so the table needs no case variants.
 *
 * Order is priority order: StandardMacros::try_detect() takes the first entry
 * the printer defines, so the most specific/most conventional name comes first.
 */

#include <string>
#include <vector>

namespace helix::macro_patterns {

/**
 * @brief Macro names that mean "clean/wipe the nozzle"
 *
 * Read by PrinterDiscovery's macro scan (which caches nozzle_clean_macro_, the
 * backing store for has_nozzle_clean_macro()) and by StandardMacros' CleanNozzle
 * slot detection. A name known to only one of them would let a printer drive
 * the Controls-panel button while the capability chip stays hidden.
 */
inline const std::vector<std::string>& clean_nozzle() {
    static const std::vector<std::string> kPatterns = {"CLEAN_NOZZLE", "NOZZLE_WIPE",
                                                       "WIPE_NOZZLE",  "CLEAR_NOZZLE",
                                                       "PURGE_NOZZLE", "NOZZLE_CLEAN"};
    return kPatterns;
}

/**
 * @brief Commands a Klipper extra registers that clean the nozzle on hardware the
 *        firmware knows (a silicone pad or scraper)
 *
 * An extra's command has no gcode_macro object, so only printer.gcode.help can say
 * the printer has one. Read by PrinterDiscovery::parse_gcode_help().
 */
inline const std::vector<std::string>& clean_nozzle_commands() {
    static const std::vector<std::string> kCommands = {"NOZZLE_CLEAN", "BOX_NOZZLE_CLEAN"};
    return kCommands;
}

/**
 * @brief Macro names that mean "purge or prime the nozzle"
 *
 * Read by PrinterDiscovery's macro scan (purge_line_macro_, the backing store
 * for has_purge_line_macro()) and by StandardMacros' Purge slot detection.
 * Bed purge lines (PURGE_LINE, PRIME_LINE, LINE_PURGE, and INTRO_LINE on
 * Prusa-style configs) and in-place purges (PURGE, PURGE_FILAMENT) both answer
 * "this printer can purge on command". INTRO_LINE ranks last so a printer that
 * also defines a conventional name keeps it.
 */
inline const std::vector<std::string>& purge() {
    static const std::vector<std::string> kPatterns = {
        "PURGE", "PURGE_LINE", "PRIME_LINE", "PURGE_FILAMENT", "LINE_PURGE", "INTRO_LINE"};
    return kPatterns;
}

/**
 * @brief Macro names that mean "heat soak the chamber or bed"
 *
 * Read by PrinterDiscovery's macro scan (heat_soak_macro_, which backs the
 * heat-soak capability and pre-print option) and by StandardMacros' HeatSoak
 * slot detection. BED_SOAK ranks last: a bed-only soak is the weaker reading
 * of the slot, taken only when nothing chamber-wide is defined.
 */
inline const std::vector<std::string>& heat_soak() {
    static const std::vector<std::string> kPatterns = {"HEAT_SOAK", "CHAMBER_SOAK", "SOAK",
                                                       "BED_SOAK"};
    return kPatterns;
}

/**
 * @brief Macro names that mean "park the toolhead"
 *
 * Read by StandardMacros' ParkToolhead slot detection. Matching is exact-name
 * everywhere this table is consumed, so an underscore-prefixed form such as
 * _PARK never matches: the leading underscore is the config author marking a
 * macro internal, and invoking one is machine motion nobody sanctioned.
 */
inline const std::vector<std::string>& park_toolhead() {
    static const std::vector<std::string> kPatterns = {"PARK", "PARK_TOOLHEAD", "TOOLHEAD_PARK"};
    return kPatterns;
}

/**
 * @brief The macro that wraps a multi-head filament feed
 *
 * Named in four places: the discovery scan that sets the capability flag, the
 * subscription that requests the macro object, the reconcile that reads its
 * `doing` interlock from that object, and the backend that resolves the
 * config-case object key. A drift between any two makes the interlock lookup
 * miss a key nothing requested, and the cleanup silently does nothing.
 */
inline constexpr const char* AUTO_FEEDING_BATCH = "AUTO_FEEDING_BATCH";

} // namespace helix::macro_patterns
