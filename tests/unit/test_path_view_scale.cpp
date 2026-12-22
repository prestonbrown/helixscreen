// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_toolhead_view.h"

#include "../test_helpers/sample_checks.h"
#include "path_view_scale.h"

#include "../catch_amalgamated.hpp"

using helix::ui::path_view_scale;
using helix::ui::PathViewScale;
using helix::ui::TubeLimits;

namespace {

int32_t real_head_width(int32_t scale) {
    const helix::ui::GlyphBounds b = helix::ui::toolhead_glyph_bounds(0, 0, scale);
    return b.right - b.left;
}

// Every column height from a 272-line screen's to past a 1280x720 one's.
constexpr int32_t kShortestColumn = 150;
constexpr int32_t kTallestColumn = 700;

} // namespace

TEST_CASE("View scale holds its bounds at every column height", "[filament-path][buffer]") {
    helix::test::SampleChecks samples;
    std::size_t probed = 0;
    for (const TubeLimits limits : {TubeLimits{3, 6}, TubeLimits{4, 8}, TubeLimits{5, 10}}) {
        for (int32_t label_h : {0, 15, 30}) {
            for (int32_t h = kShortestColumn; h <= kTallestColumn; ++h) {
                ++probed;
                const std::string at = "limits " + std::to_string(limits.floor) + " label_h " +
                                       std::to_string(label_h) + " h " + std::to_string(h);
                const PathViewScale s = path_view_scale(h, limits, real_head_width, label_h);
                SAMPLE_CHECK(samples, s.tube_gauge >= limits.floor, at);
                SAMPLE_CHECK(samples, s.tube_gauge <= limits.ceil, at);
                SAMPLE_CHECK(samples,
                             (float)real_head_width(s.head_scale) >=
                                 helix::ui::kHeadMinTubes * (float)s.tube_gauge,
                             at);
                SAMPLE_CHECK(samples, s.cap_h <= s.hub_h, at);
                SAMPLE_CHECK(samples, s.hub_h >= label_h + 2, at);
            }
        }
    }
    samples.done(5 * probed);
    // The tube bounds bind at both ends, and the gauge follows the scale between them.
    CHECK(path_view_scale(120, {4, 8}).tube_gauge == 4);
    CHECK(path_view_scale(1200, {4, 8}).tube_gauge == 8);
    CHECK(path_view_scale(400, {4, 8}).tube_gauge > path_view_scale(250, {4, 8}).tube_gauge);
    // A thick floor on a short column raises the head past its share of the scale.
    const PathViewScale thick = path_view_scale(kShortestColumn, {8, 8}, real_head_width);
    CHECK(thick.head_scale > (int32_t)thick.unit + 1);
}
