// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

/// Reading a saved home layout's per-page default record in tests.

#include "default_layout_resolver.h"

#include <hv/json.hpp>

namespace helix::test {

/// Whether page @p page of a saved panel node carries a default record.
inline bool has_page_default(const nlohmann::json& node, size_t page = 0) {
    if (!node.is_object() || !node.contains("pages") || !node["pages"].is_array() ||
        node["pages"].size() <= page) {
        return false;
    }
    const auto& p = node["pages"][page];
    return p.is_object() && p.contains("default") && p["default"].is_object();
}

/// Page @p page's default record in a saved panel node.
inline nlohmann::json& page_default(nlohmann::json& node, size_t page = 0) {
    return node["pages"][page]["default"];
}
inline const nlohmann::json& page_default(const nlohmann::json& node, size_t page = 0) {
    return node["pages"][page]["default"];
}

/// arrangement_hash() of page @p page of a saved panel node alone, as its
/// record stamps it.
inline std::string page_arrangement_hash(const nlohmann::json& node, size_t page = 0) {
    nlohmann::json one = nlohmann::json::object();
    one["pages"] = nlohmann::json::array({node["pages"][page]});
    return helix::layout::arrangement_hash(one);
}

} // namespace helix::test
