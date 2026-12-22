// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_theme_breakpoints.cpp
 * @brief breakpoint_for() tier boundaries, responsive_pick(), and the print_tune z-offset tokens
 *
 * The suffix ladder through theme_manager_get_breakpoint_suffix() is pinned in
 * test_display_resolution.cpp; the optional-tier fallback in test_plugin_consts.cpp
 * (theme_manager_pick_px_tier) and test_vertical_breakpoint_tokens.cpp.
 */

#include "theme_manager.h"

#include <string>

#include "../catch_amalgamated.hpp"

// breakpoint_for() + responsive_pick() — the shared primitives that
// theme_manager_get_breakpoint_suffix() and every responsive site now route
// through. The tier boundaries are load-bearing: the landscape display is tuned
// against them and must not shift (memory project_portrait_landscape_invariant_rule).

TEST_CASE("breakpoint_for classifies each tier at its inclusive boundary", "[theme][breakpoints]") {
    REQUIRE(breakpoint_for(1) == UiBreakpoint::Micro);
    REQUIRE(breakpoint_for(272) == UiBreakpoint::Micro); // inclusive top of MICRO
    REQUIRE(breakpoint_for(273) == UiBreakpoint::Tiny);
    REQUIRE(breakpoint_for(390) == UiBreakpoint::Tiny);
    REQUIRE(breakpoint_for(391) == UiBreakpoint::Small);
    REQUIRE(breakpoint_for(460) == UiBreakpoint::Small);
    REQUIRE(breakpoint_for(461) == UiBreakpoint::Medium);
    REQUIRE(breakpoint_for(550) == UiBreakpoint::Medium);
    REQUIRE(breakpoint_for(551) == UiBreakpoint::Large);
    REQUIRE(breakpoint_for(700) == UiBreakpoint::Large);
    REQUIRE(breakpoint_for(701) == UiBreakpoint::XLarge);
    REQUIRE(breakpoint_for(1000) == UiBreakpoint::XLarge);
    REQUIRE(breakpoint_for(1001) == UiBreakpoint::XXLarge);
    REQUIRE(breakpoint_for(4000) == UiBreakpoint::XXLarge);
}

// The z-offset row's tokens (ui_xml/print_tune_tokens.xml, used by
// ui_xml/components/tune_z_offset.xml). Both failures are silent: without its
// _small/_medium/_large tiers a token is skipped and the widget lands at width 0,
// and one value at every tier leaves the step buttons 0 px wide at 272x480.
TEST_CASE("print_tune z-offset tokens exist at every size and shrink on small screens",
          "[theme][breakpoints]") {
    auto tier = [](const char* suffix) {
        return theme_manager_parse_all_xml_for_suffix("ui_xml", "px", suffix);
    };
    const auto micro = tier("_micro");
    const auto tiny = tier("_tiny");
    const auto small = tier("_small");
    const auto medium = tier("_medium");
    const auto large = tier("_large");

    for (const char* base : {"z_tune_indicator_w", "z_tune_indicator_h", "z_tune_dir_col_w"}) {
        INFO("token: " << base);
        REQUIRE(small.count(base) > 0);
        REQUIRE(medium.count(base) > 0);
        REQUIRE(large.count(base) > 0);
        REQUIRE(micro.count(base) > 0);
        REQUIRE(tiny.count(base) > 0);
        const int micro_v = std::stoi(micro.at(base));
        const int tiny_v = std::stoi(tiny.at(base));
        const int medium_v = std::stoi(medium.at(base));
        CHECK(micro_v <= tiny_v);
        CHECK(tiny_v <= medium_v);
        CHECK(micro_v < medium_v);
    }
}
