// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_belt_pluck_gate.cpp
 * @brief Whether a board can afford the pluck mode: the budget and the stored read time
 */

#include "belt_dsp_probe.h"
#include "belt_pluck_gate.h"

#include "../catch_amalgamated.hpp"

using namespace helix::ui;
using helix::calibration::dsp_ms_is_capable;
using helix::calibration::kMaxReadMs;

TEST_CASE("pluck_read_budget_ms shrinks with the cores, never past the read limit",
          "[belt][pluck_gate]") {
    // One core keeps most of itself for the UI: a tenth of it over a pluck every 1.5 s.
    CHECK(pluck_read_budget_ms(1, false) == Catch::Approx(150.0));
    CHECK(pluck_read_budget_ms(0, false) == Catch::Approx(150.0));
    CHECK(pluck_read_budget_ms(2, false) == Catch::Approx(kMaxReadMs));
    CHECK(pluck_read_budget_ms(4, true) == Catch::Approx(kMaxReadMs));
}

TEST_CASE("dsp_ms_is_capable brackets the threshold", "[belt][dsp_probe]") {
    CHECK(dsp_ms_is_capable(1.0));
    CHECK(dsp_ms_is_capable(kMaxReadMs - 0.001));
    CHECK_FALSE(dsp_ms_is_capable(kMaxReadMs + 0.001));
    CHECK_FALSE(dsp_ms_is_capable(10000.0));
}
