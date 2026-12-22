// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_slider_scale.cpp
 * @brief SliderScale integer-position <-> real-value mapping
 *
 * Machine Limits and Retraction Settings both drive an integer lv_slider that
 * has to express a fractional value: square corner velocity in 0.5 steps
 * (tenths) and retract length in 0.01mm steps (hundredths). Both panels also
 * accept an exact value from the numeric keypad, which has to land back on a
 * valid slider position. That round trip is the behaviour under test.
 *
 * @see include/ui_slider_scale.h
 */

#include "ui_slider_scale.h"

#include "../catch_amalgamated.hpp"

using helix::ui::SliderScale;

TEST_CASE("SliderScale maps values to integer slider positions and back", "[slider_scale][ui]") {
    struct Row {
        int divisor;
        double value;
        int position;
        bool exact; // the position maps back to the value
    };
    const Row rows[] = {
        {1, 0.0, 0, true},
        {1, 300.0, 300, true},
        {1, 50000.0, 50000, true}, // max accel, the widest range
        {10, 5.5, 55, true},
        {10, 20.0, 200, true},
        {100, 0.8, 80, true},
        {100, 6.0, 600, true},
        // Below the resolution a value rounds, never truncates.
        {10, 5.54, 55, false},
        {10, 5.56, 56, false},
        {10, 5.99, 60, false},
        {100, 0.804, 80, false},
        {100, 0.806, 81, false},
        // A zero or negative divisor behaves as 1: no inf or inverted limit.
        {0, 300.0, 300, true},
        {-10, 300.0, 300, true},
    };
    for (const Row& r : rows) {
        CAPTURE(r.divisor, r.value);
        const SliderScale scale{r.divisor};
        CHECK(scale.to_slider(r.value) == r.position);
        if (r.exact) {
            CHECK(scale.to_value(r.position) == Catch::Approx(r.value));
        }
    }

    // A keypad value clamps into the slider's range.
    const SliderScale tenths{10};
    CHECK(tenths.to_slider_clamped(0.2, 10, 200) == 10);
    CHECK(tenths.to_slider_clamped(1.0, 10, 200) == 10);
    CHECK(tenths.to_slider_clamped(99.0, 10, 200) == 200);
}
