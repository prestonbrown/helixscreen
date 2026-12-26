// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Shared by the ams_backend_cfs*.cpp files only.

#if HELIX_HAS_CFS

#include "ams_backend_cfs.h"
#include "filament_catalog.h"
#include "json_fwd.h"

#include <map>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace helix::printer {

using json = nlohmann::json;
using cfs::is_material_code_sentinel;
using cfs::is_vender_sentinel;
using cfs::kBaysPerBox;
using cfs::reserve_address_gaps;
using cfs::unmap_absent_bays;

/// The full material_type codes a frame reports, by catalog id, "brand|type" and type. Only these
/// are ever written back: a made-up code can poison the wrapper's material lookups. The first seen
/// for a key stands.
struct ObservedMaterialCodes {
    std::unordered_map<std::string, std::string> by_id;         // "00003" -> "000003"
    std::unordered_map<std::string, std::string> by_brand_type; // "Generic|PETG" -> "000003"
    std::unordered_map<std::string, std::string> by_type;       // "PETG" -> "000003"
};

ObservedMaterialCodes collect_observed_material_codes(const nlohmann::json& box_json,
                                                      const FilamentCatalog& catalog);

/// A flat box that states its API version. Such a box may also carry T{n}
/// objects and `same_material`, mirroring its trays for slicers.
bool is_versioned_flat(const nlohmann::json& box_json);

/// slots[] index of the `external: true` entry, -1 for none. It follows the configured box count,
/// so it is read and never worked out.
int find_external_slot_index(const nlohmann::json& box_json);

/// The firmware slot number of each listed bay, in payload order. It is (box address - 1) * 4 +
/// local, which is also our global index, so a box missing from the chain leaves a gap. An entry
/// without an index takes the count of bays before it.
std::vector<int> flat_bay_indices(const nlohmann::json& box_json);

/// A Fork bay no box reported. Sending it would name a slot box.py has not
/// registered.
AmsError firmware_slot_unknown(int bay);

/// Filament at the box gate, nullopt when the frame says nothing: the key is missing from a delta,
/// or null before the sensor's first reading. False is a runout.
std::optional<bool> flat_gate_filament_present(const nlohmann::json& box_json);

/// What a Flat payload's `external: true` entry reports about the external spool
/// holder, or nullopt when it lists none.
std::optional<SlotInfo> find_external_slot_reading(const nlohmann::json& box_json);

/// The bay's spool fingerprint: the raw material_type and color_value, which the box fills from the
/// tag and publishes no tag id beside. "" when neither was read. Our own edits write both fields
/// too (check_hardware_event_clear()).
std::string build_cfs_slot_uid(const nlohmann::json& unit_json, int local_index);

/// Material and color only, the fields an insert is judged on: brand and product line do not make
/// another spool.
std::string compose_cfs_flat_uid(const std::string& material, bool has_color, uint32_t color_rgb);

/// The color half as RRGGBB, uppercase and without stock's leading 0, so both schemas compare. ""
/// for none.
std::string fingerprint_rgb(const std::string& fingerprint);

/// The spool a stock box's tag record for one bay names. A flat-schema state
/// has no `T<n>` units and names none.
std::optional<int> stock_tag_spoolman_id(const nlohmann::json& box_state, int global_index);

/// The flat counterpart. The Spoolman id is left out: it is a link, not a property of the spool.
std::string build_cfs_flat_slot_uid(const nlohmann::json& slot_json);

/// What one full `box` frame carries from the parse to the locked steps that
/// apply it.
struct AmsBackendCfs::BoxFrame {
    bool is_flat = false;
    /// This frame states the endless-spool enable bit: stock `auto_refill`, flat
    /// `runout_swap_enabled`. A field it omits is one it said nothing about.
    bool states_refill_enable = false;
    /// This frame states the runout latch: stock `filament_useup`, or a flat
    /// `filament_detected` holding a real reading.
    bool states_runout = false;
    /// This flat frame states `runout`; the plan names bays, so it is read
    /// against the merged state and the frame need not carry `slots`.
    bool states_runout_plan = false;
    std::optional<std::vector<int>> flat_runout_edges;
    /// The merged `state`: a delta omits it while unchanged.
    std::string bus_state;
    /// The fatal fault a flat box's merged boxes[] holds.
    std::optional<cfs::FatalBoxFault> box_fault;
    /// This frame's own `vender` entries, the insert edges' input.
    std::vector<cfs::BayVender> bay_venders;
    bool has_unit_data = false;
    bool print_holds_machine = false;
    /// unit number -> bay bitmask of the inserts to probe once mutex_ is
    /// released.
    std::map<int, int>* insert_probes = nullptr;
    /// parse_box_status of this frame.
    AmsSystemInfo new_info;
    /// The external-holder slot index of a flat payload, -1 otherwise.
    int external_index = -1;
    /// What a flat payload's external-holder entry reports, nullopt otherwise.
    std::optional<SlotInfo> external_reading;
    ObservedMaterialCodes observed_codes;
    /// Fingerprints of the bays this frame described; an empty one is no signal.
    std::unordered_map<int, std::string> observed_uids;
    /// Bays whose lane had an edit of ours in flight before this frame's
    /// readings were filed: a fingerprint change there is the edit's echo.
    std::unordered_set<int> edits_in_flight;
};

} // namespace helix::printer

#endif // HELIX_HAS_CFS
