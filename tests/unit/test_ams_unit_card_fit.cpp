// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// A unit card gives its width to the lane bars first; the environment readout takes one
// line under them only when it fits.

#include "ui_panel_ams_overview.h"

#include "../catch_amalgamated.hpp"

using helix::ui::CardEnvironment;
using helix::ui::decide_unit_card_fit;

namespace {
// The overview's bar floor and gap at the 800x480 breakpoint.
constexpr int32_t kMinBar = 6;
constexpr int32_t kGap = 3;
} // namespace

TEST_CASE("Unit card fit: bars first, then the environment line only if it fits",
          "[ams_overview][card_fit]") {
    struct Row {
        int32_t width, lanes, readout;
        int bars;
        CardEnvironment environment;
    };
    using Env = CardEnvironment;
    // 89 px holds (89 + 3) / 9 = 10 bars of 6 px with 3 px gaps.
    const Row rows[] = {
        {89, 4, 0, 4, Env::None},
        {89, 11, 0, 10, Env::None},
        {87, 10, 0, 10, Env::None}, // the last bar needs no trailing gap
        {86, 10, 0, 9, Env::None},
        {89, 4, 74, 4, Env::Line},
        {89, 4, 89, 4, Env::Line}, // exactly as wide as the card
        {70, 4, 71, 4, Env::Dropped},
        // With lanes left out, the line under the bars gives the lane count instead.
        {89, 12, 40, 10, Env::Dropped},
        {89, 12, 0, 10, Env::None},
        {89, 0, 0, 0, Env::None},
        {89, 0, 40, 0, Env::Line},
        {5, 4, 0, 0, Env::None},
        {0, 4, 0, 0, Env::None},
    };
    for (const Row& r : rows) {
        CAPTURE(r.width, r.lanes, r.readout);
        const auto fit = decide_unit_card_fit(r.width, r.lanes, kMinBar, kGap, r.readout);
        CHECK(fit.bars_shown == r.bars);
        CHECK(fit.environment == r.environment);
    }
}
