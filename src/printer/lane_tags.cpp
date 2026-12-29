// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#include "lane_tags.h"

#include "json_utils.h"
#include "lane_status_parse.h"

#include <algorithm>

#include "hv/json.hpp"

namespace helix::lane_tags {

namespace {

using json = nlohmann::json;

/// A string value, or empty for anything else.
std::string string_or_empty(const json& v) {
    return v.is_string() ? v.get<std::string>() : std::string{};
}

/// A JSON boolean; anything else, a string "true" included, reads false.
bool strict_bool(const json& object, const char* key) {
    const auto* v = json_util::find_member(object, key);
    return v != nullptr && v->is_boolean() && v->get<bool>();
}

std::map<std::string, Reader> parse_readers(const json& readers) {
    std::map<std::string, Reader> out;
    if (!readers.is_object()) {
        return out;
    }
    for (auto it = readers.begin(); it != readers.end(); ++it) {
        if (!it.value().is_object()) {
            continue;
        }
        Reader r;
        r.type = json_util::safe_string(it.value(), "type");
        r.alive = strict_bool(it.value(), "alive");
        if (const auto* lanes = json_util::find_array(it.value(), "lanes")) {
            for (const auto& lane : *lanes) {
                std::string name = string_or_empty(lane);
                if (lane_status::is_lane_name(name)) {
                    r.lanes.push_back(std::move(name));
                }
            }
        }
        out.emplace(it.key(), std::move(r));
    }
    return out;
}

std::map<std::string, LaneTag> parse_lanes(const json& lanes) {
    std::map<std::string, LaneTag> out;
    if (!lanes.is_object()) {
        return out;
    }
    for (auto it = lanes.begin(); it != lanes.end(); ++it) {
        if (!lane_status::is_lane_name(it.key()) || !it.value().is_object()) {
            continue;
        }
        LaneTag tag;
        tag.present = strict_bool(it.value(), "present");
        if (const auto* uid = json_util::find_member(it.value(), "uid")) {
            tag.uid = string_or_empty(*uid);
        }
        out.emplace(it.key(), std::move(tag));
    }
    return out;
}

std::optional<PendingTag> parse_pending(const json& pending) {
    if (!pending.is_object()) {
        return std::nullopt;
    }
    PendingTag p;
    p.uid = json_util::safe_string(pending, "uid");
    if (p.uid.empty()) {
        return std::nullopt;
    }
    if (const auto* spool = json_util::find_object(pending, "spool")) {
        SpoolRef ref;
        ref.tracker = json_util::safe_string(*spool, "tracker");
        ref.id = json_util::safe_string(*spool, "id");
        if (!ref.tracker.empty() && !ref.id.empty()) {
            p.spool = std::move(ref);
        }
    }
    return p;
}

/// Each of `readers`, `lanes` and `pending` that @p fields carries replaces
/// that part of @p tags.
void fold_parts(Tags& tags, const json& fields) {
    if (const auto* readers = json_util::find_member(fields, "readers")) {
        tags.readers = parse_readers(*readers);
    }
    if (const auto* lanes = json_util::find_member(fields, "lanes")) {
        tags.lanes = parse_lanes(*lanes);
    }
    if (const auto* pending = json_util::find_member(fields, "pending")) {
        tags.pending = parse_pending(*pending);
    }
}

} // namespace

bool is_reader_object(std::string_view object_name) {
    return object_name.size() > kObjectPrefix.size() &&
           object_name.substr(0, kObjectPrefix.size()) == kObjectPrefix;
}

std::vector<std::string> reader_objects(const std::vector<std::string>& printer_objects) {
    std::vector<std::string> out;
    for (const auto& name : printer_objects) {
        if (is_reader_object(name)) {
            out.push_back(name);
        }
    }
    return out;
}

Tags parse_tags(const json& tags) {
    Tags out;
    if (tags.is_object()) {
        fold_parts(out, tags);
    }
    return out;
}

bool Board::fold(const std::string& source, const json& fields) {
    if (!fields.is_object()) {
        return false;
    }
    const auto existing = parsed_.find(source);
    Tags next = existing != parsed_.end() ? existing->second : Tags{};
    fold_parts(next, fields);
    if (existing != parsed_.end() && existing->second == next) {
        return false;
    }
    parsed_[source] = std::move(next);
    return true;
}

void Board::fold_switcher(const std::string& source, const json& fields) {
    if (!fields.is_object() || !fields.contains(kSwitchesActiveSpoolKey)) {
        return;
    }
    if (strict_bool(fields, kSwitchesActiveSpoolKey)) {
        switchers_.insert(source);
    } else {
        switchers_.erase(source);
    }
}

bool Board::retain_switchers(const std::vector<std::string>& printer_objects) {
    const bool switched = switches_active_spool();
    for (auto it = switchers_.begin(); it != switchers_.end();) {
        const bool listed =
            std::find(printer_objects.begin(), printer_objects.end(), *it) != printer_objects.end();
        it = listed ? std::next(it) : switchers_.erase(it);
    }
    return switched != switches_active_spool();
}

bool Board::drop_unstated_switchers(const json& whole_status) {
    const bool switched = switches_active_spool();
    for (auto it = switchers_.begin(); it != switchers_.end();) {
        const auto* object = json_util::find_object(whole_status, it->c_str());
        const bool unstated = object != nullptr && !object->contains(kSwitchesActiveSpoolKey);
        it = unstated ? switchers_.erase(it) : std::next(it);
    }
    return switched != switches_active_spool();
}

bool Board::apply(const json& status) {
    if (!status.is_object()) {
        return false;
    }
    const bool switched = switches_active_spool();
    bool changed = false;
    for (auto it = status.begin(); it != status.end(); ++it) {
        if (is_reader_object(it.key())) {
            fold_switcher(it.key(), it.value());
            changed = fold(it.key(), it.value()) || changed;
            continue;
        }
        if (it.key() != lane_status::kObject || !it.value().is_object()) {
            continue;
        }
        fold_switcher(it.key(), it.value());
        const auto* tags = json_util::find_member(it.value(), kLaneStatusKey);
        if (tags == nullptr) {
            continue;
        }
        // The producer's `tags` arrives whole; null means it has no readers.
        const auto existing = parsed_.find(it.key());
        if (!tags->is_object()) {
            if (existing != parsed_.end()) {
                parsed_.erase(existing);
                changed = true;
            }
            continue;
        }
        Tags next = parse_tags(*tags);
        if (existing == parsed_.end() || !(existing->second == next)) {
            parsed_[it.key()] = std::move(next);
            changed = true;
        }
    }
    return changed || switched != switches_active_spool();
}

std::optional<LaneTag> Board::lane(std::string_view lane) const {
    const std::string name(lane);
    const auto shared = [&name](const Tags& tags) {
        for (const auto& [reader_name, reader] : tags.readers) {
            if (reader.lanes.size() > 1 &&
                std::find(reader.lanes.begin(), reader.lanes.end(), name) != reader.lanes.end()) {
                return true;
            }
        }
        return false;
    };
    std::optional<LaneTag> reported;
    for (const auto& [source, tags] : parsed_) {
        const auto it = tags.lanes.find(name);
        if (it == tags.lanes.end()) {
            continue;
        }
        if (it->second.present) {
            LaneTag tag = it->second;
            tag.shared_reader = shared(tags);
            return tag;
        }
        if (!reported) {
            reported = it->second;
            reported->shared_reader = shared(tags);
        }
    }
    return reported;
}

std::map<std::string, PendingTag> Board::pending() const {
    std::map<std::string, PendingTag> out;
    for (const auto& [source, tags] : parsed_) {
        if (tags.pending) {
            out.emplace(source, *tags.pending);
        }
    }
    return out;
}

void Board::clear() {
    parsed_.clear();
    switchers_.clear();
}

} // namespace helix::lane_tags
