// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "wizard_step.h" // helix::wizard::StepId

#include <string>
#include <vector>

namespace helix {

class Config;
class PrinterDiscovery;

enum class HardwareRoleId {
    HotendHeater,
    BedHeater,
    PartFan,
    HotendFan,
    ChamberFan,
    ExhaustFan,
    AuxFan,
};

enum class HardwareCategory { Fan, Heater, Led, FilamentSensor };

enum class RoleResolutionStatus {
    Resolved,   // saved value is live and valid -- keep it
    AutoHealed, // saved value invalid; a confident replacement was chosen
    Unresolved, // no confident replacement -- reported not found, or settled
};

struct RoleResolution {
    RoleResolutionStatus status;
    std::string object; // resolved object name; empty when Unresolved
};

/// One row of authoritative knowledge about a configurable hardware role.
/// is_candidate / guess may be nullptr (then: membership in `discovered` is the
/// only candidacy test, and no heuristic fallback is attempted, respectively).
struct HardwareRoleDescriptor {
    HardwareRoleId id;
    const char* config_key;        // relative to Config::df(), e.g. "fans/part"
    const char* canonical_default; // e.g. "fan", "heater_bed", "extruder", ""
    HardwareCategory category;
    helix::wizard::StepId wizard_step;
    bool guided;
    bool (*is_candidate)(const std::string& obj);
    std::string (*guess)(const std::vector<std::string>& objs);
};

/// The single source of truth. Stable order; safe to iterate.
const std::vector<HardwareRoleDescriptor>& hardware_role_registry();

/// Look up a descriptor by id. Returns nullptr if absent.
const HardwareRoleDescriptor* role_descriptor(HardwareRoleId id);

/// Pure tiered resolution -- no config, no persistence, fully unit-testable.
RoleResolution resolve_role(const HardwareRoleDescriptor& desc, const std::string& saved_value,
                            const std::vector<std::string>& discovered);

/// Read the saved role from config (default = canonical_default), resolve it
/// against `discovered`, optionally persist an AutoHealed value back to config.
/// Returns the resolved object name (empty if the role is unconfigured or
/// Unresolved). An empty saved value is treated as "unconfigured": returns ""
/// without inventing a role via heuristics.
std::string resolve_role_from_config(HardwareRoleId id, Config* config,
                                     const std::vector<std::string>& discovered,
                                     bool persist_autoheal);

/// Re-resolve the hotend and bed heater roles against `heaters` and persist every
/// AutoHealed replacement in ONE config save, so the validator that follows sees the
/// resolved names instead of toasting a stale saved role every boot. A role with no
/// confident replacement is left as saved.
/// @return true if any role changed.
bool heal_heater_roles(Config* config, const std::vector<std::string>& heaters);

/// Every fan and heater this printer has reported at any earlier discovery. An empty
/// list means that category is unknown (nothing recorded, or none of it was reported).
struct SeenHardware {
    std::vector<std::string> fans;
    std::vector<std::string> heaters;
};

/// Settle every guided role that is Unresolved against @p hw and names an object this
/// printer has never reported (a preset's stock name on a printer without it): write
/// "" (unconfigured) and save once. A role whose object was seen stays as saved, so the
/// validator reports it not found until it comes back or is re-pointed. A category
/// @p seen knows nothing of is left alone. Returns true if any key changed.
bool settle_unreported_roles(Config* config, const PrinterDiscovery& hw, const SeenHardware& seen);

} // namespace helix
