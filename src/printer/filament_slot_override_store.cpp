// SPDX-License-Identifier: GPL-3.0-or-later
#include "filament_slot_override_store.h"

#include "ams_types.h"
#include "color_utils.h"
#include "core/text_io.h"
#include "filament_catalog.h"
#include "filament_color_mode.h"
#include "filament_database.h"
#include "filament_slot_override.h"
#include "filament_variants.h"
#include "i_moonraker_api.h"
#include "json_utils.h"
#include "lane_pressure_advance.h"
#include "lane_source_store.h"
#include "lane_translation.h"
#include "local_spool_ref.h"
#include "moonraker_error.h"
#include "spoolman_types.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <ctime>
#include <memory>
#include <mutex>
#include <optional>
#include <string_view>
#include <utility>

namespace helix::ams {

namespace {

/// helix_filament_id_source's value on a record whose `filament_id` is the
/// linked spool's own Orca id rather than the catalog pick's.
constexpr const char* kFilamentIdSourceSpoolman = "spoolman";
/// ...the linked spool being one of the printer's own registry.
constexpr const char* kFilamentIdSourceLocal = "local";
/// ...and on one whose `filament_id` is the material family's Generic preset,
/// standing in for a product no catalog entry or tracker names.
constexpr const char* kFilamentIdSourceGeneric = "generic";
/// The same when the spool's brand and name spell out one catalog product.
constexpr const char* kFilamentIdSourceName = "name";
/// helix_spool_link's value on a record whose spool an outside link set.
constexpr const char* kSpoolLinkAdopted = "adopted";

// Outer Moonraker DB key for a slot. NOTE the two styles have DIFFERENT bases:
//   Lane -> "lane<i+1>"  (1-based, AFC's convention; Happy Hare's own lane_data keys are 0-based)
//   Tool -> "T<i>"       (0-based, Orca/Mainsail tool convention)
// Both carry the SAME 0-based inner "lane" field (to_lane_data_record).
std::string format_lane_key(int slot_index, LaneKeyStyle style) {
    return record_lane_name(slot_index, style);
}

std::string format_iso8601(std::chrono::system_clock::time_point tp) {
    auto t = std::chrono::system_clock::to_time_t(tp);
    std::tm tm{};
    gmtime_r(&t, &tm);
    char buf[32];
    const size_t n = std::strftime(buf, sizeof(buf), "%Y-%m-%dT%H:%M:%SZ", &tm);
    return std::string(buf, n);
}

// Read `primary`, falling back to `alias` when primary is absent, JSON null or
// not a string. safe_string, because the shared namespace legitimately carries
// present-but-null values and .value() throws on them.
std::string string_with_alias(const nlohmann::json& j, const char* primary, const char* alias) {
    if (auto value = helix::json_util::read_field<std::string>(j, primary))
        return std::move(*value);
    return helix::json_util::safe_string(j, alias);
}

int int_with_alias(const nlohmann::json& j, const char* primary, const char* alias) {
    const int value = helix::json_util::safe_int(j, primary, 0);
    return value != 0 ? value : helix::json_util::safe_int(j, alias, 0);
}

/// @p value as JSON, or null when it is the "unknown" value.
nlohmann::json text_or_null(const std::string& value) {
    return value.empty() ? nlohmann::json(nullptr) : nlohmann::json(value);
}

nlohmann::json positive_or_null(int value) {
    return value > 0 ? nlohmann::json(value) : nlohmann::json(nullptr);
}

nlohmann::json weight_or_null(float grams) {
    return grams >= 0.0f ? nlohmann::json(grams) : nlohmann::json(nullptr);
}

/// @p value to @p decimals places as a double, or null when unset. Rounded as a double so a
/// float K of 0.032 is written as 0.032 and not 0.03200000151.
nlohmann::json rounded_or_null(std::optional<double> value, double scale) {
    return value.has_value() ? nlohmann::json(std::round(*value * scale) / scale)
                             : nlohmann::json(nullptr);
}

/// Whether the record's `spool_id` is its tag's SKU read as a number. ACEPRO's
/// lane sync has no Spoolman link: it copies an all-digit SKU into `spool_id`,
/// and always writes that SKU beside it, in a record with no writer.
bool spool_id_is_tag_sku(const nlohmann::json& j) {
    const std::string sku = helix::json_util::safe_string(j, "sku");
    return !sku.empty() && sku.find_first_not_of("0123456789") == std::string::npos &&
           helix::json_util::safe_string(j, "writer").empty() &&
           helix::text_io::parse_leading<int>(sku) ==
               helix::json_util::read_integer_field(j, "spool_id");
}

} // namespace

std::string record_lane_name(int slot_index, LaneKeyStyle style) {
    return style == LaneKeyStyle::Tool ? "T" + std::to_string(slot_index)
                                       : "lane" + std::to_string(slot_index + 1);
}

bool is_bypass_record(const nlohmann::json& record) {
    if (!record.is_object()) {
        return false;
    }
    // helix_external marks the bypass records 1.1 betas wrote.
    return helix::json_util::safe_string(record, "lane_name") == kBypassLaneName ||
           helix::json_util::safe_bool(record, "helix_external", false);
}

bool is_firmware_copy(const nlohmann::json& record) {
    return record.is_object() &&
           helix::json_util::safe_bool(record, "helix_firmware_copy", false) &&
           helix::json_util::safe_string(record, "writer") == kLaneDataWriter;
}

bool is_blank_own_record(const nlohmann::json& wire, const FilamentSlotOverride& record) {
    if (helix::json_util::safe_string(wire, "writer") != kLaneDataWriter) {
        return false;
    }
    // Compared as written, so any key that says something counts.
    FilamentSlotOverride blank;
    blank.loaded = record.loaded;
    blank.fingerprint = record.fingerprint;
    return to_lane_data_record(0, record) == to_lane_data_record(0, blank);
}

FilamentSlotOverride firmware_copy_record(const std::string& material,
                                          std::optional<uint32_t> color) {
    FilamentSlotOverride o;
    o.firmware_copy = true;
    o.loaded = true;
    o.material = material;
    if (color && is_declarable_color(*color)) {
        o.color_rgb = *color;
        o.color_set = true;
    }
    return o;
}

OrcaFilamentId orca_filament_id_for(const FilamentSlotOverride& o) {
    if (const LinkedSpool link = spool_link_of(o);
        link.any() && !o.spoolman_orca_filament_id.empty())
        return {o.spoolman_orca_filament_id,
                link.spoolman_id > 0 ? kFilamentIdSourceSpoolman : kFilamentIdSourceLocal};
    if (std::string orca = helix::printer::FilamentCatalog::orca_id_for(o.catalog_id);
        !orca.empty())
        return {std::move(orca), nullptr};
    // The same "Generic <family> @System" Orca's own
    // map_filament_type_to_generic_id targets.
    const std::string match =
        o.material.empty() ? std::string{} : filament::orca_match_type(o.material);
    if (o.catalog_id.empty()) {
        if (std::string named = helix::printer::FilamentCatalog::orca_id_for_name(
                o.brand, o.spool_name, o.material, match);
            !named.empty())
            return {std::move(named), kFilamentIdSourceName};
    }
    if (std::string generic =
            helix::printer::FilamentCatalog::generic_orca_id_for(o.material, match);
        !generic.empty())
        return {std::move(generic), kFilamentIdSourceGeneric, /*generic=*/true};
    return {};
}

nlohmann::json to_lane_data_record(int slot_index, const FilamentSlotOverride& o,
                                   LaneKeyStyle style) {
    helix::json_util::ObjectBuilder j;
    j.add("lss_version", kLaneDataLssVersion);
    j.add("writer", kLaneDataWriter);
    // A string: OrcaSlicer drops a numeric lane. 0-based whatever the key style.
    j.add("lane", std::to_string(slot_index));
    j.add("lane_name",
          o.external_mirror ? std::string(kBypassLaneName) : format_lane_key(slot_index, style));
    if (o.loaded.has_value()) {
        j.add("loaded", *o.loaded);
    } else {
        j.add("loaded", nullptr);
    }
    // Pure black is a colour; color_set, not the value, says whether there is one.
    if (o.color_set) {
        char buf[16];
        std::snprintf(buf, sizeof(buf), "#%06X", o.color_rgb & 0x00FFFFFFu);
        j.add("color", buf);
    } else {
        j.add("color", nullptr);
    }
    // Lane spec `colors` and `color_mode`: the list only for two or more
    // colors, and the mode beside it. "solid" only where a write knew the
    // count: a firmware mirror names a color, never how many the spool has.
    const std::vector<std::string> colors = split_colors(o.multi_color_hexes);
    if (o.color_set && colors.size() >= 2) {
        j.add_strings("colors", colors);
        j.add("color_mode", std::string(color_mode::to_spec(o.color_mode)));
    } else {
        j.add("colors", nullptr);
        if (o.color_set && o.colors_stated) {
            j.add("color_mode", std::string(color_mode::kSolid));
        } else {
            j.add("color_mode", nullptr);
        }
    }
    // `color` stays #RRGGBB, the form every reader of the record takes, so
    // translucency rides a key of its own.
    if (o.color_set && o.translucent.has_value())
        j.add("helix_translucent", *o.translucent);
    // Two strings: `material` the one OrcaSlicer matches a preset by, and
    // `filament_type` the precise one ("ASA-GF").
    j.add("material", text_or_null(filament::lane_record_material(o.material)));
    j.add("filament_type", text_or_null(o.material));
    j.add("vendor_name", text_or_null(o.brand));
    j.add("name", text_or_null(o.spool_name));
    // `spool_id` is Spoolman's alone; a registry spool is named by `spool`.
    const LinkedSpool link = spool_link_of(o);
    j.add("spool_id", positive_or_null(link.spoolman_id));
    if (link.local_spool_id > 0)
        j.add("spool", spool_registry::local_ref_json(link.local_spool_id));
    j.add("spoolman_filament_id", positive_or_null(o.spoolman_filament_id));
    // Orca reads filament_id and never vendor_name, and on a null id it picks
    // the first visible preset of the type, of any brand and any bed
    // temperature (orca_filament_id_for() says which id).
    OrcaFilamentId orca = orca_filament_id_for(o);
    if (orca.id.empty()) {
        j.add("filament_id", nullptr);
    } else {
        j.add("filament_id", orca.id);
    }
    if (orca.source != nullptr)
        j.add("helix_filament_id_source", orca.source);
    // Resolved at emit time, so a material change picks up fresh defaults.
    const ResolvedTemps temps = resolved_temps(o);
    j.add("bed_temp", positive_or_null(temps.bed_temp));
    j.add("nozzle_temp", positive_or_null(temps.nozzle_temp));
    j.add("remaining_weight_g", weight_or_null(o.remaining_weight_g));
    j.add("total_weight_g", weight_or_null(o.total_weight_g));
    const bool has_k =
        o.pressure_advance.has_value() && helix::lane_pa::valid_k(*o.pressure_advance);
    j.add("pressure_advance",
          rounded_or_null(has_k ? std::optional<double>(*o.pressure_advance) : std::nullopt, 1e4));
    j.add("pressure_advance_source",
          has_k ? text_or_null(o.pressure_advance_source) : nlohmann::json(nullptr));
    j.add("pressure_advance_nozzle_mm",
          has_k ? rounded_or_null(o.pressure_advance_nozzle_mm, 1e2) : nlohmann::json(nullptr));
    j.add("scan_time", nullptr);
    // HelixScreen's own keys. Omitted when empty, so a lane without them
    // squats no names in the shared namespace.
    if (!o.color_name.empty())
        j.add("helix_color_name", o.color_name);
    if (!o.catalog_id.empty())
        j.add("helix_catalog_id", o.catalog_id);
    if (!o.product_name.empty())
        j.add("helix_product_name", o.product_name);
    if (o.spoolman_vendor_id > 0)
        j.add("helix_spoolman_vendor_id", o.spoolman_vendor_id);
    if (!o.fingerprint.empty())
        j.add("helix_fingerprint", o.fingerprint);
    if (o.spool_link_adopted && o.spoolman_id > 0)
        j.add("helix_spool_link", kSpoolLinkAdopted);
    if (o.firmware_copy)
        j.add("helix_firmware_copy", true);
    if (o.cleared_over) {
        char buf[16];
        std::snprintf(buf, sizeof(buf), "#%06X", o.cleared_over->rgb & 0x00FFFFFFu);
        j.add("helix_cleared_over", helix::json_util::ObjectBuilder()
                                        .add("filament_type", o.cleared_over->material)
                                        .add("color", buf)
                                        .build());
    }
    return j.build();
}

std::optional<std::pair<int, FilamentSlotOverride>> from_lane_data_record(const nlohmann::json& j) {
    const auto* lane = helix::json_util::find_member(j, "lane");
    if (!lane)
        return std::nullopt;
    int slot_index = 0;
    if (lane->is_string()) {
        const auto parsed = helix::text_io::parse_leading<int>(lane->get<std::string>());
        if (!parsed) {
            return std::nullopt;
        }
        slot_index = *parsed;
    } else if (lane->is_number_integer()) {
        slot_index = lane->get<int>();
    } else {
        return std::nullopt;
    }
    // Matches OrcaSlicer: a negative lane is never a slot.
    if (slot_index < 0)
        return std::nullopt;

    FilamentSlotOverride o;
    if (const auto color_text = helix::json_util::read_field<std::string>(j, "color")) {
        const ColorReading color = read_lane_color(*color_text);
        if (color.kind == ColorReadingKind::Observed) {
            o.color_rgb = color.rgb;
            o.color_set = true;
            // Another writer's #RRGGBBAA color states its translucency.
            if (color.translucent)
                o.translucent = true;
        }
    }
    // An alpha below FF in the color is the newer statement: a third-party
    // writer that sets one never touches our key, so a stale false must not
    // outrank it.
    if (const auto translucent = helix::json_util::read_field<bool>(j, "helix_translucent");
        translucent && o.color_set && !o.translucent.value_or(false))
        o.translucent = *translucent;
    if (const auto* mode = helix::json_util::find_member(j, "color_mode");
        mode && mode->is_string()) {
        o.colors_stated = true;
    }
    if (const auto* colors = helix::json_util::find_member(j, "colors");
        colors && colors->is_array()) {
        std::string joined;
        size_t count = 0;
        helix::json_util::for_each_element(*colors, [&](const nlohmann::json& c) {
            if (!c.is_string()) {
                return;
            }
            const ColorReading color = read_lane_color(helix::json_util::as_string(c));
            if (color.kind != ColorReadingKind::Observed) {
                return;
            }
            char buf[16];
            std::snprintf(buf, sizeof(buf), "#%06X", color.rgb & 0x00FFFFFFu);
            joined += (joined.empty() ? "" : ",") + std::string(buf);
            ++count;
        });
        if (count >= 2) {
            o.multi_color_hexes = std::move(joined);
            o.color_mode = color_mode::normalize(helix::json_util::safe_string(j, "color_mode"));
        }
    }
    // The precise type first, then the legacy spelling, then the matchable one
    // another writer may be the only one to carry.
    o.material = string_with_alias(j, "filament_type", "helix_material");
    if (o.material.empty())
        o.material = helix::json_util::safe_string(j, "material");
    o.brand = string_with_alias(j, "vendor_name", "vendor");
    o.spool_name = string_with_alias(j, "name", "spool_name");
    LinkedSpool link = LinkedSpool::spoolman(
        spool_id_is_tag_sku(j) ? 0 : helix::json_util::safe_int(j, "spool_id", 0));
    if (!link.any()) {
        link = LinkedSpool::local(spool_registry::parse_local_ref(j).value_or(0));
    }
    o.bed_temp = helix::json_util::safe_int(j, "bed_temp", 0);
    o.nozzle_temp = helix::json_util::safe_int(j, "nozzle_temp", 0);
    o.spoolman_vendor_id = int_with_alias(j, "helix_spoolman_vendor_id", "spoolman_vendor_id");
    // A numeric filament_id is Spoolman's filament id (Happy Hare's usage, RFC
    // 0001 §7); a string one is Orca's.
    o.spoolman_filament_id =
        int_with_alias(j, "spoolman_filament_id", "helix_spoolman_filament_id");
    if (o.spoolman_filament_id <= 0)
        o.spoolman_filament_id =
            helix::json_util::read_integer_field(j, "filament_id").value_or(o.spoolman_filament_id);
    set_spool_link(o, link);
    // Only an id our own record says came from the linked spool: a catalog-derived
    // one is recomputed on emit, and another tool's `filament_id` is not ours.
    if (const std::string source = helix::json_util::safe_string(j, "helix_filament_id_source");
        source == kFilamentIdSourceSpoolman || source == kFilamentIdSourceLocal) {
        std::string orca = helix::json_util::safe_string(j, "filament_id");
        if (helix::is_usable_orca_filament_id(orca))
            o.spoolman_orca_filament_id = std::move(orca);
    }
    o.remaining_weight_g = helix::json_util::safe_float(j, "remaining_weight_g", -1.0f);
    o.total_weight_g = helix::json_util::safe_float(j, "total_weight_g", -1.0f);
    // A K outside what a lane may hold is no K, and takes its nozzle and source with it.
    if (const auto k = helix::json_util::read_field<double>(j, "pressure_advance");
        k && helix::lane_pa::valid_k(static_cast<float>(*k))) {
        o.pressure_advance = static_cast<float>(*k);
        o.pressure_advance_source = helix::json_util::safe_string(j, "pressure_advance_source");
        if (const auto nozzle =
                helix::json_util::read_field<double>(j, "pressure_advance_nozzle_mm");
            nozzle && *nozzle > 0.0)
            o.pressure_advance_nozzle_mm = *nozzle;
    }
    o.color_name = string_with_alias(j, "helix_color_name", "color_name");
    // A name describe_color() could give is a cache of the hex, possibly from
    // older naming: the display derives it afresh, and the next write omits it.
    if (o.color_set && helix::is_derived_color_name(o.color_name))
        o.color_name.clear();
    o.catalog_id = helix::json_util::safe_string(j, "helix_catalog_id");
    o.product_name = helix::json_util::safe_string(j, "helix_product_name");
    o.fingerprint = helix::json_util::safe_string(j, "helix_fingerprint");
    o.external_mirror = is_bypass_record(j);
    o.spool_link_adopted = o.spoolman_id > 0 && helix::json_util::safe_string(
                                                    j, "helix_spool_link") == kSpoolLinkAdopted;
    if (const auto loaded = helix::json_util::read_field<bool>(j, "loaded"))
        o.loaded = *loaded;
    if (const auto* cleared = helix::json_util::find_object(j, "helix_cleared_over")) {
        const std::string material = helix::json_util::safe_string(*cleared, "filament_type");
        const ColorReading color =
            read_lane_color(helix::json_util::safe_string(*cleared, "color"));
        if (!material.empty() && color.kind == ColorReadingKind::Observed)
            o.cleared_over = FilamentSlotOverride::FirmwarePair{material, color.rgb};
    }
    return std::make_pair(slot_index, o);
}

FilamentSlotOverride extras_only(const FilamentSlotOverride& o, ExtrasFields fields) {
    // No firmware holds the bypass spool, so its record keeps everything.
    if (o.external_mirror)
        return o;
    FilamentSlotOverride kept;
    if (fields.remaining_weight) {
        kept.remaining_weight_g = o.remaining_weight_g;
    }
    if (fields.brand) {
        kept.brand = o.brand;
    }
    if (fields.spool_name) {
        kept.spool_name = o.spool_name;
    }
    kept.color_name = o.color_name;
    kept.catalog_id = o.catalog_id;
    kept.product_name = o.product_name;
    if (fields.total_weight) {
        kept.total_weight_g = o.total_weight_g;
    }
    // No firmware holds a lane's K, so the extras namespace is its only home.
    kept.pressure_advance = o.pressure_advance;
    kept.pressure_advance_nozzle_mm = o.pressure_advance_nozzle_mm;
    kept.pressure_advance_source = o.pressure_advance_source;
    kept.fingerprint = o.fingerprint;
    if (fields.spoolman_link) {
        set_spool_link(kept, spool_link_of(o));
        kept.spoolman_filament_id = o.spoolman_filament_id;
        kept.spoolman_vendor_id = o.spoolman_vendor_id;
        kept.spoolman_orca_filament_id = o.spoolman_orca_filament_id;
        kept.spool_link_adopted = o.spool_link_adopted;
    } else {
        kept.local_spool_id = spool_link_of(o).local_spool_id;
    }
    return kept;
}

bool written_by_another_producer(const nlohmann::json& wire) {
    const std::string writer = helix::json_util::safe_string(wire, "writer");
    return !writer.empty() && writer != kLaneDataWriter;
}

bool written_by_helixscreen(const nlohmann::json& wire) {
    if (helix::json_util::safe_string(wire, "writer") == kLaneDataWriter) {
        return true;
    }
    if (!wire.is_object()) {
        return false;
    }
    bool helix_key = false;
    helix::json_util::for_each_member(wire, [&](const std::string& key, const nlohmann::json&) {
        helix_key = helix_key || key.rfind("helix_", 0) == 0;
    });
    return helix_key;
}

std::unordered_map<int, LaneDataRecord>
parse_namespace_document(const nlohmann::json& namespace_doc, LaneKeyStyle key_style,
                         const std::string& log_tag, FirmwareCopies* copies) {
    std::unordered_map<int, LaneDataRecord> records;
    if (!namespace_doc.is_object())
        return records;

    // The outer key is advisory; the inner "lane" field is the only gate. Two
    // records naming one slot: a record under our canonical key beats one that
    // is not, otherwise the incumbent stays, so the outcome does not depend on
    // iteration order.
    std::unordered_map<int, bool> canonical_seen;
    helix::json_util::for_each_member(
        namespace_doc, [&](const std::string& key, const nlohmann::json& value) {
            if (!value.is_object())
                return;
            const auto parsed = from_lane_data_record(value);
            if (!parsed) {
                spdlog::debug("[FilamentSlotOverrideStore:{}] unreadable record under {}", log_tag,
                              key);
                return;
            }
            const int idx = parsed->first;
            if (is_firmware_copy(value)) {
                if (copies)
                    (*copies)[idx] = value;
                return;
            }
            const bool canonical = key == format_lane_key(idx, key_style) || key == kBypassLaneName;
            auto seen = canonical_seen.find(idx);
            if (seen == canonical_seen.end() || (canonical && !seen->second)) {
                if (seen != canonical_seen.end()) {
                    spdlog::warn("[FilamentSlotOverrideStore:{}] two records name slot {}; taking "
                                 "the one under {}",
                                 log_tag, idx, key);
                }
                records[idx] = LaneDataRecord{parsed->second, value, key};
                canonical_seen[idx] = canonical;
            }
        });
    return records;
}

namespace {

constexpr std::string_view kNamedKeyPrefix = "name:";

/// The key of @p lane's record. Moonraker reads a dot in a key as a path.
std::string named_lane_key(const std::string& lane) {
    std::string key(kNamedKeyPrefix);
    for (const char c : lane) {
        if (c == '.') {
            key += "%2E";
        } else if (c == '%') {
            key += "%25";
        } else {
            key += c;
        }
    }
    return key;
}

std::string named_record_key(const NamedLanes& lanes, int slot_index) {
    if (slot_index == kNamedBypassIndex) {
        return kBypassLaneName;
    }
    return slot_index >= 0 && slot_index < static_cast<int>(lanes.by_slot.size())
               ? named_lane_key(lanes.by_slot[static_cast<size_t>(slot_index)])
               : std::string();
}

/// Delete @p keys one after the other, then call @p done with the first failure, if any. A key
/// already gone is no failure.
void delete_keys(IMoonrakerAPI* api, const std::string& ns, std::vector<std::string> keys,
                 std::optional<MoonrakerError> failure,
                 const helix::SharedCallback<void(const std::optional<MoonrakerError>&)>& done) {
    if (keys.empty()) {
        done(failure);
        return;
    }
    const std::string key = std::move(keys.back());
    keys.pop_back();
    api->database_delete_item(
        ns, key, [api, ns, keys, failure, done]() { delete_keys(api, ns, keys, failure, done); },
        [api, ns, keys, failure, done](const MoonrakerError& err) {
            const bool keep = failure.has_value() || err.is_not_found();
            delete_keys(api, ns, keys, keep ? failure : std::optional<MoonrakerError>(err), done);
        });
}

} // namespace

std::unordered_map<int, LaneDataRecord> parse_named_records(const nlohmann::json& namespace_doc,
                                                            const NamedLanes& lanes,
                                                            const std::string& log_tag) {
    std::unordered_map<int, LaneDataRecord> records;
    std::unordered_map<std::string, int> slot_of_key;
    std::unordered_map<std::string, int> slot_of_name;
    for (int i = 0; i < static_cast<int>(lanes.by_slot.size()); ++i) {
        slot_of_key[named_record_key(lanes, i)] = i;
        slot_of_name[lanes.by_slot[static_cast<size_t>(i)]] = i;
    }
    std::vector<std::pair<std::string, const nlohmann::json*>> named_records;
    helix::json_util::for_each_member(namespace_doc,
                                      [&](const std::string& key, const nlohmann::json& value) {
                                          if (key.rfind(kNamedKeyPrefix, 0) == 0) {
                                              named_records.emplace_back(key, &value);
                                          }
                                      });
    std::vector<int> cut_short;
    const auto slot_with_key = [&](const std::string& key) {
        const auto named = slot_of_key.find(key);
        return named != slot_of_key.end() ? named->second : -1;
    };
    const auto written = [](const nlohmann::json& wire) {
        return helix::json_util::safe_string(wire, "scan_time");
    };
    helix::json_util::for_each_member(
        namespace_doc, [&](const std::string& key, const nlohmann::json& value) {
            if (!value.is_object() || is_firmware_copy(value)) {
                return;
            }
            const auto parsed = from_lane_data_record(value);
            if (!parsed) {
                spdlog::debug("[FilamentSlotOverrideStore:{}] unreadable record under {}", log_tag,
                              key);
                return;
            }
            int slot = -1;
            bool numbered = false;
            const auto moved_to =
                std::find_if(named_records.begin(), named_records.end(), [&](const auto& named) {
                    return named.first != key && *named.second == value;
                });
            if (is_bypass_record(value)) {
                slot = kNamedBypassIndex;
                numbered = key != kBypassLaneName;
            } else if (key.rfind(kNamedKeyPrefix, 0) == 0) {
                slot = slot_with_key(key);
            } else if (moved_to != named_records.end()) {
                numbered = true;
                slot = slot_with_key(moved_to->first);
            } else if (parsed->first < static_cast<int>(lanes.by_number.size())) {
                numbered = true;
                const auto named =
                    slot_of_name.find(lanes.by_number[static_cast<size_t>(parsed->first)]);
                slot = named != slot_of_name.end() ? named->second : -1;
            }
            if (slot < 0) {
                return;
            }
            LaneDataRecord& entry = records[slot];
            // The named one takes a tie: an interrupted move leaves two equal records.
            const bool wins =
                entry.wire.is_null() || (numbered ? written(value) > written(entry.wire)
                                                  : written(value) >= written(entry.wire));
            if (numbered) {
                entry.numbered_keys.push_back(key);
            }
            if (numbered && moved_to != named_records.end()) {
                cut_short.push_back(slot);
            }
            if (wins) {
                entry.move_due = numbered;
                entry.record = parsed->second;
                entry.wire = value;
                entry.key = key;
            }
        });
    for (const int slot : cut_short) {
        records[slot].move_due = true;
    }
    return records;
}

ResolvedTemps resolved_temps(const FilamentSlotOverride& o) {
    ResolvedTemps r{o.bed_temp, o.nozzle_temp};
    if ((r.bed_temp == 0 || r.nozzle_temp == 0) && !o.material.empty()) {
        if (auto mat = filament::find_material(o.material)) {
            if (r.bed_temp == 0)
                r.bed_temp = mat->bed_temp;
            if (r.nozzle_temp == 0)
                r.nozzle_temp = mat->nozzle_recommended();
        }
    }
    return r;
}

void populate_temps_from_slot_info(FilamentSlotOverride& ovr, const SlotInfo& info) {
    ovr.bed_temp = info.bed_temp;
    ovr.nozzle_temp = info.nozzle_print_temp();
}

FilamentSlotOverride user_override_from_slot_info(const SlotInfo& edited,
                                                  const std::string& material,
                                                  const FilamentSlotOverride* prior) {
    FilamentSlotOverride ovr;
    ovr.brand = edited.brand;
    ovr.spool_name = edited.spool_name;
    ovr.spoolman_filament_id = edited.spoolman_filament_id;
    ovr.spoolman_vendor_id = edited.spoolman_vendor_id;
    set_spool_link(ovr, spool_link_of(edited));
    ovr.spoolman_orca_filament_id = edited.spoolman_orca_filament_id;
    ovr.remaining_weight_g = edited.remaining_weight_g;
    ovr.total_weight_g = edited.total_weight_g;
    ovr.pressure_advance = edited.pressure_advance;
    ovr.pressure_advance_nozzle_mm = edited.pressure_advance_nozzle_mm;
    ovr.pressure_advance_source = edited.pressure_advance_source;
    ovr.color_name = edited.color_name;
    // A linked spool owns its material, so a linked record keeps the spool's
    // spelling; a backend's normalized spelling is for firmware.
    ovr.material = has_tracked_spool(edited) ? edited.material : material;
    ovr.catalog_id = edited.catalog_id;
    ovr.product_name = edited.product_name;
    if (is_declarable_color(edited.color_rgb)) {
        ovr.color_rgb = edited.color_rgb;
        ovr.color_set = true;
        // Written beside the color as `color_mode`, so the edit states its count.
        ovr.colors_stated = true;
        ovr.translucent = edited.translucent;
        StoredColors colors = stored_colors(edited);
        ovr.multi_color_hexes = std::move(colors.multi_color_hexes);
        ovr.color_mode = std::move(colors.color_mode);
    }
    ovr.loaded = slot_status_reports_filament(edited.status);
    populate_temps_from_slot_info(ovr, edited);
    // Bookkeeping, not an editable value, so a rebuilt record inherits it.
    ovr.fingerprint = prior != nullptr ? prior->fingerprint : std::string{};
    // An edit that keeps an adopted spool keeps it adopted; picking a spool
    // makes it the user's.
    ovr.spool_link_adopted = prior != nullptr && prior->spool_link_adopted &&
                             spool_link_of(*prior) == spool_link_of(edited);
    return ovr;
}

FilamentSlotOverride user_override_from_slot_info(const SlotInfo& edited,
                                                  const FilamentSlotOverride* prior) {
    return user_override_from_slot_info(edited, edited.material, prior);
}

FilamentSlotOverride& stage_user_override(std::unordered_map<int, FilamentSlotOverride>& overrides,
                                          int slot_index, const SlotInfo& edited,
                                          const std::string& material) {
    const auto existing = overrides.find(slot_index);
    FilamentSlotOverride rebuilt = user_override_from_slot_info(
        edited, material, existing == overrides.end() ? nullptr : &existing->second);
    FilamentSlotOverride& staged = overrides[slot_index];
    staged = std::move(rebuilt);
    return staged;
}

FilamentSlotOverride& stage_user_override(std::unordered_map<int, FilamentSlotOverride>& overrides,
                                          int slot_index, const SlotInfo& edited) {
    return stage_user_override(overrides, slot_index, edited, edited.material);
}

FilamentSlotOverride&
stage_weight_override(std::unordered_map<int, FilamentSlotOverride>& overrides, int slot_index,
                      float remaining_weight_g, float total_weight_g) {
    FilamentSlotOverride& staged = overrides[slot_index];
    staged.remaining_weight_g = remaining_weight_g;
    if (total_weight_g >= 0.0f) {
        staged.total_weight_g = total_weight_g;
    }
    return staged;
}

FilamentSlotOverrideStore::FilamentSlotOverrideStore(IMoonrakerAPI* api, std::string backend_id,
                                                     LaneKeyStyle key_style, std::string ns,
                                                     std::chrono::milliseconds load_timeout)
    : api_(api), backend_id_(std::move(backend_id)), key_style_(key_style),
      namespace_(std::move(ns)), load_timeout_(load_timeout) {}

void FilamentSlotOverrideStore::reload_async(ReloadCallback cb,
                                             helix::SharedCallback<void()> on_failure) {
    if (!cb) {
        return;
    }
    if (!api_) {
        if (on_failure) {
            on_failure();
        }
        return;
    }
    // Everything the callbacks read is carried by value: the store can be gone
    // before Moonraker's request tracker fires its error timeout.
    const LaneKeyStyle style = key_style_;
    const std::string id = backend_id_;
    const std::string ns = namespace_;
    const bool extras = holds_extras_only();
    ExtrasFields fields;
    std::shared_ptr<const NamedLanes> lanes;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        fields = extras_fields_;
        lanes = lanes_;
    }
    const auto narrowed = [extras, fields](std::unordered_map<int, LaneDataRecord> records) {
        if (extras) {
            for (auto& [slot, entry] : records) {
                entry.record = extras_only(entry.record, fields);
            }
        }
        return records;
    };
    api_->database_get_namespace(
        namespace_,
        [style, id, cb, on_failure, narrowed, lanes](const nlohmann::json& value) {
            if (!value.is_object()) {
                if (on_failure) {
                    on_failure();
                }
                return;
            }
            FirmwareCopies copies;
            auto records = narrowed(lanes ? parse_named_records(value, *lanes, id)
                                          : parse_namespace_document(value, style, id, &copies));
            cb(std::move(records), std::move(copies));
        },
        [id, ns, cb, on_failure](const MoonrakerError& err) {
            // A namespace nothing has written yet is empty, not unreachable.
            if (err.is_not_found()) {
                cb({}, {});
                return;
            }
            spdlog::debug("[FilamentSlotOverrideStore:{}] read of {} failed: {}", id, ns,
                          err.message);
            if (on_failure) {
                on_failure();
            }
        });
}

void FilamentSlotOverrideStore::adopt_read(const std::unordered_map<int, LaneDataRecord>& records) {
    std::lock_guard<std::mutex> lock(mutex_);
    read_adopted_ = true;
    std::lock_guard<std::mutex> held(clock_->mutex);
    clock_->held.clear();
    clock_->keys.clear();
    clock_->numbered.clear();
    clock_->move_due.clear();
    for (const auto& [slot, entry] : records) {
        clock_->held[slot] = entry.wire;
        if (!entry.numbered_keys.empty()) {
            clock_->numbered[slot] = entry.numbered_keys;
        }
        if (entry.move_due) {
            clock_->move_due.insert(slot);
        }
        if (!entry.key.empty()) {
            clock_->keys[slot] = entry.key;
        }
    }
}

void FilamentSlotOverrideStore::name_lanes(NamedLanes lanes) {
    std::lock_guard<std::mutex> lock(mutex_);
    lanes_ = std::make_shared<const NamedLanes>(std::move(lanes));
    ++lanes_named_;
}

void FilamentSlotOverrideStore::migrate_numbered_records() {
    std::vector<std::pair<int, nlohmann::json>> moving;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        std::lock_guard<std::mutex> held(clock_->mutex);
        for (const int slot : clock_->move_due) {
            if (migrated_.insert(slot).second) {
                moving.emplace_back(slot, clock_->held[slot]);
            }
        }
    }
    for (auto& [slot, record] : moving) {
        spdlog::info("[FilamentSlotOverrideStore:{}] moving the record of slot {} to its lane's "
                     "name",
                     backend_id_, slot);
        write_record(slot, std::move(record), WriteCause::User, nullptr);
    }
}

FilamentSlotOverrideStore::ReadTicket FilamentSlotOverrideStore::read_ticket() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return ReadTicket{clock_->landed.load(), clock_->in_flight.load() == 0, lanes_named_};
}

bool FilamentSlotOverrideStore::read_still_current(const ReadTicket& ticket) const {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (ticket.lanes_named != lanes_named_) {
            return false;
        }
    }
    return ticket.no_write_in_flight && clock_->in_flight.load() == 0 &&
           clock_->landed.load() == ticket.writes_landed;
}

bool FilamentSlotOverrideStore::write_in_flight() const {
    return clock_->in_flight.load() != 0;
}

std::string FilamentSlotOverrideStore::write_gate(int slot_index) const {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (read_required_ && !read_adopted_) {
            return "the lane records have not been read yet";
        }
    }
    return writer_refusal(slot_index);
}

std::string FilamentSlotOverrideStore::writer_refusal(int slot_index) const {
    std::lock_guard<std::mutex> held(clock_->mutex);
    const auto it = clock_->held.find(slot_index);
    const std::string writer = it == clock_->held.end()
                                   ? std::string{}
                                   : helix::json_util::safe_string(it->second, "writer");
    if (writer.empty() || writer == kLaneDataWriter) {
        return {};
    }
    return fmt::format("lane {} in {} is written by {}", slot_index, namespace_, writer);
}

void FilamentSlotOverrideStore::save_async(int slot_index, const FilamentSlotOverride& ovr,
                                           SaveCallback cb, WriteCause cause) {
    ExtrasFields fields;
    std::shared_ptr<const NamedLanes> lanes;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        fields = extras_fields_;
        lanes = lanes_;
    }
    // An older HelixScreen goes by the number, and has the bypass record one past the lanes.
    const int number = lanes && slot_index == kNamedBypassIndex
                           ? static_cast<int>(lanes->by_slot.size())
                           : slot_index;
    nlohmann::json record = to_lane_data_record(
        number, holds_extras_only() ? extras_only(ovr, fields) : ovr, key_style_);
    if (lanes && !ovr.external_mirror && slot_index >= 0 &&
        slot_index < static_cast<int>(lanes->by_slot.size())) {
        record["lane_name"] = lanes->by_slot[static_cast<size_t>(slot_index)];
    }
    record["scan_time"] = format_iso8601(std::chrono::system_clock::now());
    write_record(slot_index, std::move(record), cause, std::move(cb));
}

void FilamentSlotOverrideStore::clear_async(int slot_index, SaveCallback cb, WriteCause cause) {
    write_record(slot_index, nullptr, cause, std::move(cb));
}

namespace {

/// Keep the keys another tool put in @p was, such as a tag reader's tag id, in the record that
/// replaces it. They describe the spool, so another spool drops them, and so does one without a
/// Spoolman id, where nothing says that it is still the same. Keys our own reader takes stay out:
/// an old one would bring back a value the new record left blank.
void carry_foreign_keys(const nlohmann::json& was, nlohmann::json& record) {
    const int spool = helix::json_util::safe_int(was, "spool_id", 0);
    if (!record.is_object() || spool <= 0 ||
        spool != helix::json_util::safe_int(record, "spool_id", 0)) {
        return;
    }
    static constexpr std::array<std::string_view, 5> kReadOnly = {
        "spool", "vendor", "spool_name", "color_name", "spoolman_vendor_id"};
    for (const auto& [name, value] : was.items()) {
        const bool ours = name.rfind("helix_", 0) == 0 ||
                          std::find(kReadOnly.begin(), kReadOnly.end(), name) != kReadOnly.end();
        if (!ours && !record.contains(name)) {
            record[name] = value;
        }
    }
}

} // namespace

void FilamentSlotOverrideStore::write_record(int slot_index, nlohmann::json record,
                                             WriteCause cause, SaveCallback cb) {
    if (!api_) {
        if (cb)
            cb(false, "no API");
        return;
    }
    if (slot_index < 0) {
        if (cb)
            cb(false, "invalid slot_index");
        return;
    }
    const char* what = record.is_null() ? "clear" : "save";
    if (std::string refusal = write_gate(slot_index); !refusal.empty()) {
        spdlog::warn("[FilamentSlotOverrideStore:{}] {} refused: {}", backend_id_, what, refusal);
        if (cb)
            cb(false, refusal);
        if (on_write_failed_)
            on_write_failed_(slot_index);
        return;
    }
    // One key per slot: no read-modify-write, so edits on different slots
    // cannot race. Callbacks carry copies only; the store may be gone first.
    std::string key = format_lane_key(slot_index, key_style_);
    bool named = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (lanes_) {
            named = true;
            key = named_record_key(*lanes_, slot_index);
        }
    }
    if (key.empty()) {
        if (cb)
            cb(false, "no lane has this slot");
        return;
    }
    std::vector<std::string> numbered;
    ++clock_->in_flight;
    std::uint64_t turn = 0;
    {
        std::lock_guard<std::mutex> held(clock_->mutex);
        turn = ++clock_->turns[slot_index];
        if (const auto read = clock_->keys.find(slot_index); !named && read != clock_->keys.end()) {
            key = read->second;
        }
        if (const auto old = clock_->numbered.find(slot_index); old != clock_->numbered.end()) {
            numbered = old->second;
        }
        if (const auto was = clock_->held.find(slot_index); was != clock_->held.end()) {
            carry_foreign_keys(was->second, record);
        }
    }
    // The write is over, landed or not needed: the owner reads what is there now.
    auto settled = [cb, on_written = on_written_, clock = clock_]() {
        --clock->in_flight;
        ++clock->landed;
        if (on_written)
            on_written();
        if (cb)
            cb(true, "");
    };
    auto failed = [cb, id = backend_id_, key, what, slot_index, on_failed = on_write_failed_,
                   clock = clock_](const MoonrakerError& err) {
        --clock->in_flight;
        ++clock->landed;
        spdlog::warn("[FilamentSlotOverrideStore:{}] {} failed for key {}: {}", id, what, key,
                     err.message);
        if (cb)
            cb(false, err.message);
        if (on_failed)
            on_failed(slot_index);
    };
    auto send = [api = api_, ns = namespace_, key, record, slot_index, clock = clock_, settled,
                 failed, named, numbered]() {
        auto landed = [clock, slot_index, record, key, settled]() {
            {
                std::lock_guard<std::mutex> held(clock->mutex);
                clock->numbered.erase(slot_index);
                if (!record.is_null()) {
                    clock->keys[slot_index] = key;
                }
            }
            {
                std::lock_guard<std::mutex> held(clock->mutex);
                if (record.is_null()) {
                    clock->held.erase(slot_index);
                    clock->keys.erase(slot_index);
                } else {
                    clock->held[slot_index] = record;
                }
            }
            settled();
        };
        // A record under the lane's number goes with the one under its name. On a clear it goes
        // first and on a save last, so one that stops halfway never brings an old record back or
        // loses one.
        if (named && record.is_null()) {
            std::vector<std::string> keys = numbered;
            keys.insert(keys.begin(), key);
            delete_keys(api, ns, std::move(keys), std::nullopt,
                        [landed, failed](const std::optional<MoonrakerError>& failure) {
                            if (failure) {
                                failed(*failure);
                            } else {
                                landed();
                            }
                        });
        } else if (!numbered.empty()) {
            api->database_post_item(
                ns, key, record,
                [api, ns, numbered, landed]() {
                    delete_keys(api, ns, numbered, std::nullopt,
                                [landed](const std::optional<MoonrakerError>&) { landed(); });
                },
                failed);
        } else if (record.is_null()) {
            api->database_delete_item(ns, key, landed, failed);
        } else {
            api->database_post_item(ns, key, record, landed, failed);
        }
    };
    bool read_adopted = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        read_adopted = read_adopted_;
    }
    if (cause == WriteCause::User || !read_adopted) {
        std::lock_guard<std::recursive_mutex> order(clock_->send_order);
        send();
        return;
    }

    auto send_if_unchanged = [clock = clock_, slot_index, turn, id = backend_id_, key, what, send,
                              settled](const nlohmann::json& now) {
        // Held until the write is out, so one of the user's begun meanwhile goes after it.
        std::unique_lock<std::recursive_mutex> order(clock->send_order);
        bool unchanged = false;
        bool superseded = false;
        {
            std::lock_guard<std::mutex> held(clock->mutex);
            const auto it = clock->held.find(slot_index);
            unchanged = it == clock->held.end() ? now.is_null() : now == it->second;
            superseded = clock->turns[slot_index] != turn;
        }
        if (unchanged && !superseded) {
            send();
            return;
        }
        order.unlock();
        if (!superseded) {
            spdlog::info("[FilamentSlotOverrideStore:{}] {} of {} dropped: another client has "
                         "written the record since",
                         id, what, key);
        }
        settled();
    };
    api_->database_get_item(namespace_, key, send_if_unchanged,
                            [send_if_unchanged, failed](const MoonrakerError& err) {
                                if (err.is_not_found()) {
                                    send_if_unchanged(nullptr);
                                } else {
                                    failed(err);
                                }
                            });
}

// Seated-lane persistence

void FilamentSlotOverrideStore::save_key_async(const std::string& key, nlohmann::json value,
                                               SaveCallback cb) {
    if (!api_) {
        if (cb)
            cb(false, "no API");
        return;
    }
    // Lifetime safety mirrors save_async: Moonraker's request tracker can fire
    // the error callback ~60s after this returns, well after the store may have
    // been destroyed. Value-capture only; no `this`.
    const std::string backend_id_copy = backend_id_;
    api_->database_post_item(
        kHelixKeysNamespace, key, std::move(value),
        [cb]() {
            if (cb)
                cb(true, "");
        },
        [cb, backend_id_copy, key](const MoonrakerError& err) {
            spdlog::warn("[FilamentSlotOverrideStore:{}] save {} failed: {}", backend_id_copy, key,
                         err.message);
            if (cb)
                cb(false, err.message);
        });
}

void FilamentSlotOverrideStore::clear_key_async(const std::string& key, SaveCallback cb) {
    if (!api_) {
        if (cb)
            cb(false, "no API");
        return;
    }
    // Value-capture only; no `this` (see save_key_async).
    const std::string backend_id_copy = backend_id_;
    api_->database_delete_item(
        kHelixKeysNamespace, key,
        [cb]() {
            if (cb)
                cb(true, "");
        },
        [cb, backend_id_copy, key](const MoonrakerError& err) {
            // A key already gone is the clear's goal.
            if (err.is_not_found()) {
                if (cb)
                    cb(true, "");
                return;
            }
            spdlog::warn("[FilamentSlotOverrideStore:{}] clear {} failed: {}", backend_id_copy, key,
                         err.message);
            if (cb)
                cb(false, err.message);
        });
}

void FilamentSlotOverrideStore::save_seated_slot_async(int slot_index, SaveCallback cb) {
    // Reject negative indices symmetrically with save_async — a negative seated
    // index is never a valid lane. "Nothing seated" goes through
    // clear_seated_slot_async, not a sentinel index.
    if (api_ && slot_index < 0) {
        if (cb)
            cb(false, "invalid slot_index");
        return;
    }
    save_key_async(backend_id_ + "_seated", nlohmann::json(slot_index), std::move(cb));
}

void FilamentSlotOverrideStore::clear_seated_slot_async(SaveCallback cb) {
    clear_key_async(backend_id_ + "_seated", std::move(cb));
}

void FilamentSlotOverrideStore::load_key_async(const std::string& key,
                                               std::function<void(nlohmann::json)> cb,
                                               helix::SharedCallback<void()> on_failure) {
    if (!api_ || !cb) {
        return;
    }
    const std::string backend_id_copy = backend_id_;
    api_->database_get_item(
        kHelixKeysNamespace, key, [cb](const nlohmann::json& value) { cb(value); },
        [cb, on_failure, backend_id_copy, key](const MoonrakerError& err) {
            if (err.is_not_found()) {
                cb(nullptr);
                return;
            }
            spdlog::debug("[FilamentSlotOverrideStore:{}] read of {} failed: {}", backend_id_copy,
                          key, err.message);
            if (on_failure) {
                on_failure();
            }
        });
}

std::optional<nlohmann::json> FilamentSlotOverrideStore::get_item_blocking(const std::string& ns,
                                                                           const std::string& key) {
    // A callback firing after our local timeout must not touch a freed stack
    // frame, so the state is heap-owned and captured by value into the lambdas.
    struct SyncState {
        std::mutex m;
        std::condition_variable cv;
        bool done{false};
        bool got{false};
        nlohmann::json received;
    };
    auto state = std::make_shared<SyncState>();
    const std::string backend_id_copy = backend_id_;

    api_->database_get_item(
        ns, key,
        [state](const nlohmann::json& value) {
            std::lock_guard<std::mutex> lk(state->m);
            state->received = value;
            state->got = true;
            state->done = true;
            state->cv.notify_one();
        },
        [state, backend_id_copy, ns, key](const MoonrakerError& err) {
            // A missing key is the common case (nothing seated yet), not an
            // error worth more than a debug line.
            spdlog::debug("[FilamentSlotOverrideStore:{}] database_get_item({}:{}) failed: {}",
                          backend_id_copy, ns, key, err.message);
            std::lock_guard<std::mutex> lk(state->m);
            state->done = true;
            state->cv.notify_one();
        });

    std::unique_lock<std::mutex> lk(state->m);
    state->cv.wait_for(lk, load_timeout_, [state] { return state->done; });
    if (!state->got) {
        return std::nullopt;
    }
    return state->received;
}

std::optional<int> FilamentSlotOverrideStore::load_seated_slot_blocking() {
    if (!api_)
        return std::nullopt;

    std::optional<nlohmann::json> received =
        get_item_blocking(kHelixKeysNamespace, backend_id_ + "_seated");
    if (!received) {
        // Where a build kept it: a plain value in the lane namespace, which
        // OrcaSlicer reads as a record. It moves to the HelixScreen key.
        received = get_item_blocking(namespace_, "seated");
        if (received) {
            // The old value goes only once the new key holds it.
            save_key_async(backend_id_ + "_seated", *received,
                           [api = api_, ns = namespace_](bool saved, const std::string&) {
                               if (saved) {
                                   api->database_delete_item(
                                       ns, "seated", []() {}, [](const MoonrakerError&) {});
                               }
                           });
        }
    }
    // Must be a plain non-negative integer. The store doesn't know the port count,
    // so the caller is responsible for the upper-bound range check.
    if (!received || !received->is_number_integer())
        return std::nullopt;
    int idx = received->get<int>();
    if (idx < 0)
        return std::nullopt;
    return idx;
}

// Shared firmware -> lane_data mirror helper

bool mirror_firmware_to_lane_data(FilamentSlotOverrideStore* store,
                                  std::unordered_map<int, FilamentSlotOverride>& overrides,
                                  int slot_index, uint32_t firmware_color,
                                  const std::string& firmware_material, bool slot_has_filament,
                                  MirrorPolicy policy, const std::string& log_tag,
                                  std::optional<bool> firmware_translucent, bool keeps_color_list) {
    // No filament = no signal. Don't establish a phantom lane_data entry for
    // an empty slot; clear_override paths handle ejection.
    //
    // IMPORTANT: do NOT skip on firmware_color == 0 — pure black (0x000000) is
    // a legitimate filament color (the K2 reports loaded black PLA as RGB
    // "0000000"). Callers that need a "color not yet parsed" guard must apply
    // it BEFORE invoking this helper, e.g. AmsBackendAd5xIfs::
    // check_external_color_change short-circuits on observed_color == 0
    // because IFS's parse path may run with colors_[idx] still empty.
    if (!slot_has_filament)
        return false;
    // The "no colour" sentinel is how a parse spells a bay that states none
    // (a cleared CFS bay's "-1", an empty IFS colour). Published, it would
    // tell every other client the lane is grey.
    const bool has_color = is_declarable_color(firmware_color);

    auto& ovr = overrides[slot_index]; // creates default-constructed entry if absent
    bool changed = false;

    switch (policy) {
    case MirrorPolicy::OverwriteAlways: {
        // IFS / Snapmaker-extended: user edits CAN reach firmware (IFS:
        // direct Adventurer5M.json write; Snapmaker paxx12: POST endpoint).
        // In steady state firmware-truth and user-truth converge, so this
        // policy bootstraps an empty override AND catches genuine external
        // edits (Mainsail console, native LCD, etc.).

        if (has_color && (!ovr.color_set || ovr.color_rgb != firmware_color)) {
            ovr.color_rgb = firmware_color;
            ovr.color_set = true;
            // Another color is another filament: a list the record held is
            // stale, so it states one color in its place. A record that named
            // no list stays silent, leaving a tag's or Spoolman's list standing.
            if (!keeps_color_list && !ovr.multi_color_hexes.empty()) {
                ovr.multi_color_hexes.clear();
                ovr.color_mode.clear();
                ovr.colors_stated = true;
            }
            // Its translucency is what the firmware states beside the color;
            // after a firmware that states none, the record holds no
            // translucency, since the old one was the other filament's.
            ovr.translucent = firmware_translucent;
            changed = true;
        } else if (has_color && firmware_translucent && ovr.translucent != firmware_translucent) {
            ovr.translucent = firmware_translucent;
            changed = true;
        }
        if (ovr.material != firmware_material) {
            // A name that only says the old material (another writer's record names the lane
            // "TPU-90A") goes with it; a name of its own stays.
            if (!ovr.spool_name.empty() &&
                helix::text_io::equals_ignore_case(ovr.spool_name, ovr.material)) {
                ovr.spool_name.clear();
            }
            ovr.material = firmware_material;
            changed = true;
        }
        break;
    }
    case MirrorPolicy::FillUnsetOnly: {
        // CFS / Snapmaker: user edits do NOT propagate to firmware (RFID
        // is hardware-truth). Only fill fields the user hasn't explicitly
        // set, otherwise every status poll would erase the user's choice.
        // The escape hatch is clear_slot_override, which erases the entry
        // and lets auto-mirror take over again.

        if (has_color && !ovr.color_set) {
            ovr.color_rgb = firmware_color;
            ovr.color_set = true;
            changed = true;
        }
        if (ovr.material.empty() && !firmware_material.empty()) {
            ovr.material = firmware_material;
            changed = true;
        }
        break;
    }
    }

    if (!changed)
        return false;

    if (store) {
        FilamentSlotOverride snapshot = ovr;
        // Capture log_tag by value — the save callback can fire long after
        // this returns (Moonraker tracker ~60s timeout). Do NOT capture the
        // backend by reference: the backend may outlive its store, but the
        // store will outlive the scheduled save by design.
        const std::string tag_copy = log_tag;
        store->save_async(
            slot_index, snapshot,
            [tag_copy, slot_index](bool success, const std::string& err) {
                if (!success) {
                    spdlog::warn("{} lane_data auto-mirror failed for slot {}: {}", tag_copy,
                                 slot_index, err);
                }
            },
            WriteCause::Reading);
    }
    return true;
}

// SlotFingerprintTracker

FingerprintEvent SlotFingerprintTracker::observe(int slot_index, const std::string& observed,
                                                 std::string* previous) {
    if (observed.empty())
        return FingerprintEvent::NoSignal;

    // Fires on Baseline/Unchanged only; see set_baseline_sink. Runs inline,
    // under the caller's lock.
    auto confirm_baseline = [this, slot_index, &observed]() {
        if (baseline_sink_)
            baseline_sink_(slot_index, observed);
    };

    auto it = baseline_.find(slot_index);
    if (it == baseline_.end()) {
        baseline_[slot_index] = observed;
        confirm_baseline();
        return FingerprintEvent::Baseline;
    }
    if (it->second == observed) {
        confirm_baseline();
        return FingerprintEvent::Unchanged;
    }

    if (previous)
        *previous = it->second;
    // Advance the baseline BEFORE returning, so a caller whose follow-up
    // action fails (a rejected clear_async, say) doesn't re-fire the same event
    // on every subsequent poll.
    it->second = observed;
    return FingerprintEvent::Changed;
}

std::optional<std::string> SlotFingerprintTracker::baseline(int slot_index) const {
    auto it = baseline_.find(slot_index);
    if (it == baseline_.end())
        return std::nullopt;
    return it->second;
}

void SlotFingerprintTracker::clear() {
    baseline_.clear();
}

void bind_fingerprint_persistence(SlotFingerprintTracker& tracker,
                                  std::unique_ptr<FilamentSlotOverrideStore>& store,
                                  std::unordered_map<int, FilamentSlotOverride>& overrides,
                                  helix::SharedCallback<bool(int)> holds_writes) {
    for (const auto& [slot, ovr] : overrides) {
        if (!ovr.fingerprint.empty())
            tracker.seed_baseline(slot, ovr.fingerprint);
    }
    // The sink keeps where the owner holds its store, not the store: a restart
    // frees the store this call saw and opens another under the same pointer.
    tracker.set_baseline_sink(
        [&overrides, holder = &store, holds_writes](int slot, const std::string& fingerprint) {
            FilamentSlotOverrideStore* store = holder->get();
            if (!store || (holds_writes && holds_writes(slot)))
                return;
            auto it = overrides.find(slot);
            // No record means nothing for a swap to clear, so a fingerprint under
            // it has no job; an equal one means the record is already current.
            if (it == overrides.end() || it->second.fingerprint == fingerprint)
                return;
            it->second.fingerprint = fingerprint;
            const FilamentSlotOverride snapshot = it->second;
            store->save_async(
                slot, snapshot,
                [slot](bool success, const std::string& err) {
                    if (!success) {
                        spdlog::warn("[FilamentSlotOverrideStore] fingerprint persist for slot {} "
                                     "failed: {}",
                                     slot, err);
                    }
                },
                WriteCause::Reading);
        });
}

bool record_states_reading(const FilamentSlotOverride& record, const std::string& material,
                           std::optional<uint32_t> color, const std::string& brand) {
    return record.color_set && record.color_rgb == color && !record.material.empty() &&
           helix::text_io::equals_ignore_case(record.material, material) &&
           (brand.empty() || record.brand.empty() ||
            helix::text_io::equals_ignore_case(record.brand, brand));
}

bool clear_persisted_override(FilamentSlotOverrideStore* store,
                              std::unordered_map<int, FilamentSlotOverride>& overrides,
                              int slot_index, const std::string& log_tag) {
    auto it = overrides.find(slot_index);
    if (it == overrides.end()) {
        return false;
    }
    overrides.erase(it);
    if (store) {
        store->clear_async(slot_index, [log_tag, slot_index](bool ok, std::string err) {
            if (!ok) {
                spdlog::warn("{} override clear persist failed for slot {}: {}", log_tag,
                             slot_index, err);
            }
        });
    }
    return true;
}

bool persist_override_external_identity(FilamentSlotOverrideStore* store,
                                        std::unordered_map<int, FilamentSlotOverride>& overrides,
                                        int slot_index, const Observation& spoolman,
                                        const std::string& log_tag) {
    auto it = overrides.find(slot_index);
    if (it == overrides.end()) {
        // A lane nobody edited has no record, and a filing is not an edit.
        return false;
    }
    FilamentSlotOverride& ovr = it->second;
    const LinkedSpool stated = described_spool(spoolman);
    if (!stated.any()) {
        return false;
    }
    // A record naming no spool (a firmware mirror), or one whose spool an
    // earlier outside link set, takes the link the lane reports now, so the
    // lane_data it emits carries that spool and its Orca id. A spool the user
    // picked describes that spool, and an outside link does not replace it.
    const bool relink = spool_link_of(ovr) != stated;
    if (relink && has_tracked_spool(ovr) && !ovr.spool_link_adopted) {
        return false;
    }

    bool changed = false;
    if (relink) {
        set_spool_link(ovr, stated);
        ovr.spool_link_adopted = true;
        // The previous spool's pick and weights describe that spool.
        ovr.catalog_id.clear();
        ovr.product_name.clear();
        ovr.remaining_weight_g = spoolman.remaining_weight_g.value_or(-1.0f);
        ovr.total_weight_g = spoolman.total_weight_g.value_or(-1.0f);
        ovr.pressure_advance.reset();
        ovr.pressure_advance_nozzle_mm.reset();
        ovr.pressure_advance_source.clear();
        changed = true;
    }
    const auto take = [&changed](auto& field, const auto& state) {
        if (state.has_value() && field != *state) {
            field = *state;
            changed = true;
        }
    };
    take(ovr.brand, spoolman.brand);
    take(ovr.material, spoolman.material);
    take(ovr.spool_name, spoolman.spool_name);
    take(ovr.spoolman_vendor_id, spoolman.spoolman_vendor_id);
    take(ovr.spoolman_filament_id, spoolman.spoolman_filament_id);
    // A fetch states the filament whole, so a filament that no longer names an
    // Orca preset takes the record's id away with it.
    take(ovr.spoolman_orca_filament_id,
         std::optional<std::string>(spoolman.spoolman_orca_filament_id.value_or(std::string{})));
    // The colour is kept as the record states it: a lane's colour is what is
    // loaded, which the record or firmware says, not the spool's catalogue
    // colour.
    if (!ovr.color_set && spoolman.color_rgb.has_value()) {
        ovr.color_rgb = *spoolman.color_rgb;
        ovr.color_set = true;
        changed = true;
    }
    if (!changed) {
        return false;
    }
    if (store) {
        save_override_async(store, slot_index, ovr, log_tag, "Spoolman identity", kInvalidLaneId,
                            WriteCause::Reading);
    }
    return true;
}

void persist_override_weight(FilamentSlotOverrideStore* store,
                             std::unordered_map<int, FilamentSlotOverride>& overrides,
                             int slot_index, float remaining_weight_g, float total_weight_g,
                             const std::string& log_tag) {
    const FilamentSlotOverride& staged =
        stage_weight_override(overrides, slot_index, remaining_weight_g, total_weight_g);
    if (store) {
        store->save_async(
            slot_index, staged,
            [log_tag, slot_index](bool ok, std::string err) {
                if (!ok) {
                    spdlog::warn("{} weight persist failed for slot {}: {}", log_tag, slot_index,
                                 err);
                }
            },
            WriteCause::Reading);
    }
}

FilamentSlotOverride external_lane_record(const SlotInfo& spool) {
    FilamentSlotOverride ovr;
    ovr.external_mirror = true;
    ovr.material = spool.material;
    ovr.brand = spool.brand;
    ovr.spool_name = spool.spool_name;
    ovr.spoolman_filament_id = spool.spoolman_filament_id;
    ovr.spoolman_vendor_id = spool.spoolman_vendor_id;
    set_spool_link(ovr, spool_link_of(spool));
    ovr.spoolman_orca_filament_id = spool.spoolman_orca_filament_id;
    ovr.remaining_weight_g = spool.remaining_weight_g;
    ovr.total_weight_g = spool.total_weight_g;
    ovr.pressure_advance = spool.pressure_advance;
    ovr.pressure_advance_nozzle_mm = spool.pressure_advance_nozzle_mm;
    ovr.pressure_advance_source = spool.pressure_advance_source;
    ovr.catalog_id = spool.catalog_id;
    ovr.product_name = spool.product_name;
    // User-set data (settings store / Spoolman): default gray = never picked,
    // black = picked.
    ovr.color_rgb = spool.color_rgb;
    ovr.color_set = is_declarable_color(spool.color_rgb);
    if (ovr.color_set) {
        ovr.translucent = spool.translucent;
        StoredColors colors = stored_colors(spool);
        ovr.colors_stated = !colors.multi_color_hexes.empty();
        ovr.multi_color_hexes = std::move(colors.multi_color_hexes);
        ovr.color_mode = std::move(colors.color_mode);
    }
    populate_temps_from_slot_info(ovr, spool);
    return ovr;
}

SlotInfo external_spool_from_record(const FilamentSlotOverride& record) {
    SlotInfo info;
    info.slot_index = kBypassSlotIndex;
    info.global_index = kBypassSlotIndex;
    info.status = SlotStatus::AVAILABLE;
    info.material = record.material;
    info.brand = record.brand;
    info.spool_name = record.spool_name;
    info.spoolman_filament_id = record.spoolman_filament_id;
    info.spoolman_vendor_id = record.spoolman_vendor_id;
    set_spool_link(info, spool_link_of(record));
    info.spoolman_orca_filament_id = record.spoolman_orca_filament_id;
    info.remaining_weight_g = record.remaining_weight_g;
    info.total_weight_g = record.total_weight_g;
    info.pressure_advance = record.pressure_advance;
    info.pressure_advance_nozzle_mm = record.pressure_advance_nozzle_mm;
    info.pressure_advance_source = record.pressure_advance_source;
    info.color_name = record.color_name;
    info.catalog_id = record.catalog_id;
    info.product_name = record.product_name;
    if (record.color_set) {
        info.color_rgb = record.color_rgb;
        info.translucent = record.translucent.value_or(false);
        info.multi_color_hexes = record.multi_color_hexes;
        info.color_mode = record.color_mode;
    }
    info.nozzle_temp_min = record.nozzle_temp;
    info.nozzle_temp_max = record.nozzle_temp;
    info.bed_temp = record.bed_temp;
    return info;
}

bool same_bypass_spool(const FilamentSlotOverride& a, const FilamentSlotOverride& b) {
    return spool_link_of(a) == spool_link_of(b) && a.material == b.material &&
           a.color_set == b.color_set && (!a.color_set || a.color_rgb == b.color_rgb) &&
           a.brand == b.brand && a.spool_name == b.spool_name;
}

std::optional<std::pair<int, FilamentSlotOverride>>
find_bypass_record(const std::unordered_map<int, LaneDataRecord>& records) {
    for (const auto& [slot, entry] : records) {
        if (entry.record.external_mirror)
            return std::make_pair(slot, entry.record);
    }
    return std::nullopt;
}

void file_bypass_record(const FilamentSlotOverride* record) {
    if (record != nullptr) {
        ingest(kBypassLaneId, record_observation(*record));
    } else {
        drop_lane_source(kBypassLaneId, ObservationSource::Record);
    }
}

void save_override_async(FilamentSlotOverrideStore* store, int slot_index,
                         const FilamentSlotOverride& record, const std::string& tag,
                         const char* noun, LaneId lane, WriteCause cause) {
    store->save_async(
        slot_index, record,
        [tag, slot_index, noun, lane](bool success, const std::string& err) {
            if (success) {
                return;
            }
            // The lane falls back to what Moonraker holds; no toast, since the
            // editor is where a failed save belongs.
            spdlog::warn("{} {} write failed for slot {}: {}", tag, noun, slot_index, err);
            if (is_lane_id(lane)) {
                withdraw_pending(lane, err);
            }
        },
        cause);
}

void clear_override_async(FilamentSlotOverrideStore* store, int slot_index, const std::string& tag,
                          const char* noun, LaneId lane) {
    store->clear_async(slot_index, [tag, slot_index, noun, lane, filed = pending_filings(lane)](
                                       bool success, const std::string& err) {
        if (!success) {
            spdlog::warn("{} {} delete failed for slot {}: {}", tag, noun, slot_index, err);
        }
        if (pending_filings(lane) != filed) {
            return;
        }
        if (success) {
            acknowledge_pending(lane);
        } else {
            withdraw_pending(lane, err);
        }
    });
}

void persist_staged_override(FilamentSlotOverrideStore* store, std::mutex& mutex,
                             std::unordered_map<int, FilamentSlotOverride>& overrides,
                             int slot_index, const std::string& tag, const char* noun,
                             LaneId lane) {
    FilamentSlotOverride record;
    {
        std::lock_guard<std::mutex> lock(mutex);
        auto it = overrides.find(slot_index);
        if (it == overrides.end()) {
            return;
        }
        record = it->second;
    }
    if (store) {
        save_override_async(store, slot_index, record, tag, noun, lane);
    }
}

} // namespace helix::ams
