// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/// The belt gap gauge: pure mapping and severity rules, plus the widget's
/// set() contract (no children, safe before layout).

#include "ui_belt_gap_gauge.h"

#include "../lvgl_test_fixture.h"
#include "belt_tune_session.h"
#include "helix-xml/src/xml/lv_xml.h"

#include "../catch_amalgamated.hpp"

using namespace helix::ui;
using helix::calibration::belt_tune::kGaugeWarnHz;

TEST_CASE("belt gap severity bands", "[belt][gauge]") {
    constexpr float kTol = 1.0f;
    CHECK(belt_gap_severity(0.0f, kTol) == GapSeverity::MATCHED);
    CHECK(belt_gap_severity(kTol, kTol) == GapSeverity::MATCHED);
    CHECK(belt_gap_severity(-kTol, kTol) == GapSeverity::MATCHED);
    CHECK(belt_gap_severity(kTol + 0.01f, kTol) == GapSeverity::NEAR);
    CHECK(belt_gap_severity(kGaugeWarnHz, kTol) == GapSeverity::NEAR);
    CHECK(belt_gap_severity(-kGaugeWarnHz, kTol) == GapSeverity::NEAR);
    CHECK(belt_gap_severity(kGaugeWarnHz + 0.01f, kTol) == GapSeverity::FAR);
    CHECK(belt_gap_severity(-8.0f, kTol) == GapSeverity::FAR);
    // A tolerance wider than the warning band still reads matched inside it.
    CHECK(belt_gap_severity(3.5f, 4.0f) == GapSeverity::MATCHED);
}

TEST_CASE_METHOD(LVGLTestFixture, "belt gap gauge set() is child-free and layout-safe",
                 "[belt][gauge]") {
    register_belt_gap_gauge_widget();
    lv_obj_t* gauge =
        static_cast<lv_obj_t*>(lv_xml_create(test_screen(), "belt_gap_gauge", nullptr));
    REQUIRE(gauge != nullptr);
    CHECK(lv_obj_get_child_count(gauge) == 0);

    ui_belt_gap_gauge_set(gauge, 2.5f, std::nullopt, 1.0f, 10.0f);
    CHECK(lv_obj_get_child_count(gauge) == 0);
    ui_belt_gap_gauge_set(gauge, -2.5f, 4.0f, 1.0f, 10.0f);
    CHECK(lv_obj_get_child_count(gauge) == 0);

    // Before layout the gauge has zero size; drawing must be a no-op.
    lv_obj_set_size(gauge, 0, 0);
    ui_belt_gap_gauge_set(gauge, 99.0f, -99.0f, 1.0f, 10.0f);
    lv_obj_invalidate(gauge);
    lv_refr_now(nullptr);

    lv_obj_set_size(gauge, 200, 40);
    lv_refr_now(nullptr);
    ui_belt_gap_gauge_set(nullptr, 1.0f, std::nullopt, 1.0f, 10.0f);
    CHECK(lv_obj_get_child_count(gauge) == 0);
}
