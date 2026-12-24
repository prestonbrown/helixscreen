// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_clog_meter_geometry.cpp
 * @brief The clog meter's pure rules: tint, status, bar geometry and buffer bands
 *        (prestonbrown/helixscreen#1017). The tint names design tokens and the geometry is
 *        track-local pixels, so none of it needs LVGL or a theme.
 */

#include "clog_meter_geometry.h"

#include <string>

#include "../catch_amalgamated.hpp"

using namespace helix::ui;

namespace {
constexpr int kMode_Encoder = static_cast<int>(ClogMeterMode::Encoder);
constexpr int kMode_Flowguard = static_cast<int>(ClogMeterMode::Flowguard);
constexpr int kMode_Buffer = static_cast<int>(ClogMeterMode::Buffer);
constexpr int kMode_Motion = static_cast<int>(ClogMeterMode::Motion); // #1823
constexpr int kTrack = 200;
} // namespace

// A warning is danger in every mode. The linear modes ramp primary -> warning -> danger;
// Flowguard's two ends mean opposite faults, so it never tints by magnitude.
TEST_CASE("clog_meter_tint: warning, linear ramp and Flowguard", "[clog][tint][1017]") {
    struct Row {
        int mode, value, warning;
        const char* a; // nullptr: not part of the rule
        const char* b;
        int mix_min, mix_max;
    };
    const Row rows[] = {
        {kMode_Encoder, 0, 1, "danger", "danger", 0, 255},
        {kMode_Flowguard, 0, 1, "danger", "danger", 0, 255},
        {kMode_Buffer, 0, 1, "danger", "danger", 0, 255},
        {kMode_Encoder, 0, 0, nullptr, "primary", 0, 0},
        {kMode_Encoder, 49, 0, "warning", nullptr, 241, 255},
        {kMode_Encoder, 50, 0, nullptr, "warning", 0, 0},
        {kMode_Buffer, 100, 0, "danger", nullptr, 255, 255},
        {kMode_Flowguard, -100, 0, nullptr, "primary", 0, 255},
        {kMode_Flowguard, -40, 0, nullptr, "primary", 0, 255},
        {kMode_Flowguard, 0, 0, nullptr, "primary", 0, 255},
        {kMode_Flowguard, 100, 0, nullptr, "primary", 0, 255},
    };
    for (const auto& row : rows) {
        CAPTURE(row.mode, row.value, row.warning);
        const auto t = clog_meter_tint(row.mode, row.value, row.warning);
        if (row.a) {
            CHECK(std::string(t.a) == row.a);
        }
        if (row.b) {
            CHECK(std::string(t.b) == row.b);
        }
        CHECK(t.mix_a >= row.mix_min);
        CHECK(t.mix_a <= row.mix_max);
    }
}

// ClogMeterSample — the derived state both renderers must agree on

TEST_CASE("ClogMeterSample: only Flowguard reads out from a centre", "[clog][model][1017]") {
    // The arc encodes this as LV_ARC_MODE_SYMMETRICAL over 0..200 and the bar
    // as centre-out geometry. Two encodings are fine; two decisions are not.
    ClogMeterSample fg;
    fg.mode = kMode_Flowguard;
    CHECK(fg.is_symmetrical());

    for (int mode : {static_cast<int>(ClogMeterMode::None), kMode_Encoder, kMode_Buffer}) {
        ClogMeterSample s;
        s.mode = mode;
        INFO("mode " << mode);
        CHECK_FALSE(s.is_symmetrical());
    }
}

// Flowguard fills out from the center, shades both ends and keeps each end's own peak; the
// linear modes fill from the left; a motion sensor's state draws a fill and nothing else.
TEST_CASE("clog_bar_geometry: readings to pixels", "[clog][bar][motion][1017][1823]") {
    struct Row {
        const char* name;
        int mode, value, danger, peak, peak_lo, track;
        int fill_x, fill_w, marker_x, peak_x, peak_lo_x, lo_w, hi_x, hi_w;
    };
    const Row rows[] = {
        {"linear", kMode_Encoder, 25, 75, 40, 0, kTrack, 0, 50, 49, 79, 0, 0, 150, 50},
        {"empty", kMode_Buffer, 0, 75, 0, 0, kTrack, 0, 0, 0, 0, 0, 0, 150, 50},
        {"full", kMode_Buffer, 100, 75, 100, 0, kTrack, 0, 200, 198, 198, 0, 0, 150, 50},
        {"neutral", kMode_Flowguard, 0, 80, 0, 0, kTrack, 100, 0, 99, 99, 99, 20, 180, 20},
        {"clog", kMode_Flowguard, 50, 80, 50, 0, kTrack, 100, 50, 149, 149, 99, 20, 180, 20},
        {"tangle", kMode_Flowguard, -50, 80, 50, 0, kTrack, 50, 50, 49, 149, 99, 20, 180, 20},
        {"both peaks", kMode_Flowguard, 30, 80, 60, 40, kTrack, 100, 30, 129, 159, 59, 20, 180, 20},
        {"both peaks, low", kMode_Flowguard, -30, 80, 60, 40, kTrack, 70, 30, 69, 159, 59, 20, 180,
         20},
        {"unmeasured track", kMode_Flowguard, 50, 80, 50, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0},
        {"over range", kMode_Flowguard, 5000, 80, 5000, 0, kTrack, 100, 100, 198, 198, 99, 20, 180,
         20},
        {"under range", kMode_Flowguard, -5000, 80, -5000, 0, kTrack, 0, 100, 0, 198, 99, 20, 180,
         20},
        {"threshold over range", kMode_Encoder, 50, 900, 0, 0, kTrack, 0, 100, 99, 0, 0, 0, 200, 0},
        {"motion jam", kMode_Motion, kMotionJammedValue, 0, 0, 0, kTrack, 0, 200, 198, 0, 0, 0, 200,
         0},
        {"motion moving", kMode_Motion, kMotionMovingValue, 0, 0, 0, kTrack, 0, 0, 0, 0, 0, 0, 200,
         0},
        {"motion disarmed", kMode_Motion, kMotionDisarmedValue, 0, 0, 0, kTrack, 0, 0, 0, 0, 0, 0,
         200, 0},
    };
    for (const auto& r : rows) {
        CAPTURE(r.name);
        const auto g = clog_bar_geometry(r.mode, r.value, r.danger, r.peak, r.track, r.peak_lo);
        CHECK(g.fill_x == r.fill_x);
        CHECK(g.fill_w == r.fill_w);
        CHECK(g.marker_x == r.marker_x);
        CHECK(g.peak_x == r.peak_x);
        CHECK(g.peak_lo_x == r.peak_lo_x);
        CHECK(g.danger_lo_x == 0);
        CHECK(g.danger_lo_w == r.lo_w);
        CHECK(g.danger_hi_x == r.hi_x);
        CHECK(g.danger_hi_w == r.hi_w);
    }

    // An odd track's spare pixel sits in the safe middle, not in one danger zone.
    for (int track : {199, 201, 97, 3}) {
        CAPTURE(track);
        const auto g = clog_bar_geometry(kMode_Flowguard, 0, 80, 0, track);
        CHECK(g.danger_lo_w == g.danger_hi_w);
        CHECK(g.danger_hi_x + g.danger_hi_w == track);
    }
    CHECK(clog_meter_is_state(kMode_Motion));
    CHECK_FALSE(clog_meter_is_state(kMode_Encoder));
}

// Buffer reading bands

TEST_CASE("pressure_target_side: a deadband of five points either way",
          "[clog-meter][buffer][fill]") {
    using helix::ui::pressure_target_side;
    using helix::ui::PressureTargetSide;
    CHECK(pressure_target_side(50, 50) == PressureTargetSide::At);
    CHECK(pressure_target_side(45, 50) == PressureTargetSide::At);
    CHECK(pressure_target_side(55, 50) == PressureTargetSide::At);
    CHECK(pressure_target_side(44, 50) == PressureTargetSide::Below);
    CHECK(pressure_target_side(56, 50) == PressureTargetSide::Above);
}
