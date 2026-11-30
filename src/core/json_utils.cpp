// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "json_utils.h"

#include <utility>

namespace helix::json_util {

// noinline: under LTO the call sites are in other partitions, and inlining the
// loop back into each of them would rebuild the per-site code this replaces.
[[gnu::noinline]] nlohmann::json string_array(std::initializer_list<const char*> items) {
    nlohmann::json::array_t arr;
    arr.reserve(items.size());
    for (const char* item : items) {
        arr.emplace_back(item);
    }
    return nlohmann::json(std::move(arr));
}

} // namespace helix::json_util
