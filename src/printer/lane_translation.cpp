// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#include "lane_translation.h"

#include "ams_types.h"
#include "color_utils.h"
#include "core/text_io.h"
#include "filament_color_mode.h"
#include "json_utils.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstddef>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <utility>

namespace helix::ams {

namespace {

/// The tolerance the spool editor itself uses to decide a weight was edited
/// (AmsEditOverlay::is_dirty). Anything finer is a consumption tick or float
/// noise, not a number a person typed into a gram field.
constexpr float kWeightEpsilonG = 0.1f;

/// True when a weight the editor committed is a number a person could have
/// entered. Negative is SlotInfo's "unknown" sentinel, and the editor refuses
/// a negative entry, so a negative can only have come from a clear.
bool is_declarable_weight(float grams) {
    return grams >= 0.0f;
}

bool weight_changed(float original, float edited) {
    return std::fabs(edited - original) > kWeightEpsilonG;
}

/// What kind of value a field holds, which is what decides whether a given
/// value counts as a declaration. The two translations ask different questions
/// of the same field - an edit has a before-value to compare against and a
/// stored record has none - so the kind names the field's shape and each
/// translation supplies its own rule for that shape.
enum class FieldKind {
    Untranslated, ///< Neither translation carries it.
    Color,        ///< Carries the kAmsDefaultSlotColor "no reading" sentinel.
    Text,
    PositiveId, ///< Zero is "unset", so a stored zero declares nothing.
    Weight,     ///< Negative is the "unknown" sentinel.
    Flag,       ///< A bool; a record states it only when it holds one.
    Optional,   ///< A std::optional value; unset is "none", and an edit states a move to it.
};

/// Who owns a field's value on a lane bound to a spool.
enum class Owner {
    /// Whichever source the lane ranks highest, a person's edit included.
    Lane,
    /// The bound spool. An edit that keeps the spool does not move the field:
    /// the value comes from the spool's record and the edit declares nothing
    /// for it.
    SpoolWhenLinked,
};

/// One field, named once for every translation that carries it. A nullptr
/// member says that translation does not claim the field, with the reason on
/// the row.
template <FieldKind K, Owner W, typename SlotMember, typename RecordMember, typename ObsMember>
struct FieldRow {
    static constexpr FieldKind kind = K;
    static constexpr Owner owner = W;
    std::string_view name; ///< the field's name, as an error message spells it
    SlotMember slot;       ///< SlotInfo member the edit path reads
    RecordMember record;   ///< FilamentSlotOverride member the record path reads
    ObsMember obs;         ///< where both file the value
};

template <FieldKind K, Owner W = Owner::Lane, typename S, typename R, typename O>
constexpr auto field(std::string_view name, S slot, R record, O obs) {
    return FieldRow<K, W, S, R, O>{name, slot, record, obs};
}

/// Every Observation field, once. This is the field list both translations
/// walk, so a field reaches or is refused by each of them here rather than in
/// two places that agree only by convention.
constexpr auto kFieldRoster = std::make_tuple(
    // Presence is sensed, never declared, so neither translation carries it.
    field<FieldKind::Untranslated>("present", nullptr, nullptr, &Observation::present),
    // Neither is docking: no editor or stored record can state where a
    // toolhead is parked.
    field<FieldKind::Untranslated>("tool_docked", nullptr, nullptr, &Observation::tool_docked),
    field<FieldKind::Color>("color_rgb", &SlotInfo::color_rgb, &FilamentSlotOverride::color_rgb,
                            &Observation::color_rgb),
    // A multi-color list and its mode. The edit path states a change, an
    // empty list included (back to one color); a record states only a list it
    // holds, since an older record without one says nothing about it.
    field<FieldKind::Text>("multi_color_hexes", &SlotInfo::multi_color_hexes,
                           &FilamentSlotOverride::multi_color_hexes,
                           &Observation::multi_color_hexes),
    field<FieldKind::Text>("color_mode", &SlotInfo::color_mode, &FilamentSlotOverride::color_mode,
                           &Observation::color_mode),
    // Translucency goes with the color: a record states it only when it holds
    // one, so an older record leaves another source's answer standing.
    field<FieldKind::Flag>("translucent", &SlotInfo::translucent,
                           &FilamentSlotOverride::translucent, &Observation::translucent),
    field<FieldKind::Text>("color_name", &SlotInfo::color_name, &FilamentSlotOverride::color_name,
                           &Observation::color_name),
    // Material, brand, spool name and vendor id are what a tracked spool states
    // about itself, so on a linked lane the spool owns them.
    field<FieldKind::Text, Owner::SpoolWhenLinked>(
        "material", &SlotInfo::material, &FilamentSlotOverride::material, &Observation::material),
    field<FieldKind::Text, Owner::SpoolWhenLinked>(
        "brand", &SlotInfo::brand, &FilamentSlotOverride::brand, &Observation::brand),
    field<FieldKind::Text, Owner::SpoolWhenLinked>("spool_name", &SlotInfo::spool_name,
                                                   &FilamentSlotOverride::spool_name,
                                                   &Observation::spool_name),
    // The edit path refuses catalog_id and product_name by the rule
    // AmsEditOverlay::is_dirty() applies to them: the spool-edit view
    // auto-highlights a product and Save copies whatever is highlighted, so
    // both arrive on commits no person touched them in.
    field<FieldKind::Text>("catalog_id", nullptr, &FilamentSlotOverride::catalog_id,
                           &Observation::catalog_id),
    field<FieldKind::Text>("product_name", nullptr, &FilamentSlotOverride::product_name,
                           &Observation::product_name),
    // A binding change is a whole statement the edit path answers before it
    // walks any field, so neither spool id is one of the fields it walks.
    field<FieldKind::PositiveId>("spoolman_id", nullptr, &FilamentSlotOverride::spoolman_id,
                                 &Observation::spoolman_id),
    field<FieldKind::PositiveId>("local_spool_id", nullptr, &FilamentSlotOverride::local_spool_id,
                                 &Observation::local_spool_id),
    // The filament definition behind the binding: the Spoolman fetch states it
    // beside the spool id, and it names nothing once the spool is unlinked, so
    // every routing that drops the binding drops it too.
    field<FieldKind::PositiveId>("spoolman_filament_id", nullptr,
                                 &FilamentSlotOverride::spoolman_filament_id,
                                 &Observation::spoolman_filament_id),
    // The spool's vendor, which the Spoolman fetch states while the spool is
    // linked. No edit declares it: a store that cannot hold it (AFC's and
    // Happy Hare's extras) would never echo it.
    field<FieldKind::PositiveId>("spoolman_vendor_id", nullptr,
                                 &FilamentSlotOverride::spoolman_vendor_id,
                                 &Observation::spoolman_vendor_id),
    // The OrcaSlicer preset id the spool's filament names. Like the definition
    // id, only the Spoolman fetch states it and no editor writes it, and it
    // goes with the binding.
    field<FieldKind::Text>("spoolman_orca_filament_id", nullptr,
                           &FilamentSlotOverride::spoolman_orca_filament_id,
                           &Observation::spoolman_orca_filament_id),
    field<FieldKind::Weight>("remaining_weight_g", &SlotInfo::remaining_weight_g,
                             &FilamentSlotOverride::remaining_weight_g,
                             &Observation::remaining_weight_g),
    field<FieldKind::Weight>("total_weight_g", &SlotInfo::total_weight_g,
                             &FilamentSlotOverride::total_weight_g, &Observation::total_weight_g),
    // The lane's pressure advance belongs to the spool in the lane: whichever source the lane
    // ranks highest states it, and an edit may state a move to "none".
    field<FieldKind::Optional>("pressure_advance", &SlotInfo::pressure_advance,
                               &FilamentSlotOverride::pressure_advance,
                               &Observation::pressure_advance),
    field<FieldKind::Optional>("pressure_advance_nozzle_mm", &SlotInfo::pressure_advance_nozzle_mm,
                               &FilamentSlotOverride::pressure_advance_nozzle_mm,
                               &Observation::pressure_advance_nozzle_mm),
    field<FieldKind::Text>("pressure_advance_source", &SlotInfo::pressure_advance_source,
                           &FilamentSlotOverride::pressure_advance_source,
                           &Observation::pressure_advance_source));

static_assert(std::tuple_size_v<decltype(kFieldRoster)> ==
                  std::tuple_size_v<decltype(std::declval<Observation&>().fields())>,
              "every Observation field needs a row above: a field with no row is dropped by "
              "both translations while the store amends it, with nothing red");

template <typename Fn> void for_each_field(Fn&& fn) {
    std::apply([&fn](const auto&... rows) { (fn(rows), ...); }, kFieldRoster);
}

/// @p slot with its color list spelled as a record holds it.
SlotInfo with_stored_colors(SlotInfo slot) {
    StoredColors stored = stored_colors(slot);
    slot.multi_color_hexes = std::move(stored.multi_color_hexes);
    slot.color_mode = std::move(stored.color_mode);
    return slot;
}

/// True when this row's translation does not carry the field.
template <typename Member> constexpr bool skipped = std::is_null_pointer_v<Member>;

} // namespace

Observation user_edit_observation(const SlotInfo& opened, const SlotInfo& committed,
                                  bool spool_owns_linked_fields) {
    const SlotInfo original = with_stored_colors(opened);
    const SlotInfo edited = with_stored_colors(committed);
    Observation obs(ObservationSource::Pending);
    const LinkedSpool before_link = spool_link_of(original);
    const LinkedSpool after_link = spool_link_of(edited);
    const bool binding_changed = before_link != after_link;
    if (before_link.spoolman_id != after_link.spoolman_id) {
        obs.spoolman_id = after_link.spoolman_id;
    }
    if (before_link.local_spool_id != after_link.local_spool_id) {
        obs.local_spool_id = after_link.local_spool_id;
    }
    // On an edit that keeps a linked spool the spool owns what it states
    // about itself, so a move of those fields is not the edit's to write.
    const bool keeps_spool = spool_owns_linked_fields && !binding_changed && after_link.any();
    for_each_field([&](const auto& f) {
        using Row = std::decay_t<decltype(f)>;
        if constexpr (!skipped<decltype(f.slot)>) {
            if constexpr (Row::owner == Owner::SpoolWhenLinked) {
                if (keeps_spool) {
                    return;
                }
            }
            const auto& before = original.*(f.slot);
            const auto& after = edited.*(f.slot);
            if constexpr (Row::kind == FieldKind::Weight) {
                if (is_declarable_weight(after) && weight_changed(before, after))
                    obs.*(f.obs) = after;
            } else if constexpr (Row::kind == FieldKind::Color) {
                if (after != before && is_declarable_color(after))
                    obs.*(f.obs) = after;
            } else if (after != before) {
                obs.*(f.obs) = after;
            }
        }
    });
    // A product names the spool its brand and material named. An edit that
    // re-declares either states the product it carries, an empty one included,
    // so the product of the spool that was there never labels the new one.
    const auto moved = [](const std::string& before, const std::string& after) {
        return text_io::to_lower(before) != text_io::to_lower(after);
    };
    if ((obs.material.has_value() && moved(original.material, edited.material)) ||
        (obs.brand.has_value() && moved(original.brand, edited.brand))) {
        obs.product_name = edited.product_name;
        obs.catalog_id = edited.catalog_id;
    }
    // A K belongs to the spool it was found on: moving to another spool or another material
    // drops it, unless the same edit sets one.
    const bool spool_moved =
        binding_changed || (obs.material.has_value() && moved(original.material, edited.material));
    if (spool_moved && !obs.pressure_advance.has_value()) {
        obs.pressure_advance = std::optional<float>();
        obs.pressure_advance_nozzle_mm = std::optional<double>();
        obs.pressure_advance_source = std::string();
    }
    return obs;
}

SlotInfo keep_spool_owned_identity(const SlotInfo& original, const SlotInfo& edited,
                                   const std::optional<Observation>& spool_record) {
    SlotInfo applied = edited;
    const LinkedSpool link = spool_link_of(edited);
    if (!link.any() || link != spool_link_of(original)) {
        return applied;
    }
    // A record naming another spool states nothing about this one.
    const bool describes_spool = spool_record.has_value() && described_spool(*spool_record) == link;
    for_each_field([&](const auto& f) {
        using Row = std::decay_t<decltype(f)>;
        if constexpr (Row::owner == Owner::SpoolWhenLinked && !skipped<decltype(f.slot)>) {
            using Stated = std::decay_t<decltype(std::declval<const Observation&>().*(f.obs))>;
            const Stated stated = describes_spool ? (*spool_record).*(f.obs) : Stated{};
            applied.*(f.slot) = stated.has_value() ? *stated : original.*(f.slot);
        }
    });
    return applied;
}

bool drop_stale_spool_name(const SlotInfo& original, SlotInfo& edited) {
    if (edited.spool_name.empty() || edited.spool_name != original.spool_name) {
        return false;
    }
    if (has_tracked_spool(original) || has_tracked_spool(edited)) {
        return false;
    }
    const auto moved = [](const std::string& before, const std::string& after) {
        return text_io::to_lower(before) != text_io::to_lower(after);
    };
    const bool product_moved =
        !original.catalog_id.empty() && original.catalog_id != edited.catalog_id;
    if (!moved(original.brand, edited.brand) && !moved(original.material, edited.material) &&
        !product_moved) {
        return false;
    }
    edited.spool_name.clear();
    return true;
}

std::vector<std::string_view> spool_owned_fields_dropped(const SlotInfo& original,
                                                         const SlotInfo& edited,
                                                         const SlotInfo& applied) {
    std::vector<std::string_view> dropped;
    if (!has_tracked_spool(edited) || spool_link_of(edited) != spool_link_of(original)) {
        return dropped;
    }
    for_each_field([&](const auto& f) {
        using Row = std::decay_t<decltype(f)>;
        if constexpr (Row::owner == Owner::SpoolWhenLinked && !skipped<decltype(f.slot)>) {
            if (edited.*(f.slot) != original.*(f.slot) && applied.*(f.slot) != edited.*(f.slot)) {
                dropped.push_back(f.name);
            }
        }
    });
    return dropped;
}

Observation record_observation(const FilamentSlotOverride& record) {
    Observation obs(ObservationSource::Record);
    // Every field defaults to something value-shaped (empty string, 0, -1.0f),
    // and only a value past that default is a statement.
    for_each_field([&](const auto& f) {
        using Row = std::decay_t<decltype(f)>;
        if constexpr (!skipped<decltype(f.record)>) {
            const auto& value = record.*(f.record);
            if constexpr (Row::kind == FieldKind::Color) {
                // color_set is the record's own "a colour is present" flag;
                // color_rgb is undefined while it is false.
                if (record.color_set && is_declarable_color(value))
                    obs.*(f.obs) = value;
            } else if constexpr (Row::kind == FieldKind::Text) {
                if (!value.empty())
                    obs.*(f.obs) = value;
            } else if constexpr (Row::kind == FieldKind::PositiveId) {
                if (value > 0)
                    obs.*(f.obs) = value;
            } else if constexpr (Row::kind == FieldKind::Flag) {
                if (value.has_value())
                    obs.*(f.obs) = *value;
            } else if constexpr (Row::kind == FieldKind::Optional) {
                if (value.has_value())
                    obs.*(f.obs) = value;
            } else {
                if (is_declarable_weight(value))
                    obs.*(f.obs) = value;
            }
        }
    });
    // The record is the only home of a lane's K, so one without it states "none": that is
    // what retires a cleared K's pending edit and clears a K the slot still holds.
    if (!record.pressure_advance.has_value()) {
        obs.pressure_advance = std::optional<float>();
        obs.pressure_advance_nozzle_mm = std::optional<double>();
        obs.pressure_advance_source = std::string();
    }
    // A record that states one color clears a list another source holds.
    if (record.colors_stated && record.multi_color_hexes.empty()) {
        obs.multi_color_hexes = std::string();
        obs.color_mode = std::string();
    }
    return obs;
}

LinkedSpool described_spool(const Observation& obs) {
    const int spoolman = obs.spoolman_id.value_or(0);
    return spoolman > 0 ? LinkedSpool::spoolman(spoolman)
                        : LinkedSpool::local(obs.local_spool_id.value_or(0));
}

bool is_declarable_color(uint32_t rgb) {
    return rgb != kAmsDefaultSlotColor;
}

std::vector<std::string> split_colors(const std::string& csv) {
    std::vector<std::string> out;
    size_t start = 0;
    while (start <= csv.size()) {
        const size_t comma = csv.find(',', start);
        const std::string item(text_io::trim(
            csv.substr(start, comma == std::string::npos ? std::string::npos : comma - start)));
        if (const auto rgb = parse_hex_color(item)) {
            out.push_back(color_to_hex_string(*rgb));
        }
        if (comma == std::string::npos) {
            break;
        }
        start = comma + 1;
    }
    return out;
}

StoredColors stored_colors(const SlotInfo& slot) {
    StoredColors stored;
    const std::vector<std::string> colors = split_colors(slot.multi_color_hexes);
    if (!is_declarable_color(slot.color_rgb) || colors.size() < 2) {
        return stored;
    }
    for (const std::string& color : colors) {
        stored.multi_color_hexes += (stored.multi_color_hexes.empty() ? "" : ",") + color;
    }
    stored.color_mode = color_mode::normalize(slot.color_mode);
    return stored;
}

uint32_t picked_color(uint32_t rgb) {
    return is_declarable_color(rgb) ? rgb : 0x7F7F7F;
}

std::string slot_color_name(uint32_t rgb, bool translucent) {
    return is_declarable_color(rgb) ? helix::get_color_name_from_hex(rgb, translucent)
                                    : std::string();
}

ColorReading read_lane_color(const std::string& raw) {
    // A value that is only whitespace and a prefix carries no colour to fail
    // to parse, so it is the producer saying the lane has none.
    size_t begin = 0;
    size_t end = raw.size();
    while (begin < end && std::isspace(static_cast<unsigned char>(raw[begin]))) {
        ++begin;
    }
    while (end > begin && std::isspace(static_cast<unsigned char>(raw[end - 1]))) {
        --end;
    }
    if (begin < end && raw[begin] == '#') {
        ++begin;
    }
    if (begin == end) {
        return {ColorReadingKind::Cleared, 0};
    }

    if (const auto rgb = parse_hex_color(raw)) {
        return {ColorReadingKind::Observed, *rgb, hex_color_is_translucent(raw)};
    }
    return {ColorReadingKind::NoReading, 0};
}

} // namespace helix::ams
