// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "moonraker_subscription_merge.h"

#include "json_utils.h"

#include <string>
#include <unordered_set>

#include "hv/json.hpp"

namespace helix {

namespace {

bool is_field_list(const nlohmann::json& v) {
    if (!v.is_array())
        return false;
    for (const auto& f : v) {
        if (!f.is_string())
            return false;
    }
    return true;
}

} // namespace

nlohmann::json merge_subscription_objects(const nlohmann::json& app, const nlohmann::json& extra) {
    nlohmann::json merged = app;
    if (!extra.is_object())
        return merged;

    json_util::for_each_member(extra, [&](const std::string& key, const nlohmann::json& fields) {
        if (!fields.is_null() && !is_field_list(fields))
            return;

        auto* existing = json_util::find_member(merged, key);
        if (existing == nullptr) {
            merged[key] = fields;
            return;
        }
        if (existing->is_null())
            return;
        if (fields.is_null()) {
            *existing = nullptr;
            return;
        }
        if (!existing->is_array())
            return;

        std::unordered_set<std::string> seen;
        for (const auto& f : *existing) {
            if (f.is_string())
                seen.insert(f.get<std::string>());
        }
        for (const auto& f : fields) {
            if (seen.insert(f.get<std::string>()).second)
                existing->push_back(f);
        }
    });
    return merged;
}

} // namespace helix
