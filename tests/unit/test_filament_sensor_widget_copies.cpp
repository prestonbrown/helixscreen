// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_filament_sensor_widget_copies.cpp
 * @brief Two Filament Sensor tiles, each mirroring the sensor role its own config picked.
 */

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/panel_widget_size_harness.h"
#include "../test_helpers/scoped_widget_labels.h"
#include "core/update_queue.h"
#include "filament_sensor_manager.h"
#include "src/ui/panel_widgets/filament_sensor_widget.h"

#include <lvgl.h>
#include <string>

#include "../catch_amalgamated.hpp"

using namespace helix;

namespace {

constexpr int kTilePx = 240;

/// The caption the tile draws: its one state label left shown.
std::string shown_caption(lv_obj_t* root) {
    std::string caption;
    const uint32_t count = lv_obj_get_child_count(root);
    for (uint32_t i = 0; i < count; ++i) {
        lv_obj_t* child = lv_obj_get_child(root, static_cast<int32_t>(i));
        if (lv_obj_check_type(child, &lv_label_class) && !lv_obj_is_hidden(child))
            caption += lv_label_get_text(child);
    }
    return caption;
}

void set_role(const char* name, int value) {
    lv_subject_t* subject = lv_xml_get_subject(nullptr, name);
    REQUIRE(subject != nullptr);
    lv_subject_set_int(subject, value);
    // The tiles mirror their role through a deferred observer.
    helix::ui::UpdateQueue::instance().drain();
}

} // namespace

TEST_CASE_METHOD(LVGLUITestFixture, "two filament tiles each show the sensor role they picked",
                 "[filament][panel_widget][multi_instance]") {
    test::ScopedWidgetLabelsShown labels;
    FilamentSensorManager::instance().init_subjects();
    register_filament_sensor_widget();
    set_role("filament_runout_detected", 1);
    set_role("filament_toolhead_detected", 0);

    PanelWidgetHarness<FilamentSensorWidget> runout(
        test_screen(), HarnessConfig{{{"source", "runout"}}}, "filament");
    PanelWidgetHarness<FilamentSensorWidget> toolhead(
        test_screen(), HarnessConfig{{{"source", "toolhead"}}}, "filament:2");
    runout.resize(2, 2, kTilePx, kTilePx);
    toolhead.resize(2, 2, kTilePx, kTilePx);
    helix::ui::UpdateQueue::instance().drain();

    CHECK(shown_caption(runout.root()) == "Loaded");
    CHECK(shown_caption(toolhead.root()) == "Empty");

    // Each follows its own role as that role changes.
    set_role("filament_toolhead_detected", 1);
    set_role("filament_runout_detected", 0);
    CHECK(shown_caption(runout.root()) == "Empty");
    CHECK(shown_caption(toolhead.root()) == "Loaded");
}
