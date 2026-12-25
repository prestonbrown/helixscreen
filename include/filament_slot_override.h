// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "json_fwd.h"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <unordered_map>

// Forward declaration — full SlotInfo lives in ams_types.h. Forward-decl keeps
// this header light (it's pulled into many backends) and avoids a transitive
// pull-in of the much larger AMS type surface.
namespace helix {
struct SlotInfo;
} // namespace helix

namespace helix::ams {

struct FilamentSlotOverride {
    // User metadata
    std::string brand;
    std::string spool_name;
    int spoolman_id = 0;
    int spoolman_filament_id = 0;
    int spoolman_vendor_id = 0;
    // The spool of the printer's own registry the lane holds, in place of a
    // Spoolman one (set_spool_link()). Persistence: the record's `spool`,
    // {"tracker": "local", "id": "<id>"}, with a null `spool_id`.
    int local_spool_id = 0;
    // The linked spool's OrcaSlicer preset id, from its tracker's filament.
    // Emitted as the lane_data record's `filament_id` ahead of the catalog
    // pick's, and dropped with the rest of the binding on unlink.
    std::string spoolman_orca_filament_id;
    float remaining_weight_g = -1.0f;
    float total_weight_g = -1.0f;
    // The lane's linear pressure advance K, the nozzle it was found with and its
    // source (SlotInfo::pressure_advance). Persisted as the record's
    // `pressure_advance`, `pressure_advance_nozzle_mm` and `pressure_advance_source`.
    std::optional<float> pressure_advance;
    std::optional<double> pressure_advance_nozzle_mm;
    std::string pressure_advance_source;
    // Hardware-truth fields, override-wins.
    //
    // color_rgb stores the 24-bit RGB color (high byte unused). `color_set`
    // is the explicit "this slot has a color recorded" signal — pure black
    // (#000000) is a legitimate value (firmware reports loaded black PLA as
    // 0x000000), so we cannot use color_rgb == 0 as an "unset" sentinel.
    // Always check color_set before applying / emitting the color; when
    // false, color_rgb is undefined and must be ignored.
    //
    // Lifecycle: starts false; flipped to true by apply_user_edit (any user
    // edit, even setting black), by auto-mirror when firmware fills it, and
    // by from_lane_data_record when the stored record contains a color.
    // clear_slot_override erases the whole entry; nothing else resets
    // color_set to false.
    uint32_t color_rgb = 0;
    bool color_set = false;
    // A multi-color filament: every color, comma-separated (#RRGGBB), first
    // equal to color_rgb, and how they run ("gradient" or "coaxial",
    // filament_color_mode.h). Both empty for one color. Persisted as the
    // record's `colors` list and `color_mode`.
    std::string multi_color_hexes;
    std::string color_mode;
    // The record states how many colors the lane holds: a write that knew the
    // count (a user's edit, a mirror replacing a stale list) sets it, and it
    // persists as a string `color_mode`. With an empty list it states one
    // color and clears a list another source holds; a record with a null or
    // missing `color_mode` (a firmware mirror's) says nothing about it.
    bool colors_stated = false;
    // A clear or see-through filament (SlotInfo::translucent). Unset on a
    // record that says nothing about it. Persisted as `helix_translucent`,
    // since the record's `color` stays #RRGGBB for every other reader.
    std::optional<bool> translucent;
    std::string color_name;
    std::string material;
    // Catalog product identity, mirroring SlotInfo::catalog_id / product_name
    // (see ams_types.h for why both are stored rather than one derived from the
    // other). `material` alone cannot tell SUNLU "PLA+ 2.0" from SUNLU "PLA
    // Marble", so without these the editor re-opens on whichever variant sorts
    // first and silently relabels the lane.
    //
    // Persistence: emitted as `helix_catalog_id` / `helix_product_name` in the
    // lane_data record. The helix_ prefix is required there — lane_data is a
    // SHARED Moonraker namespace (AFC, Happy Hare, Mainsail and Orca all read
    // and write it). Both keys are null when empty.
    //
    // Auto-mirror never populates these: firmware has no concept of a catalog
    // product, so a non-empty value always means a user pick.
    std::string catalog_id;
    std::string product_name;
    // Recommended print temperatures, written into the lane_data record so
    // OrcaSlicer 2.3.2+ can sync them onto the filament preset. Source order
    // (highest to lowest priority): explicit user entry > Spoolman spool's
    // filament profile > internal material database default. The first two
    // land here via populate_temps_from_slot_info() from the backend's
    // apply_user_edit; the material-DB fallback is applied at *emit* time via
    // resolved_temps() so a later material change always picks up fresh
    // defaults instead of carrying stale values forward. 0 = unset.
    int bed_temp = 0;
    int nozzle_temp = 0;
    // The slot identity (RFID UID, composite material/brand/name/color key)
    // the SlotFingerprintTracker last observed on this lane. Bookkeeping, not
    // user data: it exists so a restart can tell "same spool" from "swapped
    // while the app was down" instead of treating the first observation as a
    // baseline. Written by bind_fingerprint_persistence's sink, carried
    // forward by user edits (user_override_from_slot_info), erased with the
    // rest of the entry on a swap clear. Empty on records that pre-date the
    // field, which read back as first-observation baselines.
    // Persistence: `helix_fingerprint` in the lane_data record (the shared
    // namespace demands the prefix, and the key is omitted when empty so a
    // lane without swap detection squats no names).
    std::string fingerprint;
    // This record is the bypass (external) spool's, not a slot's. Persistence:
    // `lane_name: "bypass"` in the record.
    bool external_mirror = false;
    // The record's spool came from a link set outside this app (a tag reader
    // or the firmware), not from a user edit, so a later outside relink
    // replaces it. Persistence: `helix_spool_link: "adopted"`.
    bool spool_link_adopted = false;
    // A copy of the firmware's reading for a lane nobody edited, written for
    // OrcaSlicer and never read back as a record (is_firmware_copy()).
    // Persistence: `helix_firmware_copy: true`, omitted otherwise.
    bool firmware_copy = false;
    // Whether a spool is in the lane, the record's `loaded` (Lane Status Surface §5).
    // Unset is unknown and writes null.
    std::optional<bool> loaded;
    // The type and colour the firmware stated when the user cleared the lane, on
    // firmware that keeps no "nothing" value (a Z-Mod head is always some type in
    // some colour). The lane reads unset while the firmware states exactly this
    // pair; any other statement, or a user edit, ends it. Persistence:
    // `helix_cleared_over` {"filament_type", "color": "#RRGGBB"}, omitted when unset.
    struct FirmwarePair {
        std::string material;
        uint32_t rgb = 0; ///< 24-bit
        bool operator==(const FirmwarePair& other) const {
            return material == other.material && (rgb & 0xFFFFFFu) == (other.rgb & 0xFFFFFFu);
        }
    };
    std::optional<FirmwarePair> cleared_over;
};

// Effective (bed_temp, nozzle_temp) for an override. The struct stores
// *intent* (0 = "use the material's default"); resolved_temps() is the
// canonical accessor that materializes the effective values: explicit
// non-zero fields pass through unchanged, and 0 fields fall back to the
// internal material-database recommendation when `material` is set. Use
// this anywhere downstream code wants the "what would actually get
// printed at?" answer — including external-facing emits like
// to_lane_data_record (the OrcaSlicer-visible Moonraker DB record).
//
// Crucially, the fallback is *not* baked into the struct on read or write:
// if the user changes material PLA → PETG, the next call to resolved_temps()
// picks up PETG's defaults automatically. Storing the resolved values would
// freeze stale defaults and is a known anti-pattern here.
struct ResolvedTemps {
    int bed_temp = 0;
    int nozzle_temp = 0;
};
ResolvedTemps resolved_temps(const FilamentSlotOverride& o);

// Populate the override's temp fields from a SlotInfo carrying user/Spoolman
// values. Called from each backend's apply_user_edit to centralize the SlotInfo
// → FilamentSlotOverride temp wiring. nozzle_temp is SlotInfo::nozzle_print_temp():
// 0 when the slot states none, which signals to resolved_temps that the
// picked product's or the material-DB default should win.
void populate_temps_from_slot_info(FilamentSlotOverride& ovr, const SlotInfo& info);

// The record a backend writes for a user's edit that left the lane at
// @p edited. One shape for every AMS backend.
//
// `material` is recorded in place of edited.material, for a backend that
// persists firmware's normalized spelling rather than the string the user
// typed. A record with a spool id records edited.material whatever `material`
// says: a linked spool owns its material.
//
// The colour records only when it is a reading rather than the SlotInfo "no
// colour" sentinel (is_declarable_color()); a deliberate pure black records.
// Temps come from populate_temps_from_slot_info(). @p prior is the record the
// lane already had, or nullptr: its bookkeeping (fingerprint, unlink marker)
// carries forward.
FilamentSlotOverride user_override_from_slot_info(const SlotInfo& edited,
                                                  const std::string& material,
                                                  const FilamentSlotOverride* prior);

// As above, recording edited.material.
FilamentSlotOverride user_override_from_slot_info(const SlotInfo& edited,
                                                  const FilamentSlotOverride* prior);

// Build the record for a user's edit and put it in @p overrides under
// @p slot_index, in place of whatever that lane held. Returns the staged record.
FilamentSlotOverride& stage_user_override(std::unordered_map<int, FilamentSlotOverride>& overrides,
                                          int slot_index, const SlotInfo& edited);

// As above, for a backend that records a normalized material spelling.
FilamentSlotOverride& stage_user_override(std::unordered_map<int, FilamentSlotOverride>& overrides,
                                          int slot_index, const SlotInfo& edited,
                                          const std::string& material);

// Put a metered weight on the record @p overrides holds for @p slot_index and
// return it. Only the two weights move. A lane with no record yet gets one
// carrying the weight alone, and a total below zero leaves the record's total
// as it was.
FilamentSlotOverride&
stage_weight_override(std::unordered_map<int, FilamentSlotOverride>& overrides, int slot_index,
                      float remaining_weight_g, float total_weight_g);

} // namespace helix::ams
