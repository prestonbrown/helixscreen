// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_settings_hardware_health_row.cpp
 * @brief The Hardware Health row's live label and severity tint
 *
 * The row is wired from C++, so a lookup that finds nothing leaves a static row
 * that still renders and navigates. Only the bound values reveal the break.
 */

#include "ui_settings_hardware.h"

#include "../lvgl_ui_test_fixture.h"
#include "app_globals.h"
#include "hardware_validator.h"
#include "printer_hardware_validation_state.h"
#include "printer_state.h"
#include "theme_manager.h"

#include <lvgl.h>
#include <string>

#include "../catch_amalgamated.hpp"

using namespace helix;

TEST_CASE_METHOD(LVGLUITestFixture, "hardware health row: create() wires the count and the tint",
                 "[hardware][ui]") {
    helix::settings::HardwareSettingsOverlay overlay;
    overlay.register_callbacks();
    lv_obj_t* root = overlay.create(test_screen());
    REQUIRE(root != nullptr);

    lv_obj_t* row = lv_obj_find_by_name(root, "row_hardware_health");
    REQUIRE(row != nullptr);
    lv_obj_t* label = lv_obj_find_by_name(row, "label");
    REQUIRE(label != nullptr);
    lv_obj_t* icon = lv_obj_find_by_name(row, "row_icon");
    REQUIRE(icon != nullptr);

    auto publish = [this](const HardwareValidationResult& result) {
        get_printer_state().hardware_validation_state().set_hardware_validation_result(result);
        process_lvgl(5);
    };
    auto tint = [icon] { return lv_obj_get_style_text_color(icon, LV_PART_MAIN); };

    HardwareValidationResult result;
    publish(result);
    const lv_color_t untinted = tint();
    REQUIRE_FALSE(lv_color_eq(untinted, theme_manager_get_color("warning")));
    REQUIRE_FALSE(lv_color_eq(untinted, theme_manager_get_color("danger")));

    result.expected_missing.push_back(
        HardwareIssue::warning("neopixel chamber", HardwareType::LED, "Not found"));
    publish(result);
    CHECK(std::string(lv_label_get_text(label)) == "1 Hardware Issue");
    CHECK(lv_color_eq(tint(), theme_manager_get_color("warning")));

    result.critical_missing.push_back(
        HardwareIssue::critical("extruder", HardwareType::HEATER, "Missing"));
    publish(result);
    CHECK(std::string(lv_label_get_text(label)).find("2") != std::string::npos);
    CHECK(lv_color_eq(tint(), theme_manager_get_color("danger")));

    publish(HardwareValidationResult{});
    CHECK(lv_color_eq(tint(), untinted));
}
