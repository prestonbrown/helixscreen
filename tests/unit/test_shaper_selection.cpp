// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_shaper_selection.cpp
 * @brief Which shaper a chart chip selection refers to (pure rule, no LVGL)
 *
 * `InputShaperResult::all_shapers` is scraped from Klipper's SHAPER_CALIBRATE
 * console output; `ShaperResponseCurve` comes from the calibration CSV. They are
 * independent vectors with no guaranteed length or ordering relationship, so the
 * join is by shaper name, case-insensitively.
 */

#include "shaper_selection.h"

#include "../catch_amalgamated.hpp"

using helix::calibration::resolve_selected_shaper;
using helix::calibration::SelectedShaper;

namespace {

ShaperOption option(const char* type, float freq, float vib, float accel) {
    ShaperOption o;
    o.type = type;
    o.frequency = freq;
    o.vibrations = vib;
    o.max_accel = accel;
    return o;
}

ShaperResponseCurve curve(const char* name, float freq) {
    ShaperResponseCurve c;
    c.name = name;
    c.frequency = freq;
    return c;
}

/// Recommendation: mzv @ 42.4 Hz, 1.5% vibrations, 3200 mm/s^2.
InputShaperResult make_result() {
    InputShaperResult r;
    r.axis = 'X';
    r.shaper_type = "mzv";
    r.shaper_freq = 42.4f;
    r.vibrations = 1.5f;
    r.max_accel = 3200.0f;
    r.all_shapers = {
        option("zv", 38.2f, 4.7f, 5100.0f),
        option("mzv", 42.4f, 1.5f, 3200.0f),
        option("ei", 53.8f, 0.9f, 2600.0f),
    };
    return r;
}

} // namespace

TEST_CASE("No usable pick falls back to the recommendation", "[input_shaper][selection]") {
    InputShaperResult none;
    none.shaper_type.clear();
    none.shaper_freq = 0.0f;
    struct Row {
        const char* name;
        InputShaperResult result;
        std::vector<ShaperResponseCurve> curves;
        int index;
        const char* type;
        float frequency;
        float vibrations;
        float max_accel;
        bool valid;
    };
    const Row rows[] = {
        {"no pick", make_result(), {curve("zv", 38.0f)}, -1, "mzv", 42.4f, 1.5f, 3200.0f, true},
        {"past the end",
         make_result(),
         {curve("zv", 38.0f), curve("ei", 53.0f)},
         2,
         "mzv",
         42.4f,
         1.5f,
         3200.0f,
         true},
        {"the CSV never loaded", make_result(), {}, 0, "mzv", 42.4f, 1.5f, 3200.0f, true},
        {"empty recommendation", none, {}, -1, "", 0.0f, 0.0f, 0.0f, false},
    };
    for (const Row& r : rows) {
        INFO(r.name);
        const SelectedShaper sel = resolve_selected_shaper(r.result, r.curves, r.index);
        CHECK(sel.type == r.type);
        CHECK(sel.frequency == Catch::Approx(r.frequency));
        CHECK(sel.vibrations == Catch::Approx(r.vibrations));
        CHECK(sel.max_accel == Catch::Approx(r.max_accel));
        CHECK_FALSE(sel.from_selection);
        CHECK(sel.is_valid() == r.valid);
        if (r.valid) {
            CHECK(sel.metrics_known);
        }
    }
}

// A positional lookup would write the wrong shaper to printer.cfg.
TEST_CASE("Selection resolves by name, never by position", "[input_shaper][selection]") {
    const InputShaperResult res = make_result(); // console order: zv, mzv, ei
    const std::vector<ShaperResponseCurve> curves = {curve("ei", 53.0f), curve("MZV", 42.0f),
                                                     curve("3hump_ei", 61.5f), curve("zv", 38.0f)};
    struct Row {
        int index;
        const char* type; // the console's spelling
        float frequency;  // the console's fit, not the rounded CSV header
        float vibrations;
        float max_accel;
        bool metrics_known;
    };
    const Row rows[] = {
        {0, "ei", 53.8f, 0.9f, 2600.0f, true},
        {1, "mzv", 42.4f, 1.5f, 3200.0f, true},
        // Absent from the console: applyable, but the caller blanks the metrics.
        {2, "3hump_ei", 61.5f, 0.0f, 0.0f, false},
        {3, "zv", 38.2f, 4.7f, 5100.0f, true},
    };
    for (const Row& r : rows) {
        CAPTURE(r.index);
        const SelectedShaper sel = resolve_selected_shaper(res, curves, r.index);
        CHECK(sel.type == r.type);
        CHECK(sel.frequency == Catch::Approx(r.frequency));
        CHECK(sel.vibrations == Catch::Approx(r.vibrations));
        CHECK(sel.max_accel == Catch::Approx(r.max_accel));
        CHECK(sel.from_selection);
        CHECK(sel.metrics_known == r.metrics_known);
        CHECK(sel.is_valid());
    }
}
