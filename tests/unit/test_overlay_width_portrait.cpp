// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_overlay_width_portrait.cpp
 * @brief Overlay size: landscape reserves nav width (a vertical strip at the leading edge),
 *        portrait reserves nav height (a full-width strip along the bottom).
 */

#include "../lvgl_test_fixture.h"
#include "layout_manager.h"
#include "lvgl/lvgl.h"
#include "theme_manager.h"

#include <cstdlib>

#include "../catch_amalgamated.hpp"

using namespace helix;

namespace {

/// Reads a const back out of the "globals" XML scope as an int.
int32_t get_const_int(const char* name) {
    const char* s = lv_xml_get_const(nullptr, name);
    REQUIRE(s != nullptr);
    return static_cast<int32_t>(std::atoi(s));
}

// Representative values; only which axis each is subtracted from matters.
constexpr int32_t kNavWidth = 54;
constexpr int32_t kNavHeight = 112;
constexpr int32_t kGap = 16;

} // namespace

TEST_CASE("Overlay sizes reserve the nav strip on the axis it occupies",
          "[theme][overlay-width][overlay-height][portrait]") {
    struct Row {
        const char* name;
        int32_t w, h;
        int32_t destination_w, transient_w, destination_h, transient_h;
    };
    // Nav 54 wide in landscape and 112 high in portrait, gap 16. The gap (#1178) is spent on
    // the nav bar's axis only.
    const Row rows[] = {
        {"STANDARD", 800, 480, 746, 730, 480, 480},
        {"ULTRAWIDE", 1920, 480, 1866, 1850, 480, 480},
        {"MICRO", 480, 272, 426, 410, 272, 272},
        {"TINY", 480, 320, 426, 410, 320, 320},
        {"Waveshare 11.9 portrait", 320, 1480, 320, 320, 1368, 1352},
        {"portrait", 480, 800, 480, 480, 688, 672},
        {"MICRO_PORTRAIT", 272, 480, 272, 272, 368, 352},
        {"TINY_PORTRAIT", 320, 480, 320, 320, 368, 352},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        const auto wid = compute_overlay_widths(row.w, row.h, kNavWidth, kGap);
        const auto hgt = compute_overlay_heights(row.w, row.h, kNavHeight, kGap);
        CHECK(wid.destination == row.destination_w);
        CHECK(wid.transient == row.transient_w);
        CHECK(hgt.destination == row.destination_h);
        CHECK(hgt.transient == row.transient_h);
    }
}

TEST_CASE_METHOD(LVGLTestFixture, "Overlay width formula is wired into both const paths",
                 "[theme][overlay-width][portrait]") {
    // The formula lives in one function, but two call sites publish it: startup
    // registration and the resize refresh. Neither may compute its own version.
    // (The const registry ignores duplicate registrations, so this asserts the
    // wiring exists at the default test resolution rather than sweeping sizes.)
    lv_display_t* disp = lv_display_get_default();
    REQUIRE(disp != nullptr);

    theme_manager_register_responsive_spacing(disp);
    theme_manager_refresh_layout_constants(disp);

    const int32_t hor = lv_display_get_horizontal_resolution(disp);
    const int32_t ver = lv_display_get_vertical_resolution(disp);
    const auto expected =
        compute_overlay_widths(hor, ver, get_const_int("nav_width"), get_const_int("space_lg"));

    CHECK(get_const_int("overlay_width_transient") == expected.transient);
    CHECK(get_const_int("overlay_width_destination") == expected.destination);
}
