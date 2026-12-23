// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// Per-series style, tier gating and markers of the frequency response chart.

#include "../../include/platform_capabilities.h"
#include "../../include/ui_frequency_response_chart.h"
#include "../lvgl_test_fixture.h"

#include "../catch_amalgamated.hpp"

using namespace helix;

TEST_CASE_METHOD(LVGLTestFixture,
                 "chart style: the tier and animations decide the glow, never fill",
                 "[chart][belt]") {
    auto* chart = ui_frequency_response_chart_create(lv_screen_active());
    ui_frequency_response_chart_configure_for_platform(chart, helix::PlatformTier::BASIC, true);
    int id = ui_frequency_response_chart_add_series(chart, "A", lv_color_hex(0x4FA3F7));
    ui_frequency_response_chart_set_series_style(chart, id, {3, true, true});

    // Each step re-derives the stored style from the one requested.
    const struct {
        helix::PlatformTier tier;
        bool animations;
        bool glow;
    } rows[] = {{helix::PlatformTier::BASIC, true, false},
                {helix::PlatformTier::STANDARD, true, true},
                {helix::PlatformTier::STANDARD, false, false}};
    for (const auto& row : rows) {
        CAPTURE(static_cast<int>(row.tier), row.animations);
        ui_frequency_response_chart_configure_for_platform(chart, row.tier, row.animations);
        const auto style = ui_frequency_response_chart_get_series_style(chart, id);
        CHECK(style.glow == row.glow);
        CHECK(style.fill);
        CHECK(style.line_width == 3);
    }
    ui_frequency_response_chart_destroy(chart);
}

TEST_CASE_METHOD(LVGLTestFixture, "chart style: default style keeps the built-in series",
                 "[chart][belt]") {
    auto* chart = ui_frequency_response_chart_create(lv_screen_active());
    ui_frequency_response_chart_configure_for_platform(chart, helix::PlatformTier::STANDARD);
    int id = ui_frequency_response_chart_add_series(chart, "A", lv_color_hex(0x4FA3F7));

    // The input shaper panel's series never request glow or fill; they must
    // stay on the built-in lv_chart renderer.
    ui_frequency_response_chart_set_series_style(chart, id, {2, false, false});
    CHECK_FALSE(ui_frequency_response_chart_series_uses_custom_draw(chart, id));

    // Fill survives every tier, so it alone switches a series to custom draw.
    ui_frequency_response_chart_set_series_style(chart, id, {3, false, true});
    CHECK(ui_frequency_response_chart_series_uses_custom_draw(chart, id));
    CHECK(ui_frequency_response_chart_get_series_style(chart, id).fill);

    ui_frequency_response_chart_destroy(chart);
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "chart markers: set, replace, clear, and a reused slot starts empty",
                 "[chart][belt]") {
    auto* chart = ui_frequency_response_chart_create(lv_screen_active());
    ui_frequency_response_chart_configure_for_platform(chart, helix::PlatformTier::STANDARD);
    int id = ui_frequency_response_chart_add_series(chart, "A", lv_color_hex(0x4FA3F7));

    const FrChartMarker marks[] = {{36.3f, 1}, {131.5f, 2}, {71.1f, 0}};
    ui_frequency_response_chart_set_markers(chart, id, marks, 3);
    auto got = ui_frequency_response_chart_get_markers(chart, id);
    REQUIRE(got.size() == 3);
    CHECK(got[0].number == 1);
    CHECK(got[2].number == 0); // hollow
    CHECK(got[1].freq_hz == Catch::Approx(131.5f));

    ui_frequency_response_chart_set_markers(chart, id, marks, 1);
    CHECK(ui_frequency_response_chart_get_markers(chart, id).size() == 1);
    ui_frequency_response_chart_set_markers(chart, id, nullptr, 0);
    CHECK(ui_frequency_response_chart_get_markers(chart, id).empty());

    // A slot freed and handed to a new series must not inherit markers.
    ui_frequency_response_chart_set_markers(chart, id, marks, 3);
    ui_frequency_response_chart_remove_series(chart, id);
    int id2 = ui_frequency_response_chart_add_series(chart, "B", lv_color_hex(0xF2994A));
    CHECK(ui_frequency_response_chart_get_markers(chart, id2).empty());

    ui_frequency_response_chart_destroy(chart);
}
