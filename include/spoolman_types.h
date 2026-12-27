// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "color_utils.h"
#include "filament_color_mode.h"
#include "filament_display_name.h"
#include "filament_variants.h" // FilamentFinish, filament_finish_of
#include "lane_observation.h"
#include "linked_spool.h"

#include <cstdint>
#include <cstdio>
#include <functional>
#include <optional>
#include <string>
#include <vector>

/**
 * @file spoolman_types.h
 * @brief Data structures for Spoolman filament tracking integration
 *
 * Types for interacting with Spoolman, the open-source filament manager.
 * Used by the Spoolman panel, AMS integration, and filament tracking features.
 */

// Spoolman Data Types

/// Spoolman filament extra field that carries a pressure advance K. One per
/// filament: K belongs to the material and the extruder, not to one spool.
namespace helix {
inline constexpr const char* kSpoolmanPaExtraKey = "pressure_advance";

/// Spoolman filament extra field that names the OrcaSlicer preset the filament
/// is (its `filament_id`, e.g. "OFDSrzZ8"). The convention spoolman-lane-sync
/// and AFC read, and the one the Lane Status Surface draft names (§6).
inline constexpr const char* kSpoolmanOrcaIdExtraKey = "orca_filament_id";

/// Whether @p id can go out as a lane's OrcaSlicer `filament_id`: one token of ASCII
/// letters, digits, '_' and '-', with at least one letter, not starting with "GF".
/// An id of only digits is a Spoolman record id typed into the field, a space marks
/// a preset's display name, and "GF" is a Bambu catalog code only Orca's Bambu agent
/// translates; none of them names an installed preset on the Moonraker path.
inline bool is_usable_orca_filament_id(const std::string& id) {
    bool has_letter = false;
    for (const char c : id) {
        const bool letter = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z');
        const bool digit = c >= '0' && c <= '9';
        if (!letter && !digit && c != '_' && c != '-') {
            return false;
        }
        has_letter = has_letter || letter;
    }
    return has_letter && id.compare(0, 2, "GF") != 0;
}

// apply_spool_to_slot() writes a slot, out of line: its callers include ams_types.h.
struct SlotInfo;
} // namespace helix

/**
 * @brief Vendor information from Spoolman
 */
struct VendorInfo {
    int id = 0;       ///< Spoolman vendor ID
    std::string name; ///< Vendor name (e.g., "Hatchbox", "Polymaker")

    /**
     * @brief Get display name for the vendor
     */
    [[nodiscard]] std::string display_name() const {
        return name.empty() ? "Unknown Vendor" : name;
    }
};

/**
 * @brief Filament definition from Spoolman
 *
 * Represents a filament type (e.g., "Hatchbox PLA Red"). Multiple spools
 * can reference the same filament definition.
 */
struct FilamentInfo {
    int id = 0;              ///< Spoolman filament ID
    int vendor_id = 0;       ///< Associated vendor ID
    std::string vendor_name; ///< Vendor name (denormalized for display)
    std::string material;    ///< Material type (PLA, PETG, ABS, TPU, ASA, etc.)
    /// Spoolman's `filament.name` — the filament's own display name
    /// ("PLA Matte Charcoal", "PolyTerra Ambrosia Pink"). NOT a colour word:
    /// Spoolman has no colour-name field, only `color_hex`. Anything needing a
    /// human colour label derives it from the hex (`helix::describe_color`).
    std::string filament_name;
    std::string color_hex;             ///< Hex color code (e.g., "#1A1A2E")
    std::string multi_color_hexes;     ///< Comma-separated colours of a multi-colour filament
    std::string multi_color_direction; ///< "longitudinal" or "coaxial", empty for one color
    float density = 0;                 ///< Material density (g/cm³)
    float diameter = 1.75f;            ///< Filament diameter in mm
    float weight = 0;                  ///< Net weight per spool (g)
    float spool_weight = 0;            ///< Empty spool weight (g)
    int nozzle_temp_min = 0;           ///< Minimum nozzle temperature
    int nozzle_temp_max = 0;           ///< Maximum nozzle temperature
    int bed_temp_min = 0;              ///< Minimum bed temperature
    int bed_temp_max = 0;              ///< Maximum bed temperature

    /**
     * @brief Get display name combining vendor, filament name, and material
     *
     * Shares helix::compose_filament_label() with the AMS card so both surfaces
     * name the same filament the same way, and so neither repeats a vendor or
     * material the name already carries — "PLA Matte Charcoal" under vendor
     * Polymaker, material PLA renders "Polymaker PLA Matte Charcoal", not
     * "Polymaker PLA - PLA Matte Charcoal".
     */
    [[nodiscard]] std::string display_name() const {
        std::string result = helix::compose_filament_label(vendor_name, filament_name, material);
        return result.empty() ? "Unknown Filament" : result;
    }
};

/**
 * @brief Filament spool information from Spoolman, or from the printer's own spool registry
 */
struct SpoolInfo {
    int id = 0;            ///< The spool's id in its tracker; link() says which
    int filament_id = 0;   ///< Spoolman filament definition ID (for filament-level edits)
    int vendor_id = 0;     ///< Spoolman vendor ID (for vendor updates)
    bool archived = false; ///< Spoolman has put the spool away: it is no longer offered
    std::string vendor;    ///< Filament vendor (e.g., "Hatchbox", "Prusament")
    std::string material;  ///< Material type (e.g., "PLA", "PETG", "ABS", "TPU")
    /// Spoolman's `filament.name` — the filament's own display name
    /// ("PLA Matte Charcoal", "Ambrosia Pink"). NOT a color word: Spoolman itself
    /// has no color-name field, only `color_hex`. This is the
    /// field that maps onto SlotInfo::spool_name, never SlotInfo::color_name.
    std::string filament_name;
    /// The color's name ("Dark Blue") from an extra field on the spool or its filament
    /// (spoolman_detail::parse_extra_color_name), empty when there is none.
    std::string color_name;
    std::string color_hex;         ///< Hex color code (e.g., "#1A1A2E")
    std::string multi_color_hexes; ///< Comma-separated hex codes for multi-color filaments
                                   ///< (e.g., "#D4AF37,#C0C0C0,#B87333" for gold/silver/copper)
    /// Spoolman's multi_color_direction: "longitudinal" or "coaxial", empty for one color.
    std::string multi_color_direction;
    /// remaining_weight_g of a spool whose remaining weight is not known (a local spool
    /// with neither an initial nor a filament weight). A real remaining weight is never
    /// negative.
    static constexpr double kRemainingUnknown = -1.0;
    double remaining_weight_g = 0;      ///< Remaining filament weight in grams
    double remaining_length_m = 0;      ///< Remaining filament length in meters
    double spool_weight_g = 0;          ///< Empty spool weight in grams
    double initial_weight_g = 0;        ///< Initial filament weight when new
    double price = 0;                   ///< Spool price (user currency)
    double filament_price = 0;          ///< The filament's price, which Spoolman uses when the
                                        ///< spool has none of its own
    double filament_weight_g = 0;       ///< The filament's net weight per spool, 0 when unset
    double filament_spool_weight_g = 0; ///< The filament's empty spool weight, 0 when unset
    std::string lot_nr;                 ///< Lot/batch number
    std::string location;               ///< Physical storage location (max 64 chars)
    std::string comment;                ///< User notes/comment
    std::string last_used;              ///< ISO 8601 timestamp of last use (empty = never used)
    std::string registered;             ///< ISO 8601 creation timestamp from Spoolman

    // Temperature recommendations from filament database
    int nozzle_temp_min = 0;
    int nozzle_temp_max = 0;
    int nozzle_temp_recommended = 0;
    int bed_temp_min = 0;
    int bed_temp_max = 0;
    int bed_temp_recommended = 0;

    /// Pressure advance K saved on the filament (extra field
    /// kSpoolmanPaExtraKey), nullopt when none is saved.
    std::optional<float> pressure_advance;

    /// OrcaSlicer preset id saved on the filament (extra field
    /// kSpoolmanOrcaIdExtraKey), empty when none is saved or the saved one is
    /// not usable (is_usable_orca_filament_id).
    std::string orca_filament_id;

    /// The spool is the printer registry's (spool_registry::parse_record()), so `id` is not
    /// a Spoolman id.
    bool local_registry = false;

    /**
     * @brief Get remaining percentage
     * @return Percentage of filament remaining (0-100)
     */
    [[nodiscard]] double remaining_percent() const {
        if (initial_weight_g <= 0 || !remaining_known())
            return 0;
        return (remaining_weight_g / initial_weight_g) * 100.0;
    }

    /**
     * @brief Check if filament is running low
     * @param threshold_grams Warning threshold in grams
     * @return true if remaining weight is below threshold
     */
    [[nodiscard]] bool is_low(double threshold_grams = 100.0) const {
        return remaining_known() && remaining_weight_g < threshold_grams;
    }

    /// The link a lane holding this spool carries.
    [[nodiscard]] helix::LinkedSpool link() const {
        return local_registry ? helix::LinkedSpool::local(id) : helix::LinkedSpool::spoolman(id);
    }

    /// Whether remaining_weight_g states a weight; false for kRemainingUnknown.
    [[nodiscard]] bool remaining_known() const {
        return remaining_weight_g >= 0;
    }

    /**
     * @brief Check if this is a multi-color filament
     * @return true if multi_color_hexes contains color data
     */
    [[nodiscard]] bool is_multi_color() const {
        return !multi_color_hexes.empty();
    }

    /// A clear or see-through filament: its color_hex, or any of its
    /// multi_color_hexes, carries an alpha below FF.
    [[nodiscard]] bool is_translucent() const;

    /// What this spool cost: its own price, else its filament's, else 0.
    [[nodiscard]] double effective_price() const {
        return price > 0 ? price : filament_price;
    }

    /**
     * @brief Get display name combining vendor, filament name, and material
     *
     * Same composer as the AMS card (helix::compose_filament_label), so the
     * Spoolman list and the loaded-filament card agree on how a spool is named
     * and neither repeats a vendor or material that the filament name already
     * contains.
     */
    [[nodiscard]] std::string display_name() const {
        std::string name = helix::compose_filament_label(vendor, filament_name, material);
        return name.empty() ? "Unknown Spool" : name;
    }

    /// color_name, else the name of color_hex. Empty when the filament's name already says
    /// it (for the hex: says any color), or there is no single color to name.
    [[nodiscard]] std::string color_label() const;

    /// display_name() and color_label(), for telling spools of one filament apart in a
    /// list.
    [[nodiscard]] std::string list_name() const {
        const std::string color = color_label();
        return color.empty() ? display_name() : display_name() + " " + color;
    }

    /// The surface finish the material or filament name announces (silk, ...).
    [[nodiscard]] helix::FilamentFinish finish() const {
        const helix::FilamentFinish f = helix::filament_finish_of(material);
        return f != helix::FilamentFinish::None ? f : helix::filament_finish_of(filament_name);
    }
};

/**
 * @brief Filament usage record for history tracking
 */
struct FilamentUsageRecord {
    int spool_id = 0;
    double used_weight_g = 0;
    double used_length_m = 0;
    std::string print_filename;
    double timestamp = 0; ///< Unix timestamp
};

// Spool Filtering

/**
 * @brief Filter spools by a multi-term search query
 *
 * Each space-separated term must match somewhere in the spool's combined
 * searchable text (ID, vendor, material, filament_name, location). Case-insensitive.
 * Empty query returns all spools.
 *
 * @param spools Input spool list
 * @param query Space-separated search terms
 * @return Filtered spool list (copies matching spools)
 */
std::vector<SpoolInfo> filter_spools(const std::vector<SpoolInfo>& spools,
                                     const std::string& query);

/**
 * @brief The lowercase searchable blob filter_spools matches terms against
 *
 * Concatenates "#id vendor material filament_name location" and lowercases it.
 * Precompute it once per spool (see the searchables overload below) instead of
 * rebuilding it on every keystroke.
 */
std::string build_searchable_text(const SpoolInfo& spool);

/**
 * @brief filter_spools over prebuilt searchable text
 *
 * Same matching as the 2-arg form, but each spool's searchable string comes
 * from @p searchables (built once per inventory via build_searchable_text)
 * rather than being rebuilt per call. A @p searchables vector whose size does
 * not parallel @p spools is ignored (strings rebuilt inline, mismatch logged)
 * - so a stale cache degrades to the slow path, never to wrong results.
 * Equal-size-but-stale caches are not detectable here: keeping the two
 * vectors in step is the caller's coherence to maintain.
 */
std::vector<SpoolInfo> filter_spools(const std::vector<SpoolInfo>& spools, const std::string& query,
                                     const std::vector<std::string>& searchables);

/// Sentinel recency key for a spool carrying no parseable timestamp at all.
/// Sorts below every dated spool.
constexpr int64_t kSpoolRecencyNone = INT64_MIN;

/**
 * @brief Parse a Spoolman ISO 8601 timestamp to epoch seconds
 *
 * Accepts the shapes Spoolman emits across versions:
 *   - naive local:  "2026-07-19T12:34:56"
 *   - explicit UTC: "2026-07-19T12:34:56Z"
 *   - UTC offset:   "2026-07-19T12:34:56+02:00"
 * Fractional seconds ("...:56.123456") are accepted and truncated.
 *
 * Parsing rather than string-comparing matters because the recency key takes the
 * max of two timestamp fields: a "Z"-suffixed value and a "+02:00"-suffixed value
 * compare wrong lexically even though both are well-formed.
 *
 * @param ts Timestamp string (may be empty)
 * @return Epoch seconds, or std::nullopt if empty/unparseable
 */
std::optional<int64_t> parse_spool_timestamp(const std::string& ts);

/**
 * @brief Recency key for a spool: the later of last_used and registered
 *
 * A spool ranks by its most recent activity of EITHER kind, so a freshly added
 * never-used spool competes on its registration date and can outrank a spool
 * that was used a while ago. Never-used spools are NOT banished below used ones.
 *
 * @return Epoch seconds of the later timestamp, or kSpoolRecencyNone if the
 *         spool has neither a parseable last_used nor a parseable registered.
 */
int64_t spool_recency_key(const SpoolInfo& spool);

/**
 * @brief Sort spools in-place by recency, most recent activity first
 *
 * Single sort key, descending: max(last_used, registered). See spool_recency_key().
 * Spools with no usable timestamp sort last. Ties (including two undated spools)
 * break on higher id first, which is deterministic across refreshes so a re-fetch
 * cannot churn the list order.
 */
void sort_spools_by_recency(std::vector<SpoolInfo>& spools);

/**
 * @brief The material families of @p spools, in the list's own order
 *
 * The recents source for the spool editor's Material row. The input is the
 * recency-sorted spool list the Spoolman API returns (sort_spools_by_recency()
 * applied in the API layer), so first appearance IS most-recent-first; families
 * dedupe case-insensitively keeping the first spelling. Empty materials are
 * skipped. Pure: no fetch, no clock.
 */
// NAMESPACE_OK: sits beside sort_spools_by_recency at file scope
std::vector<std::string> recent_material_families(const std::vector<SpoolInfo>& spools);

/**
 * @brief The brands of @p spools, in the list's own order — see
 * recent_material_families().
 */
// NAMESPACE_OK: sits beside sort_spools_by_recency at file scope
std::vector<std::string> recent_brands(const std::vector<SpoolInfo>& spools);

namespace helix {
/// A spool price as its edit field shows it: two decimals, blank for none
/// (zero or the negative "unknown" sentinel).
inline std::string format_spool_price(double price) {
    if (price <= 0) {
        return {};
    }
    char buf[24];
    snprintf(buf, sizeof(buf), "%.2f", price);
    return buf;
}

/**
 * @brief A price for display, in Spoolman's configured currency
 *
 * @p currency is an ISO 4217 code ("EUR", "USD"). Codes with a symbol the
 * screen's fonts carry get the symbol in front ("$24.99", "€24.99"); any other
 * code follows the amount ("24.99 CHF"). Yen and won take no decimals. Empty
 * for no price (zero or negative) unless @p zero_is_amount, which shows zero
 * as an amount (a cost so far at the start of a print), and the bare amount
 * when no currency is known.
 */
std::string format_price_with_currency(double price, const std::string& currency,
                                       bool zero_is_amount = false);
} // namespace helix

// SpoolInfo → SlotInfo Conversion

// Spoolman keeps an 8-digit RRGGBBAA color as written.
inline bool SpoolInfo::is_translucent() const {
    if (helix::hex_color_is_translucent(color_hex)) {
        return true;
    }
    size_t start = 0;
    while (start < multi_color_hexes.size()) {
        const size_t comma = multi_color_hexes.find(',', start);
        const size_t end = comma == std::string::npos ? multi_color_hexes.size() : comma;
        if (helix::hex_color_is_translucent(multi_color_hexes.substr(start, end - start))) {
            return true;
        }
        start = end + 1;
    }
    return false;
}

namespace helix::ams {

/**
 * @brief What a tracker's spool record states about a filament's identity
 *
 * The one mapping from a spool record's fields onto the identity fields a slot
 * and a lane carry. apply_spool_to_slot() writes it onto a slot, and
 * SpoolmanManager::file_spool_on_lane() files it as a lane's Spoolman record,
 * so the two cannot disagree about which spool field means what.
 *
 * A field the record leaves empty or zero is not observed. A spool with no
 * vendor says nothing about a lane's brand, which is a different statement
 * from the brand being blank, so a weaker source's brand is left to stand. The
 * colour is observed only when the hex parses. The Orca preset id is the
 * exception: a linked record states it always, empty meaning "none", so an id
 * the user removes in Spoolman leaves the lane instead of outliving the link.
 *
 * Identity only: an unknown weight needs a different answer on a slot, which
 * has no "not observed", than on a lane, which does.
 */
inline helix::ams::Observation spool_identity_observation(const SpoolInfo& spool) {
    helix::ams::Observation stated(helix::ams::ObservationSource::Spoolman);
    if (const helix::LinkedSpool link = spool.link(); link.local_spool_id > 0) {
        stated.local_spool_id = link.local_spool_id;
    } else if (link.spoolman_id > 0) {
        stated.spoolman_id = link.spoolman_id;
    }
    if (spool.filament_id > 0) {
        stated.spoolman_filament_id = spool.filament_id;
    }
    if (spool.vendor_id > 0) {
        stated.spoolman_vendor_id = spool.vendor_id;
    }
    if (spool.id > 0) {
        stated.spoolman_orca_filament_id = spool.orca_filament_id;
    }
    if (!spool.vendor.empty()) {
        stated.brand = spool.vendor;
    }
    if (!spool.material.empty()) {
        stated.material = spool.material;
    }
    // Spoolman's filament name goes to spool_name, never to color_name.
    // spool_name means "a filament name" on every other writer (AFC's
    // filament_name, CFS's `name`, Snapmaker's RFID SUB_TYPE), and
    // docs/specs/filament_slots.md pins the lane_data field OrcaSlicer and
    // Happy Hare read as "distinct from vendor + material". A synthesized
    // "vendor material" would not survive the card either:
    // compose_filament_label() dedups the brand and the material back out,
    // leaving nothing behind.
    if (!spool.filament_name.empty()) {
        stated.spool_name = spool.filament_name;
    }
    if (!spool.color_hex.empty()) {
        uint32_t rgb = 0;
        if (helix::parse_hex_color(spool.color_hex.c_str(), rgb)) {
            stated.color_rgb = rgb;
        }
    }
    // A linked spool states its colors always: a list for a multi-color
    // filament (whose first color is its color when Spoolman keeps no
    // color_hex for it), empty for one color, so a list the user removes in
    // Spoolman leaves the lane.
    if (spool.id > 0) {
        stated.translucent = spool.is_translucent();
        stated.multi_color_hexes = spool.multi_color_hexes;
        stated.color_mode = spool.multi_color_hexes.empty()
                                ? std::string{}
                                : helix::color_mode::normalize(spool.multi_color_direction);
        if (!stated.color_rgb && !spool.multi_color_hexes.empty()) {
            const std::string first =
                spool.multi_color_hexes.substr(0, spool.multi_color_hexes.find(','));
            uint32_t rgb = 0;
            if (helix::parse_hex_color(first.c_str(), rgb)) {
                stated.color_rgb = rgb;
            }
        }
    }
    return stated;
}

} // namespace helix::ams

/**
 * @brief Apply SpoolInfo fields onto a SlotInfo
 *
 * Copies Spoolman spool data (identity, color, weight, temps) into a SlotInfo.
 * The caller provides the base SlotInfo (either a fresh one for external spool,
 * or an existing slot's info to merge into).
 *
 * This is the single writer for the "user linked a Spoolman spool" path — the
 * AMS picker, the QR scanner, the external-spool sync and the Spoolman panel
 * all route through it, so the label a linked slot renders does not depend on
 * which surface did the linking.
 *
 * @param info Target SlotInfo to populate
 * @param spool Source SpoolInfo from Spoolman
 */
void apply_spool_to_slot(helix::SlotInfo& info, const SpoolInfo& spool);

// Spoolman Callback Types

namespace helix {
/// Spool list callback
using SpoolListCallback = std::function<void(const std::vector<SpoolInfo>&)>;

/// Single spool callback (optional - empty if not found)
using SpoolCallback = std::function<void(const std::optional<SpoolInfo>&)>;

/// Filament usage history callback
using FilamentUsageCallback = std::function<void(const std::vector<FilamentUsageRecord>&)>;

/// Vendor list callback
using VendorListCallback = std::function<void(const std::vector<VendorInfo>&)>;

/// Filament list callback
using FilamentListCallback = std::function<void(const std::vector<FilamentInfo>&)>;

/**
 * @brief A filament from SpoolmanDB, Spoolman's external catalog
 *
 * Spoolman's ExternalFilament: catalog products, not server records, so the
 * id is the catalog's string key and the vendor is a manufacturer name.
 */
struct ExternalFilament {
    std::string id;           ///< Catalog key, e.g. "polymaker_pla_polylitepla_black_1000_175_n"
    std::string manufacturer; ///< e.g. "Polymaker"
    std::string name;         ///< e.g. "PolyLite PLA Black"
    std::string material;     ///< e.g. "PLA"
    std::string color_hex;    ///< Single colour, no '#'; empty for multi-colour
    std::vector<std::string> color_hexes; ///< Multi-colour filaments
    std::string multi_color_direction;    ///< "coaxial" or "longitudinal" with color_hexes
    float density = 0;                    ///< g/cm³
    float diameter = 0;                   ///< mm
    float weight = 0;                     ///< Net filament weight per spool (g)
    float spool_weight = 0;               ///< Empty spool weight (g), 0 when unknown
    int extruder_temp = 0;                ///< °C, 0 when unknown
    int bed_temp = 0;                     ///< °C, 0 when unknown
};

/// SpoolmanDB search results callback. By value, so the list parsed on the
/// network thread moves through to the UI thread without a copy.
using ExternalFilamentListCallback = std::function<void(std::vector<ExternalFilament>)>;

/// Single spool creation callback (returns the created spool)
using SpoolCreateCallback = std::function<void(const SpoolInfo&)>;

/// Single vendor creation callback (returns the created vendor)
using VendorCreateCallback = std::function<void(const VendorInfo&)>;

/// Single filament creation callback (returns the created filament)
using FilamentCreateCallback = std::function<void(const FilamentInfo&)>;
} // namespace helix
