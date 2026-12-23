// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_filament_buffer_widget.cpp
 * @brief The Filament Buffer home widget: its registry row, its gate, and
 *        what it shows at 1x1 and 2x1.
 */

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/ams_state_test_access.h"
#include "../test_helpers/buffer_infos.h"
#include "../test_helpers/panel_widget_size_harness.h"
#include "ams_state.h"
#include "grid_layout.h"
#include "panel_widget_manager.h"
#include "panel_widget_registry.h"
#include "src/ui/panel_widgets/filament_buffer_widget.h"

#include <string>

#include "../catch_amalgamated.hpp"

using namespace helix;

namespace {
constexpr int kCell = GridLayout::TRACKS_PER_CELL;

bool hidden(lv_obj_t* obj) {
    REQUIRE(obj != nullptr);
    return lv_obj_is_hidden(obj);
}
std::string text(lv_obj_t* obj) {
    REQUIRE(obj != nullptr);
    return lv_label_get_text(obj);
}
} // namespace

TEST_CASE_METHOD(LVGLUITestFixture, "filament_buffer: what each size and reading shows",
                 "[filament_buffer][multi_instance]") {
    PanelWidgetManager::instance().init_widget_subjects();
    auto& ams = AmsState::instance();
    ams.init_subjects(true);
    const auto* def = find_widget_def("filament_buffer");
    REQUIRE(def != nullptr);

    PanelWidgetHarness<FilamentBufferWidget> narrow(test_screen(), "filament_buffer");
    PanelWidgetHarness<FilamentBufferWidget> wide(test_screen(), "filament_buffer:2");
    AmsStateTestAccess::sync_buffer(ams, test::fps_units({0.71f}), 0);
    narrow.resize(def->colspan, def->rowspan, 112, 112);
    wide.resize(2 * kCell, def->rowspan, 240, 112);

    // 1x1: slider, short number and label, no trace, lean or target.
    CHECK_FALSE(hidden(narrow.child("buffer_slider_box")));
    CHECK(hidden(narrow.child("buffer_trace")));
    CHECK(hidden(narrow.child("buffer_lean")));
    CHECK(hidden(narrow.child("buffer_target")));
    CHECK(text(narrow.child("buffer_label")) == "FPS");
    CHECK_FALSE(hidden(narrow.child("buffer_value_short")));
    CHECK(text(narrow.child("buffer_value_short")) == "71%");
    CHECK(hidden(narrow.child("buffer_value")));
    // 2x1 adds the trace and the lean in words.
    CHECK_FALSE(hidden(wide.child("buffer_trace")));
    CHECK_FALSE(hidden(wide.child("buffer_lean")));
    CHECK(text(wide.child("buffer_lean")) == "Running loose");
    CHECK_FALSE(hidden(wide.child("buffer_target")));
    CHECK(text(wide.child("buffer_target")) == "target 50%");

    // No set point: the number alone.
    AmsStateTestAccess::sync_buffer(ams, test::fps_units({0.71f}, -1.0f), 0);
    CHECK(hidden(wide.child("buffer_slider_box")));
    CHECK(hidden(wide.child("buffer_trace")));
    CHECK(hidden(wide.child("buffer_target")));
    CHECK(hidden(wide.child("buffer_label")));
    CHECK(text(wide.child("buffer_value")) == "Pressure: 71%");
    CHECK(hidden(narrow.child("buffer_slider_box")));
    CHECK_FALSE(hidden(narrow.child("buffer_label")));
    CHECK(text(narrow.child("buffer_value_short")) == "71%");
    CHECK(hidden(narrow.child("buffer_value")));

    AmsStateTestAccess::sync_buffer(ams, AmsSystemInfo{}, 0);
    AmsStateTestAccess::clear_buffer_traces(ams);
}
