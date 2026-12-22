// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// theme_manager_init() repeat guard (#1526): the registration pass parses the
// whole ui_xml/ tree, so an unchanged target (same display, resolution and mode,
// theme still initialized) skips it.

#include "ui_breakpoint.h"

#include "../lvgl_ui_test_fixture.h"
#include "active_theme.h"
#include "core/update_queue.h"
#include "helix-xml/src/xml/lv_xml_component.h"
#include "theme_manager.h"

#include <vector>

#include "../catch_amalgamated.hpp"

// The guard keys on the display, its resolution and the mode, none of which
// name the theme. theme_manager_apply_theme() replaces the active theme in
// place, so it invalidates the guard. A repeat with no theme applied (the empty
// theme a fixture's restore can put back) would publish empty palettes, so it
// rebuilds too.
//
// A skipped repeat still reseeds ui_breakpoint, ui_breakpoint_v and
// ui_is_portrait: they are process-global and every widget size predicate reads
// them, so a value an earlier resize left behind would decide later layouts.
TEST_CASE_METHOD(LVGLUITestFixture,
                 "theme_manager_init skips repeats for an unchanged target and rebuilds otherwise",
                 "[1526][theme]") {
    lv_display_t* disp = lv_display_get_default();
    REQUIRE(disp != nullptr);

    int expected = theme_manager_full_init_count();
    theme_manager_init(disp, false);
    theme_manager_init(disp, false);
    CHECK(theme_manager_full_init_count() == expected);

    // A mode change, and back.
    theme_manager_init(disp, true);
    CHECK(theme_manager_full_init_count() == ++expected);
    theme_manager_init(disp, false);
    CHECK(theme_manager_full_init_count() == ++expected);

    // Re-applying the theme in force is still an apply; the guard then re-arms.
    theme_manager_apply_theme(theme_manager_get_active_theme(), false);
    helix::ui::UpdateQueue::instance().drain();
    theme_manager_init(disp, false);
    CHECK(theme_manager_full_init_count() == ++expected);
    theme_manager_init(disp, false);
    CHECK(theme_manager_full_init_count() == expected);

    // Nothing applied, the runtime still initialized.
    helix::set_active_theme(helix::ThemeData{});
    REQUIRE_FALSE(theme_manager_get_active_theme().is_valid());
    theme_manager_init(disp, false);
    CHECK(theme_manager_full_init_count() == ++expected);
    CHECK(theme_manager_get_active_theme().is_valid());
    lv_subject_t* bp = lv_xml_get_subject(nullptr, "ui_breakpoint");
    lv_subject_t* bp_v = lv_xml_get_subject(nullptr, "ui_breakpoint_v");
    lv_subject_t* portrait = lv_xml_get_subject(nullptr, "ui_is_portrait");
    REQUIRE(bp != nullptr);
    REQUIRE(bp_v != nullptr);
    REQUIRE(portrait != nullptr);

    const int32_t want_bp = lv_subject_get_int(bp);
    const int32_t want_bp_v = lv_subject_get_int(bp_v);
    const int32_t want_portrait = lv_subject_get_int(portrait);

    // Leave the responsive state disagreeing with the display, by hand: refresh
    // at a taller, narrower panel and then put only the resolution back.
    // Not ScopedResolution, which restores the subjects too.
    const int32_t w0 = lv_display_get_horizontal_resolution(disp);
    const int32_t h0 = lv_display_get_vertical_resolution(disp);
    lv_display_set_resolution(disp, 1080, 1920);
    theme_manager_refresh_layout_constants(disp);
    lv_display_set_resolution(disp, w0, h0);
    // The tier change fired observers that queue through UpdateQueue; let them
    // run against the widgets they were queued for rather than at teardown.
    helix::ui::UpdateQueue::instance().drain();

    // Precondition: the leak really happened. Without this the reseed assertions
    // below would pass against a subject that never moved.
    REQUIRE(lv_subject_get_int(bp) != want_bp);
    REQUIRE(lv_subject_get_int(portrait) != want_portrait);

    theme_manager_init(disp, false);
    // The guard did skip, so it is the skip path that reseeds.
    REQUIRE(theme_manager_full_init_count() == expected);

    CHECK(lv_subject_get_int(bp) == want_bp);
    CHECK(lv_subject_get_int(bp_v) == want_bp_v);
    CHECK(lv_subject_get_int(portrait) == want_portrait);

    helix::ui::UpdateQueue::instance().drain();
}

// #text_on_primary and #text_on_danger are what an XML style puts on a solid
// fill when no ui_button is there to run the contrast pass. Light palettes pair
// dark text with a dark primary, so the palette text color alone is not readable.
TEST_CASE_METHOD(LVGLUITestFixture, "on-fill text tokens read on their fill in both modes",
                 "[theme]") {
    REQUIRE(lv_xml_register_component_from_data(
                "text_on_primary_probe",
                "<component><view extends=\"lv_obj\" style_text_color=\"#text_on_primary\""
                " style_bg_color=\"#primary\"/></component>") == LV_RESULT_OK);
    REQUIRE(lv_xml_register_component_from_data(
                "text_on_danger_probe",
                "<component><view extends=\"lv_obj\" style_text_color=\"#text_on_danger\""
                " style_bg_color=\"#danger\"/></component>") == LV_RESULT_OK);
    struct Row {
        const char* probe;
        const char* fill;
        bool readable; // held to the text contrast threshold
    };
    for (const Row& row : {Row{"text_on_primary_probe", "primary", true},
                           Row{"text_on_danger_probe", "danger", false}}) {
        INFO(row.probe);
        std::vector<uint32_t> seen;
        // The token tracks the palette in force, so each check follows an apply
        // in the other mode; ending light restores the fixture's mode.
        for (const bool dark : {false, true, false}) {
            CAPTURE(dark);
            theme_manager_apply_theme(theme_manager_get_active_theme(), dark);
            helix::ui::UpdateQueue::instance().drain();
            lv_obj_t* probe =
                static_cast<lv_obj_t*>(lv_xml_create(lv_screen_active(), row.probe, nullptr));
            REQUIRE(probe != nullptr);
            const lv_color_t fg = lv_obj_get_style_text_color(probe, LV_PART_MAIN);
            const lv_color_t bg = lv_obj_get_style_bg_color(probe, LV_PART_MAIN);
            const lv_color_t want = theme_manager_get_contrast_adjusted_text(
                theme_manager_get_color("text"), theme_manager_get_color(row.fill));
            CHECK(lv_color_eq(bg, theme_manager_get_color(row.fill)));
            CHECK(lv_color_eq(fg, want));
            if (row.readable) {
                CHECK(helix::contrast_ratio(fg, bg) >= kThemeTextContrastThreshold);
            }
            seen.push_back(lv_color_to_u32(want));
            lv_obj_delete(probe);
        }
        // The two modes want different colors here, so a token stuck at either
        // one fails the other.
        if (row.readable) {
            CHECK(seen[0] != seen[1]);
        }
    }
}
