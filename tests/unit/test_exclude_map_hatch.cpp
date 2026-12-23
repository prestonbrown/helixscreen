// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_exclude_map_hatch.cpp
 * @brief hatch_polygon(): diagonal lines clipped to a polygon by the even-odd rule
 *
 * Run with: ./build/bin/helix-tests "[exclude_map][hatch]"
 */

#include "exclude_map_hatch.h"

#include <glm/geometric.hpp>

#include "../catch_amalgamated.hpp"

using helix::hatch_polygon;
using helix::HatchSegment;

namespace {

const std::vector<glm::vec2> kSquare = {{0, 0}, {20, 0}, {20, 20}, {0, 20}};

float level(const HatchSegment& s) {
    return s.a.x + s.a.y;
}

} // namespace

TEST_CASE("hatch: a concave outline hatches only the material", "[exclude_map][hatch]") {
    // A U: two 6-wide arms joined across the bottom, open notch between x=6 and x=14.
    const std::vector<glm::vec2> u = {{0, 0},  {20, 0}, {20, 20}, {14, 20},
                                      {14, 6}, {6, 6},  {6, 20},  {0, 20}};
    const auto segs = hatch_polygon(u, 4.0f);
    REQUIRE_FALSE(segs.empty());
    for (const auto& s : segs) {
        const glm::vec2 mid = (s.a + s.b) * 0.5f;
        const bool in_notch = mid.x > 6.0f && mid.x < 14.0f && mid.y > 6.0f;
        INFO("midpoint " << mid.x << "," << mid.y);
        CHECK_FALSE(in_notch);
    }
    // Some level crosses both arms, so the polygon yields a pair of segments there.
    bool paired = false;
    for (size_t i = 0; i < segs.size(); ++i)
        for (size_t j = i + 1; j < segs.size(); ++j)
            paired = paired || level(segs[i]) == Catch::Approx(level(segs[j]));
    CHECK(paired);
}

TEST_CASE("hatch: degenerate input draws nothing", "[exclude_map][hatch]") {
    CHECK(hatch_polygon({}, 4.0f).empty());
    CHECK(hatch_polygon({{0, 0}, {5, 5}}, 4.0f).empty());
    CHECK(hatch_polygon(kSquare, 0.0f).empty());
    CHECK(hatch_polygon(kSquare, -3.0f).empty());
}
