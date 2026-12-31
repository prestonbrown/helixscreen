// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "ams_types.h"
#include "color_utils.h"
#include "filament_database.h"
#include "json_fwd.h"
#include "moonraker_error.h"
#include "spoolman_catalog_search.h"
#include "spoolman_types.h"

#include <cmath>
#include <functional>
#include <memory>
#include <optional>
#include <set>
#include <string>

namespace helix {
class IMoonrakerAPI;

/**
 * @brief Describes what changed between original and edited SlotInfo
 *
 * Filament-level changes (brand, material, color) require finding or creating
 * a matching Spoolman filament definition. Spool-level changes (weight) only
 * require updating the spool record.
 */
struct ChangeSet {
    bool filament_level = false; ///< vendor, material, color or the catalog product changed
    /// vendor, material or color changed: the three fields a Spoolman filament
    /// is identified by. A catalog product is HelixScreen's own, so a pick
    /// moves filament_level without needing anything from Spoolman, and only
    /// these three decide whether a save has enough to write.
    bool filament_identity = false;
    bool spool_level = false; ///< remaining weight changed

    /// Check if any change was detected
    [[nodiscard]] bool any() const {
        return filament_level || spool_level;
    }
};

/**
 * @brief Which of the three fields a Spoolman filament is identified by this
 *        slot does not carry.
 *
 * A save that has to find or create a filament needs a vendor, a material and a
 * colour. The editor names the first one missing, so this is a set rather than
 * a bool.
 */
struct MissingFilamentFields {
    bool brand = false;
    bool material = false;
    bool color = false;

    /// Whether any field a filament write needs is absent.
    [[nodiscard]] bool any() const {
        return brand || material || color;
    }
};

/**
 * @brief Outcome of a save operation, including any IDs assigned during a
 *        new-spool creation or filament repoint.
 *
 * When `created_new_spool` or `repointed_filament` is true, the modal should
 * persist the new IDs back to the slot via AmsState::commit_slot_edit().
 */
struct SaveResult {
    bool success = false;
    /// The user turned down the save part-way (the existing-spool offer was
    /// dismissed). Nothing was written; never accompanies success.
    bool cancelled = false;
    /// The fields a filament write needed and the slot did not carry. Set only
    /// on a save that stopped for them, so it never accompanies success.
    MissingFilamentFields missing;
    bool created_new_spool = false;  ///< set when a new spool was POSTed
    bool made_vendor = false;        ///< this save added the vendor to Spoolman
    bool made_filament = false;      ///< this save added the filament to Spoolman
    bool repointed_filament = false; ///< set when PATCH spool changed filament_id
    int new_spool_id = 0;            ///< spool_id assigned on create (0 if unchanged)
    /// filament_id after find-or-create (0 if unchanged). On a failed save: the filament of a
    /// spool that was asked for, which Spoolman may have made without its answer arriving.
    int new_filament_id = 0;
    int new_vendor_id = 0; ///< vendor_id after find-or-create (0 if unchanged)
};

/**
 * @brief The Spoolman filament record a slot's identity becomes.
 *
 * Spoolman's `material` is the vocabulary AFC copies into lane_data and the
 * slicer matches ("ABS"); the slot's precise type ("ABS+") and its colour go
 * into the name, the way SpoolmanDB files its own records ("PLA+ White").
 */
struct NewFilament {
    std::string material;     ///< filament::slicer_material() of the slot's type
    std::string precise_type; ///< The slot's own type ("ABS+"), for the density lookup
    std::string name;         ///< "ABS+ Deep Gray", or the slot's own spool name
    std::string color_hex;    ///< "4A4A4A", no '#'
    /// A multi-color filament's colors, "D4AF37,C0C0C0" (Spoolman's spelling),
    /// and its multi_color_direction ("longitudinal" or "coaxial"). Empty for one
    /// color. A multi-color filament is filed with these and no color_hex.
    std::string multi_color_hexes;
    std::string multi_color_direction;
    int extruder_temp = 0; ///< settings_extruder_temp; 0 = omitted
    int bed_temp = 0;      ///< settings_bed_temp; 0 = omitted
    /// The linked spool a new record replaces the filament of, 0 for none. The
    /// spool is the same object it was, so its filament's net weight, empty
    /// spool weight and price go onto the new record.
    int replaces_filament_of_spool = 0;
};

/**
 * @brief Handles saving slot edits back to Spoolman
 *
 * Orchestrates filament and spool updates:
 * 1. Detects what changed between original and edited SlotInfo
 * 2. For filament-level changes: resolves (vendor, material, color) to a
 *    Spoolman filament record (creating it if needed), then repoints the
 *    linked spool to that filament. The filament record itself is never
 *    mutated, since it may be shared by other spools.
 * 3. Updates spool weight if changed
 */
class SpoolmanSlotSaver {
  public:
    using CompletionCallback = std::function<void(const SaveResult&)>;
    using VendorCallback = std::function<void(int vendor_id)>;
    using FilamentCallback = std::function<void(int filament_id)>;
    using VoidCallback = std::function<void()>;
    using ErrorCallback = std::function<void(const MoonrakerError&)>;

    /// Called with the vendor id (0 when the filament was chosen by id) and the filament id.
    using ResolvedCallback = std::function<void(int vendor_id, int filament_id)>;

    /// Weight comparison threshold for float equality
    static constexpr float kWeightThreshold = 0.1f;

    /**
     * @brief Construct a SpoolmanSlotSaver
     * @param api IMoonrakerAPI instance for Spoolman API calls
     * @param filament_diameter_mm Diameter a filament this saver creates is filed with
     */
    explicit SpoolmanSlotSaver(IMoonrakerAPI* api,
                               float filament_diameter_mm = filament::kDefaultDiameterMm);

    /**
     * @brief Compare two SlotInfo structs and detect what changed
     *
     * @param original The slot state before editing
     * @param edited The slot state after editing
     * @return ChangeSet describing filament-level and spool-level changes
     */
    static ChangeSet detect_changes(const SlotInfo& original, const SlotInfo& edited);

    /**
     * @brief Check whether a slot has enough metadata to identify a Spoolman filament.
     *
     * Complete = non-empty brand, non-empty material, and a non-default color
     * (kAmsDefaultSlotColor gray means "color not set").
     */
    static bool is_filament_complete(const SlotInfo& slot);

    /**
     * @brief The filament record a new Spoolman filament for @p edited carries.
     *
     * The name is the slot's spool name when it says more than the material
     * and the save leaves brand, material and colour where @p original had
     * them (a spool name describes the identity it came with). Otherwise the
     * catalog product (or the precise type) followed by the colour name (the
     * slot's own, else describe_color()). Temperatures are the slot's nozzle
     * print temperature (SlotInfo::nozzle_print_temp()) and its bed
     * temperature. A non-empty @p record_name is the name as it stands.
     */
    static NewFilament new_filament_for(const SlotInfo& original, const SlotInfo& edited,
                                        const std::string& record_name = {});

    /// The name and density a new filament of the next save is filed with, in place of the
    /// derived ones. Empty and 0 keep those.
    void set_record(const std::string& name, float density) {
        record_name_ = name;
        record_density_ = density;
    }

    /// Spool fields (price, location, lot, comment) a new spool is created with.
    void set_new_spool_fields(const nlohmann::json& fields);

    /// File the next save under Spoolman filament record @p id, with no vendor, material
    /// or color lookup. 0 (the default) looks the record up.
    void set_chosen_filament_id(int id) {
        chosen_filament_id_ = id;
    }

    /**
     * @brief The spool of @p spools a new spool for @p filament should be, if one exists.
     *
     * An unarchived Spoolman spool with filament left, not in @p held_ids, of the record
     * @p chosen_filament_id when that is set, else of @p brand's record with the stored
     * material, color and normalized name @p filament would file. Of those, the one with
     * the least left (a spool of unknown weight last, the lowest id among equals), so
     * partly used spools are taken before a full one.
     */
    static const SpoolInfo* find_unheld_spool(const std::vector<SpoolInfo>& spools,
                                              const std::set<int>& held_ids,
                                              const std::string& brand, const NewFilament& filament,
                                              int chosen_filament_id);

    /**
     * @brief The fields is_filament_complete() finds missing, named one by one.
     *
     * One rule for both questions: is_filament_complete() is this answer with
     * the names dropped.
     */
    static MissingFilamentFields missing_filament_fields(const SlotInfo& slot);

    /**
     * @brief Carry the Spoolman ids a successful save assigned onto @p committed.
     *
     * Applies only when the save created a spool or repointed one. A save that
     * lands on a different Spoolman filament also drops the Orca preset id,
     * which named the previous filament; the catalog fallback applies until the
     * next fetch of the spool states the new filament's id.
     */
    static void apply_save_result_identity(SlotInfo& committed, const SaveResult& result) {
        if (!result.created_new_spool && !result.repointed_filament) {
            return;
        }
        if (result.new_spool_id != 0) {
            set_spool_link(committed, LinkedSpool::spoolman(result.new_spool_id));
        }
        if (result.new_filament_id != 0) {
            if (result.new_filament_id != committed.spoolman_filament_id) {
                committed.spoolman_orca_filament_id.clear();
            }
            committed.spoolman_filament_id = result.new_filament_id;
        }
        if (result.new_vendor_id != 0) {
            committed.spoolman_vendor_id = result.new_vendor_id;
        }
    }

    /**
     * @brief Split spool edits into the two Spoolman PATCH bodies.
     *
     * Per-spool fields (remaining_weight, price, lot_nr, comment, location,
     * spool_weight) go into @p spool_patch; the shared-filament field color_hex
     * goes into @p filament_patch. A field is emitted only when it differs from the
     * original (weights beyond kWeightThreshold, price beyond 0.001). Shared by
     * the AMS edit overlay's spool-edit save and the standalone SpoolEditOverlay.
     */
    static void build_spool_patches(const SpoolInfo& original, const SpoolInfo& edited,
                                    nlohmann::json& spool_patch, nlohmann::json& filament_patch);

    /**
     * @brief Save slot edits to Spoolman via the API
     *
     * Handles the full async orchestration:
     * - No spoolman_id or no changes: immediate success callback
     * - Only weight changed: update spool weight
     * - Filament changed: find-or-create vendor, find-or-create filament,
     *   then repoint the linked spool to that filament_id. If the resolved
     *   filament_id matches the original, the repoint is skipped.
     * - Both changed: repoint (or skip) first, then update weight
     *
     * @param original The slot state before editing
     * @param edited The slot state after editing
     * @param on_complete Called with the SaveResult (success flag and any
     *                    new vendor/filament IDs assigned along the way)
     */
    /**
     * @brief What the user meant by this save.
     *
     * save() used to INFER create-vs-update from `if (!edited.spoolman_id)`.
     * That is why a lane could never create a new spool once it carried a link —
     * and lanes keep their link across an eject by design, so a user who put a
     * genuinely different spool in a lane had no way to say so: the save patched
     * the OLD spool instead. Nothing can detect a spool swap (no RFID, no colour
     * sensing), so the user's answer is the only signal and it must be explicit.
     */
    enum class LinkIntent {
        UpdateLinked,    ///< Correct the linked spool's details
        CreateAndRebind, ///< Different physical spool: create a new one, leave the old alone
        UnlinkLocalOnly, ///< Stop tracking in Spoolman; keep values lane-local
    };

    void save(const SlotInfo& original, const SlotInfo& edited, LinkIntent intent,
              CompletionCallback on_complete);

    /// Back-compat overload: infers the intent the old way (create only when the
    /// slot is unlinked). Prefer the explicit form.
    void save(const SlotInfo& original, const SlotInfo& edited, CompletionCallback on_complete);

  private:
    /// The original state-inferring body, now reached through save().
    void save_impl(const SlotInfo& original, const SlotInfo& edited,
                   CompletionCallback on_complete);

  public:
    /**
     * @brief Resolve a vendor name to a Spoolman vendor_id, creating a new vendor if none matches.
     *
     * Matches case-insensitively on vendor name.
     * On match, calls on_found(vendor_id).
     * On no match, POSTs {"name": <name>} to Spoolman and calls on_found(new_id).
     * On API error at either step, calls on_error.
     *
     * @param vendor_name Vendor display name (e.g., "Polymaker")
     * @param on_found Called with the resolved vendor_id
     * @param on_error Called with the MoonrakerError if either the list or create call fails
     */
    void find_or_create_vendor(const std::string& vendor_name, VendorCallback on_found,
                               ErrorCallback on_error);

    /**
     * @brief Resolve @p filament under @p vendor_id to a Spoolman filament_id,
     *        creating a new filament if none matches.
     *
     * The exact record (spoolman::find_matching_filament(): stored material,
     * colour and normalized name) is reused; any other is created. A create
     * POSTs every field of @p filament plus the density and the printer's
     * diameter, which Spoolman requires. On an invalid colour, calls on_error
     * without any API call.
     */
    void find_or_create_filament(int vendor_id, const NewFilament& filament,
                                 FilamentCallback on_found, ErrorCallback on_error);

    /**
     * @brief PATCH the spool's filament_id. Used for repointing a linked spool
     *        at a different filament record without mutating the filament itself.
     *
     * @param spool_id Spoolman spool ID to repoint
     * @param new_filament_id Target filament_id to set on the spool
     * @param color_words The new color in words, for the color name the spool may carry
     *        (spoolman::patch_recolored_spool())
     * @param on_success Called when the PATCH succeeds
     * @param on_error Called with the MoonrakerError if the PATCH fails
     */
    void repoint_spool(int spool_id, int new_filament_id, const std::string& color_words,
                       VoidCallback on_success, ErrorCallback on_error);

  private:
    IMoonrakerAPI* api_;
    float filament_diameter_mm_;
    std::shared_ptr<const nlohmann::json> new_spool_fields_;
    bool made_vendor_ = false;
    bool made_filament_ = false;
    /// The filament record the next save files under; 0 looks one up.
    int chosen_filament_id_ = 0;
    std::string record_name_;
    float record_density_ = 0;

    /// @p filament's vendor and record: the chosen id when one is set, else
    /// find_or_create_vendor() then find_or_create_filament().
    void resolve_filament(const std::string& brand, const NewFilament& filament,
                          ResolvedCallback on_found, ErrorCallback on_vendor_error,
                          ErrorCallback on_filament_error);

    /// POST @p filament under @p vendor_id, carrying what the filament of
    /// NewFilament::replaces_filament_of_spool held.
    void create_filament(int vendor_id, const NewFilament& filament, FilamentCallback on_found,
                         ErrorCallback on_error);
    /// POST @p filament, with the net weight, empty spool weight and price of
    /// @p replaced's filament when it is given.
    void post_filament(int vendor_id, const NewFilament& filament, const SpoolInfo* replaced,
                       FilamentCallback on_found, ErrorCallback on_error);

    /**
     * @brief Convert uint32_t RGB to Spoolman's hex string, "FF0000" (no #
     *        prefix), with helix::kTranslucentFilamentAlpha appended
     *        ("FF000080") for a translucent filament
     */
    static std::string color_to_hex(uint32_t rgb, bool translucent = false);

    /**
     * @brief Update spool weight via API
     */
    void update_weight(int spool_id, float weight_g, CompletionCallback on_complete);
};

} // namespace helix
