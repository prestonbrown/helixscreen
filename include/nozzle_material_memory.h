// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file nozzle_material_memory.h
 * @brief What material is in each toolhead, and the hottest one a filament op has to melt.
 *
 * A lane's material names what is about to go into the nozzle. An unload, a
 * swap or a purge also has to melt what is already there, which can be a
 * hotter material: ASA in the nozzle, PLA coming in. This header is the pure
 * part of that decision, with no printer and no screen:
 *   - NozzleMaterialMemory: per heater, the material last loaded, whether it is
 *     still loaded, and the outgoing material a later purge still has to clear.
 *   - op_preheat_material(): the rule per op.
 *
 * FilamentOpHeater feeds the memory (the firmware's loaded lane, and the loads,
 * unloads and purges this app runs) and persists it per printer.
 */

#pragma once

#include "filament_op_slot_resolver.h"

#include <map>
#include <optional>
#include <string>

namespace helix::ui {

/// What a filament op does with the melt zone. Picks the slot whose material sets
/// the temperature, and the copy in log lines and toasts.
enum class FilamentHeatOp { Load, Unload, Purge, Extrude, Retract };

/// One heater's record.
struct NozzleMaterial {
    std::optional<PreheatTarget> last;     ///< The material most recently loaded
    bool loaded = false;                   ///< @c last is still in the toolhead
    int slot = -1;                         ///< The lane @c last came from; -1 when none
    std::optional<PreheatTarget> outgoing; ///< Replaced by @c last, not purged out yet
};

/// Per heater (a Klipper extruder name), what went through its melt zone.
class NozzleMaterialMemory {
  public:
    /// The record for @p heater, or nullptr when nothing is known.
    [[nodiscard]] const NozzleMaterial* find(const std::string& heater) const;

    /// @p material, from lane @p slot (negative for none), is loaded into @p heater.
    ///
    /// The lane still loaded reporting another material is that lane's record
    /// being corrected, not a swap: @c last takes it and @c outgoing stays. Any
    /// other different material becomes @c last, and the hotter of the old
    /// @c last and the old @c outgoing becomes @c outgoing. Returns whether
    /// anything changed.
    bool note_loaded(const std::string& heater, const PreheatTarget& material, int slot);

    /// @p heater was unloaded. Its @c last stays, as the residue in the melt zone.
    bool note_unloaded(const std::string& heater);

    /// @p heater was purged: the outgoing material is gone.
    bool note_purged(const std::string& heater);

    /// What is in @p heater's toolhead: @p firmware (the firmware's loaded lane)
    /// when it names one, else @c last while it is still loaded.
    [[nodiscard]] std::optional<PreheatTarget>
    in_nozzle(const std::string& heater, const std::optional<PreheatTarget>& firmware) const;

    [[nodiscard]] std::string to_json() const;
    /// Empty for text that does not parse; entries without a usable material are dropped.
    [[nodiscard]] static NozzleMaterialMemory from_json(const std::string& text);

    [[nodiscard]] bool operator==(const NozzleMaterialMemory& other) const;

  private:
    std::map<std::string, NozzleMaterial> heads_;
};

[[nodiscard]] bool same_material(const PreheatTarget& a, const PreheatTarget& b);

/// The hotter of @p a and @p b; @p a on a tie.
[[nodiscard]] std::optional<PreheatTarget> hotter_material(const std::optional<PreheatTarget>& a,
                                                           const std::optional<PreheatTarget>& b);

/**
 * @brief The material @p op heats for: the hottest one it melts.
 *
 *   - Load, Unload, Extrude, Retract: the hotter of @p lane and @p in_nozzle. A
 *     load onto a different material is a swap, and the old one melts out first.
 *   - Purge: also @p outgoing, the residue of the material a swap replaced,
 *     which the purge pushes out. Extrude is a short manual push and leaves it.
 *
 * @param lane      The op's lane, else the external spool, else the surface's fallback
 * @param in_nozzle NozzleMaterialMemory::in_nozzle() for the op's heater
 * @param outgoing  NozzleMaterial::outgoing for the op's heater
 */
[[nodiscard]] std::optional<PreheatTarget>
op_preheat_material(FilamentHeatOp op, const std::optional<PreheatTarget>& lane,
                    const std::optional<PreheatTarget>& in_nozzle,
                    const std::optional<PreheatTarget>& outgoing);

} // namespace helix::ui
