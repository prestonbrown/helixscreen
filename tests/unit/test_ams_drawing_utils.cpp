// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../lvgl_ui_test_fixture.h"
#include "ams_types.h"
#include "ui/ams_drawing_utils.h"

#include <vector>

#include "../catch_amalgamated.hpp"

using helix::AmsUnit;
using helix::SlotError;
using helix::SlotInfo;
using helix::SlotStatus;

TEST_CASE("ams_draw::worst_unit_severity reports the worst lane", "[ams_draw][severity]") {
    SlotInfo clean;
    SlotInfo jammed;
    jammed.status = SlotStatus::BLOCKED;
    SlotInfo warned;
    warned.error = SlotError{"warn", SlotError::WARNING};
    SlotInfo failed;
    failed.error = SlotError{"err", SlotError::ERROR};

    struct Row {
        const char* name;
        std::vector<SlotInfo> slots;
        SlotError::Severity expected;
    };
    const Row rows[] = {
        {"no errors", {clean, clean, clean, clean}, SlotError::INFO},
        {"a blocked lane is an error", {jammed}, SlotError::ERROR},
        {"error among warnings", {clean, warned, clean, failed}, SlotError::ERROR},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        AmsUnit unit;
        unit.slots = row.slots;
        CHECK(ams_draw::worst_unit_severity(unit) == row.expected);
    }
}

TEST_CASE_METHOD(LVGLTestFixture, "ams_draw::update_error_badge shows on error",
                 "[ams_draw][badge]") {
    lv_obj_t* badge = ams_draw::create_error_badge(test_screen(), 12);

    ams_draw::update_error_badge(badge, true, SlotError::ERROR, false);
    REQUIRE_FALSE(lv_obj_is_hidden(badge));

    ams_draw::update_error_badge(badge, false, SlotError::INFO, false);
    REQUIRE(lv_obj_is_hidden(badge));
}

TEST_CASE_METHOD(LVGLTestFixture, "ams_draw::apply_logo hides image when no logo found",
                 "[ams_draw][logo]") {
    lv_obj_t* img = lv_image_create(test_screen());
    lv_obj_set_hidden(img, false);

    // Use a type name that won't match any logo
    ams_draw::apply_logo(img, "NonExistentType12345");
    REQUIRE(lv_obj_is_hidden(img));
}
