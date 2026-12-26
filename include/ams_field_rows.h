// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file ams_field_rows.h
 * @brief A firmware object's keys as a table, one row per key
 *
 *     constexpr FieldRow<LaneFields> kLaneRows[] = {
 *         {"material", take_scalar<&LaneFields::material>},
 *         {"color", take_color},
 *     };
 *     read_rows(lane_json, kLaneRows, fields);
 */

#pragma once

#include "json_utils.h"

#include <cstddef>
#include <optional>
#include <utility>

#include "hv/json.hpp"

namespace helix::ams {

/// One key and the function that reads its value onto @p T. The function decides what null
/// or a value of the wrong type means; an absent key never reaches it.
template <class T> struct FieldRow {
    const char* key;
    void (*take)(const nlohmann::json& value, T& out);
};

template <class T, std::size_t N>
void read_rows(const nlohmann::json& object, const FieldRow<T> (&rows)[N], T& out) {
    for (const FieldRow<T>& row : rows) {
        if (const auto* value = json_util::find_member(object, row.key)) {
            row.take(*value, out);
        }
    }
}

namespace detail {
template <class M> struct MemberOf;
template <class C, class V> struct MemberOf<V C::*> {
    using Class = C;
    using Value = V;
};
template <class C, class V> struct MemberOf<std::optional<V> C::*> {
    using Class = C;
    using Value = V;
};
} // namespace detail

/// Reads a string, number or bool member, or a std::optional of one. A value of another type,
/// null included, leaves the member as it was.
template <auto Member>
void take_scalar(const nlohmann::json& value,
                 typename detail::MemberOf<decltype(Member)>::Class& out) {
    using Value = typename detail::MemberOf<decltype(Member)>::Value;
    if (auto read = json_util::read_scalar<Value>(value)) {
        out.*Member = std::move(*read);
    }
}

} // namespace helix::ams
