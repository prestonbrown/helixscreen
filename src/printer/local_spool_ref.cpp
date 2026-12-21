// SPDX-License-Identifier: GPL-3.0-or-later
#include "local_spool_ref.h"

#include "json_utils.h"

#include <algorithm>
#include <cctype>
#include <cstdint>

#include "hv/json.hpp"

namespace helix::spool_registry {

std::optional<int> parse_id(const std::string& id) {
    if (id.empty() || id.size() > 10 || id[0] == '0' ||
        !std::all_of(id.begin(), id.end(),
                     [](char c) { return std::isdigit(static_cast<unsigned char>(c)) != 0; })) {
        return std::nullopt;
    }
    std::int64_t n = 0;
    for (const char c : id) {
        n = n * 10 + (c - '0');
    }
    if (n > INT32_MAX) {
        return std::nullopt;
    }
    return static_cast<int>(n);
}

std::optional<int> local_id(const std::optional<lane_tags::SpoolRef>& ref) {
    return ref && ref->tracker == kTracker ? parse_id(ref->id) : std::nullopt;
}

lane_tags::SpoolRef local_ref(int id) {
    return {kTracker, std::to_string(id)};
}

nlohmann::json local_ref_json(int id) {
    return {{"tracker", kTracker}, {"id", std::to_string(id)}};
}

std::optional<int> parse_local_ref(const nlohmann::json& lane_record) {
    const nlohmann::json* spool = json_util::find_object(lane_record, "spool");
    if (spool == nullptr) {
        return std::nullopt;
    }
    return local_id(lane_tags::SpoolRef{json_util::safe_string(*spool, "tracker"),
                                        json_util::safe_string(*spool, "id")});
}

} // namespace helix::spool_registry
