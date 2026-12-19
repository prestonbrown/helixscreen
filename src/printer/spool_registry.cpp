// SPDX-License-Identifier: GPL-3.0-or-later
#include "spool_registry.h"

#include "json_utils.h"
#include "lane_status_parse.h"
#include "moonraker_spoolman_api.h"
#include "utf8_validation.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdint>

#include "hv/json.hpp"

namespace helix::spool_registry {
namespace {

using nlohmann::json;

/// The most tags one record may carry.
constexpr std::size_t kMaxTags = 32;
/// The longest UID kept, in hex digits.
constexpr std::size_t kMaxUidHex = 32;
/// The highest temperature a record may state, in degrees C.
constexpr int kMaxTempC = 1000;

/// What a field read found: absent or null, a value, or a value that breaks the rules.
enum class Read { Unset, Ok, Bad };

/// A string of at most @p limit bytes, no control characters, well-formed UTF-8.
bool text_ok(const std::string& s, std::size_t limit) {
    if (s.size() > limit) {
        return false;
    }
    for (const char c : s) {
        const auto u = static_cast<unsigned char>(c);
        if (u < 0x20 || u == 0x7F) {
            return false;
        }
    }
    for (std::size_t i = 0; i < s.size();) {
        const auto seq = text_io::decode_utf8(s, i);
        if (!seq) {
            return false;
        }
        i += seq->length;
    }
    return true;
}

/// @p key of @p obj as a string; Unset when absent or null.
Read read_string_field(const json& obj, const char* key, std::string& out,
                       std::size_t limit = kMaxTextBytes) {
    const json* v = json_util::find_member(obj, key);
    if (v == nullptr || v->is_null()) {
        return Read::Unset;
    }
    if (!v->is_string() || !text_ok(v->get_ref<const std::string&>(), limit)) {
        return Read::Bad;
    }
    out = v->get<std::string>();
    return Read::Ok;
}

/// @p key of @p obj as a finite number of at least 0 (above 0 when @p positive).
Read read_weight(const json& obj, const char* key, double& out, bool positive = false) {
    const json* v = json_util::find_member(obj, key);
    if (v == nullptr || v->is_null()) {
        return Read::Unset;
    }
    if (!v->is_number()) {
        return Read::Bad;
    }
    const double d = v->get<double>();
    if (!std::isfinite(d) || d < 0.0 || (positive && d <= 0.0)) {
        return Read::Bad;
    }
    out = d;
    return Read::Ok;
}

Read read_temp(const json& obj, const char* key, int& out) {
    const json* v = json_util::find_member(obj, key);
    if (v == nullptr || v->is_null()) {
        return Read::Unset;
    }
    const auto n = json_util::read_integer(*v);
    if (!n || *n < 0 || *n > kMaxTempC) {
        return Read::Bad;
    }
    out = *n;
    return Read::Ok;
}

bool is_hex_color(const std::string& s) {
    return (s.size() == 6 || s.size() == 8) && std::all_of(s.begin(), s.end(), [](char c) {
               return std::isxdigit(static_cast<unsigned char>(c)) != 0;
           });
}

/// Comma-separated colors, each as is_hex_color.
bool is_hex_color_list(const std::string& s) {
    std::size_t from = 0;
    while (true) {
        const std::size_t comma = s.find(',', from);
        const std::size_t len = comma == std::string::npos ? std::string::npos : comma - from;
        if (!is_hex_color(s.substr(from, len))) {
            return false;
        }
        if (comma == std::string::npos) {
            return true;
        }
        from = comma + 1;
    }
}

bool read_tags(const json& record, std::vector<Tag>& out) {
    const json* tags = json_util::find_member(record, "tags");
    if (tags == nullptr || !tags->is_array() || tags->size() > kMaxTags) {
        return false;
    }
    for (const json& t : *tags) {
        Tag tag;
        if (!t.is_object() || read_string_field(t, "uid", tag.uid) != Read::Ok ||
            read_string_field(t, "format", tag.format) == Read::Bad || tag.uid.empty() ||
            tag.uid.size() > kMaxUidHex || !std::all_of(tag.uid.begin(), tag.uid.end(), [](char c) {
                return std::isxdigit(static_cast<unsigned char>(c)) != 0;
            })) {
            return false;
        }
        for (char& c : tag.uid) {
            c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
        }
        out.push_back(std::move(tag));
    }
    return true;
}

} // namespace

std::optional<double> remaining_weight(std::optional<double> initial,
                                       std::optional<double> filament_weight, double used) {
    const std::optional<double> full = initial ? initial : filament_weight;
    if (!full) {
        return std::nullopt;
    }
    return std::max(0.0, *full - used);
}

std::optional<Record> parse_record(const json& record) {
    if (!record.is_object()) {
        return std::nullopt;
    }
    Record out;

    const json* id = json_util::find_member(record, "id");
    const auto number =
        id != nullptr && id->is_string() ? parse_id(id->get<std::string>()) : std::nullopt;
    const json* archived = json_util::find_member(record, "archived");
    const json* filament = json_util::find_object(record, "filament");
    if (!number || archived == nullptr || !archived->is_boolean() || filament == nullptr ||
        !read_tags(record, out.tags)) {
        return std::nullopt;
    }
    out.archived = archived->get<bool>();

    // The record's own fields, each checked against its rule.
    double used = 0.0;
    double initial = 0.0;
    double spool_weight = 0.0;
    std::string lot_nr;
    std::string location;
    std::string comment;
    std::string first_used;
    std::string last_used;
    std::string registered;
    const Read used_read = read_weight(record, "used_weight", used);
    const Read initial_read = read_weight(record, "initial_weight", initial);
    const Read spool_read = read_weight(record, "spool_weight", spool_weight);
    if (used_read != Read::Ok || initial_read == Read::Bad || spool_read == Read::Bad ||
        read_string_field(record, "lot_nr", lot_nr) == Read::Bad ||
        read_string_field(record, "location", location) == Read::Bad ||
        read_string_field(record, "comment", comment, kMaxCommentBytes) == Read::Bad ||
        read_string_field(record, "last_used", last_used) == Read::Bad ||
        read_string_field(record, "registered", registered) == Read::Bad ||
        read_string_field(record, "first_used", first_used) == Read::Bad ||
        read_string_field(record, "updated", out.updated) == Read::Bad ||
        read_string_field(record, "last_lane", out.last_lane) == Read::Bad ||
        (!out.last_lane.empty() && !lane_status::is_lane_name(out.last_lane))) {
        return std::nullopt;
    }
    if (const json* exported = json_util::find_member(record, "exported");
        exported != nullptr && !exported->is_null()) {
        std::string tracker;
        std::string ref_id;
        if (!exported->is_object() ||
            read_string_field(*exported, "tracker", tracker) != Read::Ok ||
            read_string_field(*exported, "id", ref_id) != Read::Ok || tracker.empty() ||
            ref_id.empty()) {
            return std::nullopt;
        }
        out.exported = lane_tags::SpoolRef{tracker, ref_id};
    }

    // The filament: density and diameter are required and above 0.
    double density = 0.0;
    double diameter = 0.0;
    double fil_weight = 0.0;
    double fil_spool = 0.0;
    std::string name;
    std::string material;
    std::string color;
    std::string multi;
    std::string direction;
    std::string orca;
    int extruder = 0;
    int bed = 0;
    const Read extruder_read = read_temp(*filament, "settings_extruder_temp", extruder);
    const Read bed_read = read_temp(*filament, "settings_bed_temp", bed);
    const Read fil_weight_read = read_weight(*filament, "weight", fil_weight);
    const Read fil_spool_read = read_weight(*filament, "spool_weight", fil_spool);
    if (read_weight(*filament, "density", density, true) != Read::Ok ||
        read_weight(*filament, "diameter", diameter, true) != Read::Ok ||
        fil_weight_read == Read::Bad || fil_spool_read == Read::Bad || extruder_read == Read::Bad ||
        bed_read == Read::Bad || read_string_field(*filament, "name", name) == Read::Bad ||
        read_string_field(*filament, "material", material) == Read::Bad ||
        read_string_field(*filament, "color_hex", color) == Read::Bad ||
        read_string_field(*filament, "multi_color_hexes", multi) == Read::Bad ||
        read_string_field(*filament, "multi_color_direction", direction) == Read::Bad ||
        read_string_field(*filament, "orca_filament_id", orca) == Read::Bad ||
        (!direction.empty() && direction != "coaxial" && direction != "longitudinal")) {
        return std::nullopt;
    }
    std::string vendor_name;
    double vendor_empty = 0.0;
    Read vendor_empty_read = Read::Unset;
    if (const json* vendor = json_util::find_member(*filament, "vendor");
        vendor != nullptr && !vendor->is_null()) {
        vendor_empty_read = vendor->is_object()
                                ? read_weight(*vendor, "empty_spool_weight", vendor_empty)
                                : Read::Bad;
        if (vendor_empty_read == Read::Bad ||
            read_string_field(*vendor, "name", vendor_name) != Read::Ok) {
            return std::nullopt;
        }
    }

    // The same shape Spoolman answers, so its parser draws the one view of both. A color
    // that is not hex is dropped; a record states `used_weight`, the view states what is left.
    json spoolman = {{"id", *number},        {"lot_nr", lot_nr},       {"comment", comment},
                     {"location", location}, {"last_used", last_used}, {"registered", registered}};
    if (initial_read == Read::Ok) {
        spoolman["initial_weight"] = initial;
    }
    const std::optional<double> empty =
        spool_read == Read::Ok          ? std::optional<double>(spool_weight)
        : fil_spool_read == Read::Ok    ? std::optional<double>(fil_spool)
        : vendor_empty_read == Read::Ok ? std::optional<double>(vendor_empty)
                                        : std::nullopt;
    if (empty) {
        spoolman["spool_weight"] = *empty;
    }
    json f = {{"material", material},
              {"name", name},
              {"color_hex", is_hex_color(color) ? color : ""},
              {"multi_color_hexes", is_hex_color_list(multi) ? multi : ""},
              {"multi_color_direction", is_hex_color_list(multi) ? direction : ""}};
    if (fil_weight_read == Read::Ok) {
        f["weight"] = fil_weight;
    }
    if (extruder_read == Read::Ok) {
        f["settings_extruder_temp"] = extruder;
    }
    if (bed_read == Read::Ok) {
        f["settings_bed_temp"] = bed;
    }
    if (!vendor_name.empty()) {
        f["vendor"] = {{"name", vendor_name}};
    }
    spoolman["filament"] = std::move(f);
    out.info = spoolman_detail::parse_spool_info(spoolman);
    out.info.local_registry = true;

    const auto left = remaining_weight(
        initial_read == Read::Ok ? std::optional<double>(initial) : std::nullopt,
        fil_weight_read == Read::Ok ? std::optional<double>(fil_weight) : std::nullopt, used);
    out.info.remaining_weight_g = left.value_or(SpoolInfo::kRemainingUnknown);
    if (is_usable_orca_filament_id(orca)) {
        out.info.orca_filament_id = orca;
    }
    return out;
}

bool SpoolList::apply(const json& reply) {
    if (!reply.is_object()) {
        return false;
    }
    const json* revision = json_util::find_member(reply, "revision");
    const json* full = json_util::find_member(reply, "full");
    const json* spools = json_util::find_member(reply, "spools");
    const auto rev = revision != nullptr ? json_util::read_integer(*revision) : std::nullopt;
    if (!rev || *rev < 0 || full == nullptr || !full->is_boolean() || spools == nullptr ||
        !spools->is_array()) {
        return false;
    }

    if (full->get<bool>()) {
        spools_.clear();
        removed_.clear();
        unreadable_.clear();
        incomplete_ = spools->empty();
    }
    std::size_t skipped = 0;
    for (const json& item : *spools) {
        const auto rec = parse_record(item);
        if (!rec) {
            ++skipped;
            // A held copy of a record that now fails would show out-of-date data.
            const json* id = item.is_object() ? json_util::find_member(item, "id") : nullptr;
            if (const auto n = id != nullptr && id->is_string() ? parse_id(id->get<std::string>())
                                                                : std::nullopt) {
                spools_.erase(*n);
                removed_.erase(*n);
                unreadable_.insert(*n);
            } else {
                incomplete_ = true;
            }
            continue;
        }
        if (spools_.size() >= kMaxSpools && spools_.find(rec->info.id) == spools_.end()) {
            ++skipped;
            incomplete_ = true;
            continue;
        }
        removed_.erase(rec->info.id);
        unreadable_.erase(rec->info.id);
        spools_[rec->info.id] = *rec;
    }
    if (const json* removed = json_util::find_member(reply, "removed");
        removed != nullptr && removed->is_array()) {
        for (const json& id : *removed) {
            if (const auto n = id.is_string() ? parse_id(id.get<std::string>()) : std::nullopt) {
                if (spools_.erase(*n) + unreadable_.erase(*n) > 0) {
                    removed_.insert(*n);
                }
            }
        }
    }
    if (const json* lanes = json_util::find_object(reply, "lanes")) {
        lanes_.clear();
        for (auto it = lanes->begin(); it != lanes->end(); ++it) {
            const auto n =
                it.value().is_string() ? parse_id(it.value().get<std::string>()) : std::nullopt;
            if (n && lane_status::is_lane_name(it.key())) {
                lanes_[it.key()] = *n;
            }
        }
    }
    revision_ = *rev;
    if (skipped > 0) {
        spdlog::warn("[SpoolRegistry] Skipped {} spool record(s) that break the registry's rules",
                     skipped);
    }
    return true;
}

void SpoolList::clear() {
    revision_.reset();
    spools_.clear();
    lanes_.clear();
    removed_.clear();
    unreadable_.clear();
    incomplete_ = true;
}

const Record* SpoolList::find(int id) const {
    const auto it = spools_.find(id);
    return it == spools_.end() ? nullptr : &it->second;
}

bool SpoolList::proves_gone(int id) const {
    if (!revision_) {
        return false;
    }
    if (const Record* held = find(id)) {
        return held->archived;
    }
    return removed_.count(id) != 0 || (!incomplete_ && unreadable_.count(id) == 0);
}

} // namespace helix::spool_registry
