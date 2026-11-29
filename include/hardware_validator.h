// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file hardware_validator.h
 * @brief Hardware validation layer for detecting config/discovery mismatches
 *
 * Settles each discovery into the per-printer hardware inventory
 * (hardware_inventory.h) and reports what it finds there: core hardware missing,
 * hardware in use or accepted that is not found, and hardware never seen before.
 *
 * @pattern Validation layer with persistence
 * @threading Main thread only (called from discovery callback)
 */

#pragma once

#include "hardware_inventory.h"
#include "hardware_role_registry.h" // helix::SeenHardware
#include "json_fwd.h"

#include <optional>
#include <string>
#include <vector>

// Forward declarations
namespace helix {
class Config;
}

namespace helix {
class PrinterDiscovery;
}

/**
 * @brief Severity level for hardware validation issues
 */
enum class HardwareIssueSeverity {
    INFO,    ///< New hardware discovered (suggestion to add)
    WARNING, ///< Configured hardware missing (may be intentional)
    CRITICAL ///< Core hardware missing (extruder, heater_bed)
};

/**
 * @brief Which badge summarizes a validation result in the health headline
 *
 * Coarser than HardwareIssueSeverity. Newly discovered hardware is INFO on its
 * own row but still asks the user for attention in the headline, so INFO and
 * WARNING share one level here.
 */
enum class HardwareStatusLevel {
    OK = 0,        ///< Nothing to report
    ATTENTION = 1, ///< Hardware is missing, newly discovered, or changed
    CRITICAL = 2   ///< Core hardware missing
};

/**
 * @brief Type of hardware component
 */
enum class HardwareType {
    HEATER,          ///< Heaters (extruder, heater_bed, heater_generic)
    SENSOR,          ///< Temperature sensors (temperature_sensor, temperature_fan)
    FAN,             ///< Fans (fan, heater_fan, controller_fan, fan_generic)
    LED,             ///< LEDs (neopixel, led, dotstar)
    FILAMENT_SENSOR, ///< Filament sensors (switch, motion)
    OTHER            ///< Uncategorized
};

/**
 * @brief Convert hardware type to display string
 */
inline const char* hardware_type_to_string(HardwareType type) {
    switch (type) {
    case HardwareType::HEATER:
        return "heater";
    case HardwareType::SENSOR:
        return "sensor";
    case HardwareType::FAN:
        return "fan";
    case HardwareType::LED:
        return "led";
    case HardwareType::FILAMENT_SENSOR:
        return "filament_sensor";
    default:
        return "hardware";
    }
}

/**
 * @brief Individual hardware validation issue
 */
struct HardwareIssue {
    std::string hardware_name; ///< Full Klipper name (e.g., "heater_bed", "neopixel chamber_light")
    HardwareType hardware_type;     ///< Category of hardware
    HardwareIssueSeverity severity; ///< Issue severity level
    std::string message;            ///< Translation key describing the issue
    helix::inventory::Kind kind = helix::inventory::Kind::Heater; ///< The inventory row kind

    // The parentheses stop the ESP32 spdlog shim's critical() macro expanding this declarator.
    static HardwareIssue(critical)(const std::string& name, HardwareType type,
                                   const std::string& msg) {
        return {name, type, HardwareIssueSeverity::CRITICAL, msg};
    }

    static HardwareIssue warning(const std::string& name, HardwareType type,
                                 const std::string& msg) {
        return {name, type, HardwareIssueSeverity::WARNING, msg};
    }

    // The parentheses stop the ESP32 spdlog shim's info() macro expanding this declarator.
    static HardwareIssue(info)(const std::string& name, HardwareType type, const std::string& msg) {
        return {name, type, HardwareIssueSeverity::INFO, msg};
    }
};

/**
 * @brief Result of hardware validation with categorized issues
 */
struct HardwareValidationResult {
    /// Critical: Missing core hardware (extruder)
    std::vector<HardwareIssue> critical_missing;

    /// Not found: in use, Acknowledged or Not a tool, and absent
    std::vector<HardwareIssue> expected_missing;

    /// New: discovered, not in use, and not yet answered
    std::vector<HardwareIssue> newly_discovered;

    /// Every inventory row, present or not, for the All hardware list
    std::vector<helix::inventory::Item> items;

    /// Recorded New by this discovery: the one notice they earn
    size_t fresh_new_count = 0;

    /// Not found and not yet warned about this boot
    size_t fresh_missing_count = 0;

    [[nodiscard]] bool has_issues() const {
        return !critical_missing.empty() || !expected_missing.empty() || !newly_discovered.empty();
    }

    [[nodiscard]] bool has_critical() const {
        return !critical_missing.empty();
    }

    [[nodiscard]] size_t total_issue_count() const {
        return critical_missing.size() + expected_missing.size() + newly_discovered.size();
    }

    [[nodiscard]] HardwareIssueSeverity max_severity() const {
        if (!critical_missing.empty()) {
            return HardwareIssueSeverity::CRITICAL;
        }
        if (!expected_missing.empty()) {
            return HardwareIssueSeverity::WARNING;
        }
        return HardwareIssueSeverity::INFO;
    }

    /**
     * @brief Get the headline badge level for this result
     *
     * Only critical issues earn the critical badge; every other kind of issue
     * shares the attention badge.
     */
    [[nodiscard]] HardwareStatusLevel headline_level() const {
        if (!has_issues()) {
            return HardwareStatusLevel::OK;
        }
        if (has_critical()) {
            return HardwareStatusLevel::CRITICAL;
        }
        return HardwareStatusLevel::ATTENTION;
    }
};

/**
 * @brief Hardware validation layer for HelixScreen
 *
 * Runs once per completed discovery (discovery_steps.cpp#validate_hardware_step):
 * validate() records the discovery into the inventory and classifies it, then
 * notify_user() raises at most one notice for what is new and one per boot for what
 * is not found.
 */
class HardwareValidator {
  public:
    HardwareValidator() = default;

    /**
     * @brief Record @p hardware into the active printer's inventory and classify it
     *
     * First settles every role naming hardware the inventory has never seen
     * (settle_unreported_roles()), so a preset's stock name for hardware this
     * printer lacks is not reported missing.
     * Saves the config when the discovery changed the inventory. The per-boot
     * missing-notice gate (inventory::MissingNoticeGate) is consulted here, so a
     * second call in the same boot reports no fresh missing hardware.
     */
    HardwareValidationResult validate(helix::Config* config,
                                      const helix::PrinterDiscovery& hardware);

    /**
     * @brief Show the notice this result earns, if any
     *
     * Critical hardware missing is an error notice; otherwise hardware not found
     * this boot is one warning, and hardware new to the inventory is one
     * "N new items found". Every notice's View opens Hardware Health.
     */
    void notify_user(const HardwareValidationResult& result);

    /**
     * @brief Set @p hardware_name's state in the active printer's inventory and save
     */
    static void set_inventory_state(helix::Config* config, const std::string& hardware_name,
                                    helix::inventory::Stored state);

    /**
     * @brief Whether @p hardware_name is Ignored on the active printer
     */
    static bool is_hardware_ignored(helix::Config* config, const std::string& hardware_name);

    /**
     * @brief Every fan and heater this printer's inventory has an entry for
     */
    static helix::SeenHardware load_seen_hardware(helix::Config* config);

    /**
     * @brief Accept everything currently discovered on the active printer
     *
     * Each present object with a row and no entry, or one still New, is recorded
     * Acknowledged (Seen when in use), so the first discovery after a setup that
     * could not reach Klipper (#1160), or that just ran, reports nothing as new.
     * Saves once, only if something changed.
     *
     * @return Number of entries added or changed
     */
    static size_t acknowledge_discovered_hardware(helix::Config* config,
                                                  const helix::PrinterDiscovery& hardware);

  private:
    /// Skipped entirely for `kinematics: none`. An Ignored extruder is not reported.
    void validate_critical_hardware(helix::Config* config, const helix::PrinterDiscovery& hardware,
                                    HardwareValidationResult& result);

    /// Log the Ignored hardware at INFO, so a debug bundle shows what is silenced.
    static void log_ignored_hardware(const helix::inventory::Inventory& inv);
};
