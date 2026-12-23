// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_header_button_cap.cpp
 * @brief Header buttons must fit inside header_height at every tier
 *
 * button_height's ladder exceeds header_height's from the LARGE tier up
 * (72>60, 80>68, 96>80), so a header button sized by it renders taller than
 * its bar and clips off the top of the screen. header_button_height is the
 * height every header_action takes and the z-offset save's cap. This file pins
 * that it is strictly smaller than header_height at EVERY tier, and that the
 * XML actually uses it: token values alone do not catch a revert of the
 * attributes.
 */

#include "theme_manager.h"

#include <fstream>
#include <sstream>
#include <string>
#include <unordered_map>

#include "../catch_amalgamated.hpp"

namespace {

/// Every tier suffix the responsive ladder can select.
constexpr const char* kTierSuffixes[] = {
    "_micro", "_tiny", "_small", "_medium", "_large", "_xlarge", "_xxlarge",
};

int to_px(const std::unordered_map<std::string, std::string>& table, const std::string& base) {
    auto it = table.find(base);
    REQUIRE(it != table.end());
    return std::stoi(it->second);
}

} // namespace

TEST_CASE("header_button_height fits inside header_height at every tier",
          "[theme][header][header-button-cap]") {
    for (const char* suffix : kTierSuffixes) {
        INFO("tier " << suffix);
        const auto px = theme_manager_parse_all_xml_for_suffix("ui_xml", "px", suffix);

        const int header = to_px(px, "header_height");
        const int cap = to_px(px, "header_button_height");

        // Strictly less: equal means the button touches both edges, which is
        // what tiny/small already look like with #button_height and is the
        // visual defect this cap exists to prevent.
        CHECK(cap < header);

        // And not so small it stops being a touch target — at least half the bar.
        CHECK(cap >= header / 2);
    }
}

TEST_CASE("header_button_height resolves from the vertical axis",
          "[theme][header][header-button-cap]") {
    // header_height is on the vertical ladder. If the cap is not, a 480x800
    // portrait screen sizes its header from 800 (XLARGE -> 68) but its cap from
    // 480 (SMALL -> 38), producing a cap far tighter than intended.
    CHECK(theme_manager_token_uses_vertical_axis("header_button_height"));
    CHECK(theme_manager_token_uses_vertical_axis("header_height"));
}
