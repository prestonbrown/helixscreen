// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_bypass_widget_swatch.cpp
 * @brief The bypass tile's external-spool dot paints through the swatch painter,
 *        with the spool's finish.
 */

#include "ui_swatch.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/ams_state_test_access.h"
#include "../test_helpers/panel_widget_size_harness.h"
#include "ams_state.h"
#include "ams_types.h"
#include "src/ui/panel_widgets/bypass_widget.h"

#include "../catch_amalgamated.hpp"

using namespace helix;

TEST_CASE_METHOD(LVGLUITestFixture,
                 "bypass: the external spool dot paints the spool's color and finish",
                 "[bypass][swatch][panel_widget]") {
    AmsState::instance().init_subjects(true);
    SlotInfo ext;
    ext.color_rgb = 0xFF0000;
    ext.material = "PLA Silk";
    helix::AmsStateTestAccess::seed_external_spool(ext);

    PanelWidgetHarness<BypassWidget> h(test_screen(), "bypass");
    process_lvgl(30);

    lv_obj_t* dot = h.child("bypass_color_dot");
    REQUIRE(dot != nullptr);
    lv_obj_t* disc = lv_obj_find_by_name(dot, "color_swatch_disc");
    REQUIRE(disc != nullptr);
    CHECK(ui::has_swatch_paint(disc));
    CHECK(ui::swatch_paint_finish(disc) == ui::SwatchFinish::Silk);

    AmsState::instance().clear_external_spool_info();
}
