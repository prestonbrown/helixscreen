// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// A check that fails on every frame costs a formatted warning per frame, half the frame budget on a
// Pi 3B. Rendering a busy screen must fail none.

#include "ui_panel_controls.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/controls_panel_subjects.h"
#include "../test_helpers/log_capture.h"
#include "core/update_queue.h"
#include "led/led_controller.h"
#include "lvgl_log_handler.h"
#include "temperature_sensor_manager.h"
#include "tool_state.h"

#include <string>

#include "../catch_amalgamated.hpp"

using namespace helix;

TEST_CASE_METHOD(LVGLUITestFixture, "Rendering the controls panel fails no LVGL argument check",
                 "[lvgl][check_arg]") {
    ControlsPanel panel(helix::test::init_controls_panel_subjects(state()), nullptr);
    panel.init_subjects();
    lv_obj_t* root =
        static_cast<lv_obj_t*>(lv_xml_create(test_screen(), "controls_panel", nullptr));
    REQUIRE(root != nullptr);
    panel.setup(root, test_screen());
    helix::ui::UpdateQueue::instance().drain();

    {
        helix::logging::register_lvgl_log_handler();
        helix::LogCapture capture;
        for (int frame = 0; frame < 10; frame++) {
            lv_obj_scroll_by(root, 0, frame % 2 ? 40 : -40, LV_ANIM_OFF);
            lv_obj_invalidate(test_screen());
            lv_refr_now(lv_display_get_default());
            process_lvgl(16);
        }
        std::string failures;
        for (const auto& line : capture.lines())
            if (line.find("Check failed") != std::string::npos)
                failures += line;
        INFO(failures);
        CHECK(failures.empty());
    }

    panel.on_deactivate(DeactivateReason::NavigateAway);
    lv_obj_delete(root);
    helix::ui::UpdateQueue::instance().drain();
    panel.deinit_subjects();
    helix::ui::UpdateQueue::instance().drain();
}
