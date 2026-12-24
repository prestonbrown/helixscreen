// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_widget_size_camera.cpp
 * @brief camera picks icon, compact or live form from its pixel width and track span, and starts
 *        or stops its MJPEG stream only when it crosses that edge.
 */

#include "lvgl.h"
#include "panel_widget.h"
#include "panel_widget_registry.h"
#include "printer_capabilities_state.h"

#include "../catch_amalgamated.hpp"

#if HELIX_HAS_CAMERA

#include "ui_breakpoint.h"
#include "ui_nav_manager.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/camera_widget_test_access.h"
#include "../test_helpers/navigation_manager_test_access.h"
#include "../test_helpers/panel_widget_size_harness.h"
#include "app_globals.h"
#include "core/update_queue.h"
#include "display_settings_manager.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "panel_widget_manager.h"
#include "panel_widget_size.h"
#include "printer_state.h"
#include "src/ui/panel_widgets/camera_widget.h"
#include "theme_manager.h"

using namespace helix;
using namespace helix::widget_size;

namespace {

constexpr const char* kIconFormStreamUrl = "http://127.0.0.1:9/stream";

/// A printer with one webcam that refuses connections, so a stream the widget
/// starts is real (CameraView holds it) without any traffic, and a navigation
/// stack the fullscreen view can push onto.
class CameraIconFormFixture : public LVGLUITestFixture {
  public:
    CameraIconFormFixture() {
        animations_were_enabled_ = DisplaySettingsManager::instance().get_animations_enabled();
        DisplaySettingsManager::instance().set_animations_enabled(false);
        home_ = lv_obj_create(test_screen());
        lv_obj_t* panels[kUiPanelCount] = {nullptr};
        panels[static_cast<int>(PanelId::Home)] = home_;
        NavigationManager::instance().set_panels(panels);
        get_printer_state().capabilities_state().set_webcam_available(true, kIconFormStreamUrl, "");
        helix::ui::UpdateQueue::instance().drain_until_empty();
        PanelWidgetManager::instance().init_widget_subjects();
    }
    ~CameraIconFormFixture() override {
        NavigationManagerTestAccess::set_panel_stack(NavigationManager::instance(), {home_});
        get_printer_state().capabilities_state().set_webcam_available(false);
        helix::ui::UpdateQueue::instance().drain_until_empty();
        DisplaySettingsManager::instance().set_animations_enabled(animations_were_enabled_);
    }

  private:
    lv_obj_t* home_ = nullptr;
    bool animations_were_enabled_ = true;
};

} // namespace

TEST_CASE_METHOD(CameraIconFormFixture,
                 "camera: compact or live follows width alone, one stream start or stop per edge",
                 "[1563][camera][widget_size]") {
    PanelWidgetHarness<CameraWidget> h(test_screen(), "camera");
    lv_obj_t* image = h.child("camera_image");
    lv_obj_t* overlay = h.child("camera_overlay");
    lv_obj_t* status = h.child("camera_status");
    REQUIRE(image != nullptr);
    REQUIRE(overlay != nullptr);
    REQUIRE(status != nullptr);
    h.widget().on_activate();
    process_lvgl(30);
    REQUIRE(h.widget().streaming());
    // Entering compact drops the last frame.
    lv_image_set_src(image, "A:assets/images/helix-icon-64.png");
    REQUIRE(lv_image_get_src(image) != nullptr);

    struct Row {
        const char* name;
        int cols, rows, width, height;
        bool live;
    };
    const Row rows[] = {
        {"4x4 tracks under the width floor", 4, 4, w_normal() - 1, h_tall() - 1, false},
        {"same width, other spans", 6, 6, w_normal() - 1, h_tall() - 1, false},
        // Height never earns a stream: one column stays compact however tall.
        {"large 1x1", 2, 2, 107, 141, false},
        {"xlarge 1x1", 2, 2, 134, 169, false},
        {"micro 1x2", 2, 4, 70, 131, false},
        // Nor does a short row take it from two columns.
        {"medium 2x1", 4, 2, 233, 112, true},
        {"portrait 2x1", 4, 2, 309, 106, true},
        {"back to large 1x1", 2, 2, 107, 141, false},
        {"one whole cell at the wide width", 2, 2, w_wide(), h_taller(), true},
    };
    bool was_live = true;
    for (const Row& row : rows) {
        INFO(row.name);
        const int starts = CameraWidgetTestAccess::start_stream_calls(h.widget());
        const int stops = CameraWidgetTestAccess::stop_stream_calls(h.widget());
        h.resize(row.cols, row.rows, row.width, row.height);
        process_lvgl(30);
        if (!row.live) {
            CHECK_FALSE(lv_obj_is_hidden(overlay));
        }
        CHECK(lv_obj_is_hidden(status) != row.live);
        CHECK(h.widget().streaming() == row.live);
        CHECK(CameraWidgetTestAccess::start_stream_calls(h.widget()) - starts ==
              (row.live && !was_live ? 1 : 0));
        CHECK(CameraWidgetTestAccess::stop_stream_calls(h.widget()) - stops ==
              (!row.live && was_live ? 1 : 0));
        if (&row == &rows[0]) {
            CHECK(lv_image_get_src(image) == nullptr);
        }
        was_live = row.live;
    }
}

TEST_CASE_METHOD(CameraIconFormFixture,
                 "camera: under one whole cell it is a glyph button with no stream",
                 "[camera][widget_size]") {
    PanelWidgetHarness<CameraWidget> h(test_screen(), "camera");
    lv_obj_t* glyph = h.child("camera_icon_form");
    lv_obj_t* live = h.child("camera_live");
    REQUIRE(glyph != nullptr);
    REQUIRE(live != nullptr);

    // The one-track strip at 800x480, active the way the home panel makes it.
    h.resize(1, 1, 54, 53);
    h.widget().on_activate();
    process_lvgl(30);

    CHECK_FALSE(lv_obj_is_hidden(glyph));
    CHECK(lv_obj_is_hidden(live));
    CHECK_FALSE(h.widget().streaming());

    // Half a cell on one axis is still under a cell.
    for (auto [cols, rows] : {std::pair{1, 2}, std::pair{2, 1}, std::pair{1, 4}}) {
        h.resize(cols, rows, 108, 108);
        process_lvgl(10);
        INFO(cols << "x" << rows << " tracks");
        CHECK_FALSE(lv_obj_is_hidden(glyph));
        CHECK_FALSE(h.widget().streaming());
    }

    // Grown to the default 4x4 tracks, the live view streams.
    h.resize(4, 4, w_wide(), h_taller());
    process_lvgl(30);
    CHECK(lv_obj_is_hidden(glyph));
    CHECK_FALSE(lv_obj_is_hidden(live));
    CHECK(h.widget().streaming());

    // Shrunk back, the stream stops.
    h.resize(1, 1, 54, 53);
    process_lvgl(30);
    CHECK_FALSE(lv_obj_is_hidden(glyph));
    CHECK_FALSE(h.widget().streaming());
}

TEST_CASE_METHOD(CameraIconFormFixture, "camera: tapping the glyph opens the fullscreen view",
                 "[camera][widget_size]") {
    PanelWidgetHarness<CameraWidget> h(test_screen(), "camera");
    h.resize(1, 1, 40, 37);
    h.widget().on_activate();
    process_lvgl(10);
    REQUIRE(CameraWidgetTestAccess::standalone_view() == nullptr);

    lv_obj_t* button = h.child("camera_icon_button");
    REQUIRE(button != nullptr);
    lv_obj_send_event(button, LV_EVENT_CLICKED, nullptr);

    REQUIRE(CameraWidgetTestAccess::standalone_view() != nullptr);
    CHECK(CameraWidgetTestAccess::standalone_view()->has_stream());

    // Closing it leaves the glyph streaming nothing.
    helix::nav::go_back();
    helix::ui::UpdateQueue::instance().drain_until_empty();
    process_lvgl(20);
    helix::ui::UpdateQueue::instance().drain_until_empty();
    CHECK(CameraWidgetTestAccess::standalone_view() == nullptr);
    CHECK_FALSE(h.widget().streaming());
}

TEST_CASE_METHOD(CameraIconFormFixture, "camera: a webcam discovered later starts the stream",
                 "[camera]") {
    auto& caps = get_printer_state().capabilities_state();
    caps.set_webcam_available(false);
    helix::ui::UpdateQueue::instance().drain_until_empty();
    PanelWidgetHarness<CameraWidget> h(test_screen(), "camera");
    h.resize(4, 4, w_wide(), h_taller());
    h.widget().on_activate();
    REQUIRE_FALSE(h.widget().streaming());

    caps.set_webcam_available(true, kIconFormStreamUrl, "");
    helix::ui::UpdateQueue::instance().drain_until_empty();
    process_lvgl(30);
    CHECK(h.widget().streaming());
}

#endif // HELIX_HAS_CAMERA
