// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "ams_types.h"
#include "filament_catalog.h"
#include "spool_assign.h"
#include "spool_change.h"
#include "spoolman_catalog_search.h"
#include "spoolman_types.h"

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace helix::ui {

/// @p info with no catalog product: temperatures follow @p material's database range.
void apply_material_defaults(SlotInfo& info, const std::string& material);

/**
 * @brief The identity selection the spool editor is staging
 *
 * family/variant/brand are option labels; product_id is a catalog id (""
 * = no product pick). An unknown value (a firmware/Spoolman material the
 * catalog lacks) is kept verbatim in family/brand so an untouched
 * open+Save round-trips it.
 */
struct SpoolEditSelection {
    std::string family;     ///< "PLA" (display_family spelling)
    std::string variant;    ///< "Basic", "CF", "Silk", ...
    std::string brand;      ///< "Generic" when nothing set
    std::string product_id; ///< catalog product id, "" when none

    bool operator==(const SpoolEditSelection& o) const {
        return family == o.family && variant == o.variant && brand == o.brand &&
               product_id == o.product_id;
    }
};

/**
 * @file spool_form.h
 * @brief The spool editor's model: the draft and what Save writes
 *
 * Holds the lane as it was read, the working copy the form edits, the
 * selection and color drafts, the linked spool's record fields and the lane's
 * settings. It decides whether
 * anything is pending (is_dirty()) and describes the change Save sends
 * (describe_change()). It owns no widgets and no subjects and makes no LVGL
 * calls; the overlay (AmsEditOverlay) shows pages and asks it.
 */
class SpoolForm {
  public:
    /// chosen_filament_id while the selection still names the product it was picked under, else 0.
    int live_chosen_filament_id() const;
    /// Clears chosen_filament_id when the selection has moved off its product.
    void drop_stale_chosen_filament();

    /// The lane's standing settings. Not part of the slot's identity: they are
    /// written to the backend through helix::ui::lane_settings, on Save.
    struct LaneSettings {
        int tool = -1;   ///< tool mapped to this lane, -1 for none
        int backup = -1; ///< the lane's Endless Spool backup, -1 for none
    };

    // The lane

    SlotInfo original; ///< the lane as the session read it: what dirtiness is measured against
    SlotInfo working;  ///< the copy the form edits
    /// The lane as the backend read it when this session began or last settled: what a later
    /// change is measured against.
    SlotInfo lane_baseline;

    // Selection draft

    /// Dropdown selection state; staged into working by stage_selection().
    SpoolEditSelection sel;
    /// True once the user moved a dropdown (family/variant/brand/product) or the
    /// color: Save rewrites identity only then, so an untouched open+save
    /// changes nothing.
    bool selection_moved = false;

    // Color draft. A multi-color edit lives in multi_colors/multi_mode while
    // multi_set, and reaches working only on Save, like a single pick.

    uint32_t details_color = 0;     ///< pending color
    bool details_color_set = false; ///< true once the user picked a color
    bool translucent_set = false;   ///< the Translucent checkbox was set
    bool translucent_value = false; ///< what it was set to
    bool multi_set = false;
    std::string multi_colors; ///< "#RRGGBB,#RRGGBB" while multi_set
    std::string multi_mode;   ///< "gradient" / "coaxial" while multi_set
    /// The Spoolman filament record whose color chip the user picked, 0 for none. Any later
    /// color edit drops it: Save files under that record only while the colors are its own.
    int chosen_filament_id = 0;
    /// The product (family, variant, brand, product) the chip was picked under. A record
    /// belongs to one product: once the selection moves off it the id no longer applies.
    std::string chosen_product_key;

    // The linked spool's record fields (the More section)

    SpoolInfo detail_original; ///< as fetched on entry
    SpoolInfo detail_working;  ///< live field edits
    int details_spool_id = 0;  ///< the spool whose record landed

    // What the user set by hand for this spool, which a product pick never replaces

    bool size_typed = false;
    bool empty_typed = false;
    bool size_from_product = false; ///< the size is the one the picked product stated
    float typed_remaining = -1;     ///< the weight left as the user gave it, -1 for none

    // Lane settings draft

    LaneSettings lane_original; ///< as the backend held them on open
    LaneSettings lane_working;  ///< as the dropdowns stage them

    // Pure selection decisions

    /// Split a slot's material/brand/product into the selection. Unknown
    /// values pass through verbatim (they show as their own selected option).
    static SpoolEditSelection selection_from_slot(const SlotInfo& info);
    /// The type string a selection emits: the catalog's sample type for the
    /// (family, variant) pair when the catalog carries one, else the composed
    /// fallback. Never empty for a non-empty family.
    static std::string selected_type(const SpoolEditSelection& sel,
                                     const printer::FilamentCatalog& catalog);
    /// "#RRGGBB" entries of a comma-separated color list, unparseable ones dropped.
    static std::vector<uint32_t> split_color_list(const std::string& csv);
    /// The list back as "#RRGGBB,#RRGGBB".
    static std::string join_color_list(const std::vector<uint32_t>& colors);

    // The draft as the form shows it

    /// The color the editor shows: the pending pick, else the slot's.
    [[nodiscard]] uint32_t pending_color() const;
    /// The draft's colors: the pending pick alone, or two or more.
    [[nodiscard]] std::vector<uint32_t> draft_colors() const;
    /// The draft mode, "gradient" or "coaxial", for a multi-color draft.
    [[nodiscard]] std::string draft_mode() const;
    /// The draft's translucency: the checkbox's, else the slot's.
    [[nodiscard]] bool draft_translucent() const {
        return translucent_set ? translucent_value : working.translucent;
    }

    /// The product the selection names when the catalog does not hold it (a Spoolman
    /// filament or SpoolmanDB entry), matched by id.
    std::optional<printer::EffectiveFilament> custom_product;
    /// The selection's product: the custom one, else the catalog's, else null.
    [[nodiscard]] const printer::EffectiveFilament*
    product(const printer::FilamentCatalog* catalog) const;

    /// What a new Spoolman filament record takes from a picked database entry, while the
    /// selection and colors are still its own.
    struct PickedRecord {
        std::string name;
        float density = 0;
        std::vector<uint32_t> colors;
        std::string product_key;
        bool any_color = false; ///< a typed name stands whatever color goes on it
        bool own_color = false; ///< the product is of one color, which its name is about
        std::string color_name; ///< that color's name, where the product states it apart
    };
    std::optional<PickedRecord> picked_record;
    void remember_record(const std::string& name, float density, bool any_color = false,
                         bool own_color = false, const std::string& color_name = {});

    // Editing the draft

    /// Set the selection to what the working copy says; @p assigning describes a spool going
    /// in with no material as PLA.
    void rest_selection(bool assigning);
    /// Back to the slot's own colors: no pick, no multi-color edit, its own translucency.
    void reset_color_draft();
    /// The record's fields seeded from the spool working names, blank until its record lands.
    void reseed_details();
    /// Put @p picked (non-empty) in the draft, each through helix::ams::picked_color():
    /// two or more stay a list, one becomes the single pending color.
    void set_draft_colors(const std::vector<uint32_t>& picked);
    /// Take @p choice, a Spoolman record's color chip, as the draft: its colors, its mode,
    /// its translucency unless @p take_translucent is false, and its record id.
    void pick_color_choice(const spoolman::ColorChoice& choice, bool take_translucent);

    // Pending changes

    /// A staged lane-setting change Save would write. "None" for the tool writes nothing: a
    /// mapping is cleared by mapping that tool elsewhere.
    [[nodiscard]] bool lane_settings_dirty() const;
    /// The record's own fields (price, location, lot, notes) hold an edit.
    [[nodiscard]] bool details_changed() const;
    /// Anything Save would write: the lane, the record's fields, the drafts, the lane settings.
    [[nodiscard]] bool is_dirty() const;
    /// is_dirty() but for the lane settings: what Save writes as the spool.
    [[nodiscard]] bool spool_dirty() const;

    /// Which of the summary's fields hold a change Save would write.
    struct ChangedFields {
        bool filament = false;  ///< material, brand or product
        bool color = false;     ///< a color, colors or translucency
        bool remaining = false; ///< the remaining or total weight
    };
    [[nodiscard]] ChangedFields changed_fields() const;

    // Staging the drafts into the working copy

    /// The selection into working, when it moved and a catalog is loaded.
    void stage_selection(const printer::FilamentCatalog* catalog);
    /// stage_selection(), with an unlinked lane that has no material taking the type the
    /// form shows.
    void stage_shown_selection(const printer::FilamentCatalog* catalog);
    /// The color draft into working, dropping any stored color name.
    void stage_pending_color();

    /// Fill @p change with the draft doing @p op: what the lane read, what the form showed and
    /// what it wants, the record's field edits and the colors picked. @p contradicts says the
    /// linked record contradicts the lane; @p spoolman_set_up whether its fields can be
    /// written now.
    void describe_change(SpoolChange& change, SpoolOp op, bool contradicts,
                         bool spoolman_set_up) const;

    /// No product: temperatures follow @p material's database range.
    void apply_material_defaults(const std::string& material);
};

} // namespace helix::ui
