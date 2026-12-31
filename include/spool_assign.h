// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "ams_types.h"
#include "spoolman_types.h"

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

/**
 * @file spool_assign.h
 * @brief The decisions behind the lane spool editor's pages
 *
 * Pure functions over a lane and the user's spools: whether a lane opens on
 * its summary or the empty page, the spool tiles a new spool starts from
 * (favorites, then the common spools), a spool's size and remaining weight,
 * and the lane history. No LVGL.
 */

namespace helix::spool_assign {

/// A starting point for a fresh install: material and colour, nothing else.
struct CommonSpool {
    const char* material;
    const char* color_name;
    uint32_t rgb;
};

/// PLA, PETG, ABS, ASA, each in Black, White and Gray, material-major.
const std::vector<CommonSpool>& common_spools();

/// The spool tiles a new spool starts from.
inline constexpr size_t kSpoolTiles = 12;

/// A starred catalog product.
struct FavoriteTile {
    std::string brand;      ///< its maker ("Creality")
    std::string name;       ///< the product's name ("CR-PETG")
    std::string product_id; ///< its catalog id
};

/// A spool tile's label: the vendor, then the product or material, the
/// vendor said once ("Creality CR-PETG", "Bambu ASA", "Generic PLA").
[[nodiscard]] std::string spool_tile_label(const std::string& vendor, const std::string& name);

/// One spool tile: a favorite (product_id set) or a common spool (common, an
/// index into common_spools()).
struct SpoolTile {
    std::string label;
    uint32_t rgb = 0;
    std::string product_id;
    size_t common = 0;
    [[nodiscard]] bool favorite() const {
        return !product_id.empty();
    }
};

/// The tiles a new spool starts from: @p favorites in star order, then the
/// common spools a color at a time (every material in Black, then White, then
/// Gray), @p count in all, each labelled by spool_tile_label().
[[nodiscard]] std::vector<SpoolTile> spool_tiles(const std::vector<FavoriteTile>& favorites,
                                                 size_t count = kSpoolTiles);

/// What a lane's summary row says a runout will do, where its backup is
/// not the user's to set.
enum class RunoutLine {
    None,            ///< nothing to state: no such feature, or not known yet
    Continues,       ///< continues from the backup slot
    NoMatch,         ///< switched on, but nothing to switch to: pauses
    Off,             ///< switched off: pauses
    FirmwareChooses, ///< on, the firmware picks the spool at runout time
};

/// @p backup is AmsBackend::runout_backup_for(): a slot, -1, or nullopt when
/// the backend cannot answer per slot.
[[nodiscard]] RunoutLine runout_line(const helix::printer::EndlessSpoolCapabilities& caps,
                                     std::optional<int> backup);

/// What a tap on the summary's lane row opens.
enum class LaneTap {
    None,         ///< informational: no chevron
    LanePage,     ///< the lane's own settings
    RefillToggle, ///< the unit's switch for the feature
};

[[nodiscard]] LaneTap lane_tap(bool lane_editable, bool refill_switchable);

/// @p product's name already says @p material as a whole word, case
/// ignored ("Polymaker PolyLite ASA" says "ASA"; "Polymaker Basic" does not
/// say "PLA"), so a line under it need not repeat the material.
[[nodiscard]] bool product_names_material(const std::string& product, const std::string& material);

// Spool size

inline constexpr float kDefaultSpoolGrams = 1000.0f;

/// The size chips, in order. The last chip, Partial, opens the keypad.
inline constexpr float kSizeChipGrams[] = {1000.0f, 750.0f, 250.0f};
inline constexpr int kSizeChipCount = 4;
inline constexpr int kPartialChip = 3;

/// The size chips' state: the lit chip and the grams it stands for.
struct SpoolSize {
    int chip = 0;
    float remaining_g = kDefaultSpoolGrams;
    float total_g = kDefaultSpoolGrams;
};

/// The size Assign Spool starts from on a lane reading @p remaining_g of
/// @p total_g (negative = unknown): a known weight lights its chip, or Partial
/// with that weight, so an assign never writes over a reading; an unknown
/// weight starts at a full 1 kg spool.
[[nodiscard]] SpoolSize size_for_reading(float remaining_g, float total_g);

/// The size a filament from the lane history goes in at, over @p lane. The
/// history keeps no spool's weight, so a lane holding a spool that reads a
/// weight keeps it; an empty lane, or one reading none, takes @p staged, the
/// size staged for the spool going in.
[[nodiscard]] SpoolSize size_for_history_pick(const SlotInfo& lane, const SpoolSize& staged);

/// A linked spool with less than this left is offered for archiving when its
/// lane is cleared.
inline constexpr float kArchiveBelowGrams = 20.0f;

/// Whether Undo of a save that put @p after on a lane still applies to the lane
/// as it is @p now: the same spool link, material, brand and color.
[[nodiscard]] bool undo_still_applies(const SlotInfo& now, const SlotInfo& after);

/// Whether a save that took a lane from @p before to @p after changed anything
/// on the lane (its spool link, identity or weights), and so left something an
/// Undo could put back.
[[nodiscard]] bool save_changed_lane(const SlotInfo& before, const SlotInfo& after);

/// @p spool with the filament identity @p lane states: material, brand, filament name and
/// color. The weights are left alone: a lane's weight is written to the record by its own
/// edit, so a record and its lane never take a weight from each other here.
[[nodiscard]] SpoolInfo spool_edited_by_lane(const SpoolInfo& spool, const SlotInfo& lane);

/// The spool a lane being added as new describes, for a source that makes spools from their
/// fields: the lane's material, brand ("Generic" is none), filament name and color, its full
/// weight (a full spool of kDefaultSpoolGrams when the lane states none) and what is left.
[[nodiscard]] SpoolInfo spool_drafted_from_lane(const SlotInfo& lane);

/// A number naming the tracked spool @p link points at: a Spoolman id as it is, a registry
/// id negated, 0 for none. Two lanes, or a lane and a list row, hold the same spool exactly
/// when their keys are equal and not 0.
[[nodiscard]] int spool_key(const LinkedSpool& link);

} // namespace helix::spool_assign
