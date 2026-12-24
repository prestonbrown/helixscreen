// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "lvgl.h"

#if HELIX_HAS_CAMERA

#include "ui_choice_subject.h"
#include "ui_nav_manager.h"

#include "../test_fixtures.h"
#include "../test_helpers/camera_view_test_access.h"
#include "app_globals.h"
#include "camera_settings_overlay.h"
#include "camera_view_settings.h"
#include "config.h"
#include "core/update_queue.h"
#include "panel_widget_config.h"
#include "panel_widget_manager.h"
#include "printer_capabilities_state.h"
#include "printer_state.h"
#include "scope_exit.h"

#include <array>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

/// Friend access to the inputs a printer would give, and to the picture's view.
class helix::CameraSettingsOverlayTestAccess {
  public:
    static void publish_sources(CameraSettingsOverlay& o, const std::vector<WebcamInfo>& cams) {
        o.publish_sources(cams);
    }
    static const CameraView& view(const CameraSettingsOverlay& o) {
        return o.view_;
    }
};

using namespace helix;
using Access = helix::CameraSettingsOverlayTestAccess;

namespace {

WebcamInfo cam(const std::string& name, const std::string& service = "mjpegstreamer") {
    WebcamInfo c;
    c.name = name;
    c.service = service;
    c.stream_url = "/" + name + "/?action=stream";
    c.snapshot_url = "/" + name + "/?action=snapshot";
    return c;
}

/// The settings panel on a "home" layout holding one camera tile, whose saved
/// config is what every change must reach.
class CameraSettingsFixture : public XMLTestFixture {
  public:
    CameraSettingsFixture() {
        if (wc_.page_count() == 0) {
            wc_.add_page();
        }
        saved_ = wc_.page_entries(0);
        PanelWidgetEntry tile;
        tile.id = "camera";
        tile.enabled = true;
        wc_.page_entries_mut(0) = {tile};
        clear_camera_views();
        overlay.edit("home", "camera");
        overlay.ensure_subjects();
    }
    ~CameraSettingsFixture() override {
        wc_.page_entries_mut(0) = saved_;
        clear_camera_views();
    }

    static void clear_camera_views() {
        Config* cfg = Config::get_instance();
        cfg->get_json(cfg->df() + "camera_views") = nlohmann::json::object();
    }

    nlohmann::json saved() const {
        return wc_.get_widget_config("camera");
    }
    static int picked() {
        return lv_subject_get_int(helix::ui::choice_subject("cam_source_choice"));
    }
    static int value(const char* subject) {
        return lv_subject_get_int(lv_xml_get_subject(nullptr, subject));
    }

    CameraSettingsOverlay overlay;

  private:
    PanelWidgetConfig& wc_ = cached_panel_widget_config("home");
    std::vector<PanelWidgetEntry> saved_;
};

} // namespace

TEST_CASE_METHOD(CameraSettingsFixture,
                 "CameraSettingsOverlay: the open panel lists the cameras and saves each tap",
                 "[camera][webcam]") {
    NavigationManager::instance().init();
    ScopeExit close([this] {
        overlay.destroy_overlay_ui();
        NavigationManager::instance().deinit_subjects();
    });
    // A source that is gone reads as Automatic; a wrong-typed field keeps its default,
    // and a key the panel does not own survives every save.
    helix::PanelWidgetManager::instance().save_widget_config("home", "camera",
                                                             {{"source", "Gone"}, {"kept", 1}});
    camera_views::save("Nozzle", {90, false, false});
    REQUIRE(overlay.show(test_screen()));
    overlay.on_activate();
    CHECK(picked() == 0);

    WebcamInfo local; // discovery's loopback probe result: unnamed, not pickable
    local.snapshot_url = "http://127.0.0.1:8080/?action=snapshot";
    WebcamInfo down = cam("Toolhead");
    down.unavailable_reason = "service not running: crowsnest (failed/failed)";
    Access::publish_sources(overlay, {cam("Nozzle"), local, cam("Chamber", "webrtc-go2rtc"), down});

    lv_obj_t* list = lv_obj_find_by_name(overlay.get_root(), "cam_source_list");
    REQUIRE(list != nullptr);
    const std::pair<const char*, const char*> rows[] = {{"Automatic", ""},
                                                        {"Nozzle", ""},
                                                        {"Chamber", "Snapshot only"},
                                                        {"Toolhead", "Unavailable"}};
    REQUIRE(lv_obj_get_child_count(list) == std::size(rows));
    const auto part = [list](int row, const char* name) {
        return lv_obj_find_by_name(lv_obj_get_child(list, row), name);
    };
    for (int i = 0; i < static_cast<int>(std::size(rows)); ++i) {
        CHECK(std::string(lv_label_get_text(part(i, "option_label"))) == rows[i].first);
        CHECK(std::string(lv_label_get_text(part(i, "option_value"))) == rows[i].second);
    }

    // Automatic shows the Nozzle, so its settings are the ones up.
    CHECK(value("cam_rotation") == 90);

    // The note under the picture follows the pick: the Nozzle streams, the
    // WebRTC camera says which video it sends.
    CHECK(value("cam_source_why_shown") == 0);
    lv_obj_send_event(lv_obj_get_child(list, 2), LV_EVENT_CLICKED, nullptr);
    CHECK(saved().value("source", "") == "Chamber");
    CHECK(value("cam_rotation") == 0);
    CHECK(std::string(lv_subject_get_string(lv_xml_get_subject(nullptr, "cam_view_for")))
              .find("Chamber") != std::string::npos);
    CHECK(picked() == 2);
    CHECK(value("cam_source_why_shown") == 1);
    CHECK(std::string(lv_subject_get_string(lv_xml_get_subject(nullptr, "cam_source_why")))
              .find("WebRTC") != std::string::npos);

    const auto tap = [this](const char* button) {
        lv_obj_send_event(lv_obj_find_by_name(overlay.get_root(), button), LV_EVENT_CLICKED,
                          nullptr);
    };
    tap("btn_rot_270");
    CHECK(camera_views::saved("Chamber")->rotation == 270);
    CHECK(value("cam_rotation") == 270);
    tap("btn_flip_h");
    tap("btn_flip_v");
    tap("btn_flip_h");
    CHECK_FALSE(camera_views::saved("Chamber")->flip_h);
    CHECK(camera_views::saved("Chamber")->flip_v);
    CHECK(camera_views::saved("Nozzle")->rotation == 90);
    CHECK(saved().value("kept", 0) == 1);
    lv_obj_send_event(lv_obj_get_child(list, 0), LV_EVENT_CLICKED, nullptr);
    CHECK_FALSE(saved().contains("source")); // Automatic
}

TEST_CASE_METHOD(
    CameraSettingsFixture,
    "CameraSettingsOverlay: one stream passes between tile and panel, none when covered",
    "[camera][webcam]") {
    const auto drain = [this] {
        for (int i = 0; i < 4; ++i) {
            helix::ui::UpdateQueue::instance().drain();
            process_lvgl(5); // the next tick
        }
    };
    auto& nav = NavigationManager::instance();
    nav.init();
    std::array<lv_obj_t*, kUiPanelCount> roots{};
    for (auto& root : roots) {
        root = lv_obj_create(test_screen());
    }
    nav.set_panels(roots.data());
    auto& printer = get_printer_state().capabilities_state();
    printer.set_webcam_available(true, "http://127.0.0.1:9/stream", ""); // refuses connections
    drain();
    ScopeExit close([&] {
        overlay.destroy_overlay_ui();
        printer.set_webcam_available(false);
        drain();
        nav.deinit_subjects();
    });

    // The tile's view leaves as the panel is pushed; the panel has joined it by then.
    const auto join = [](CameraView& v) { v.start("", {}, nullptr, nullptr); };
    const CameraView& panel = Access::view(overlay);
    CameraView tile;
    join(tile);
    REQUIRE(overlay.show(test_screen()));
    const CameraFanOut* stream = CameraViewTestAccess::fan_out(tile);
    REQUIRE(CameraViewTestAccess::fan_out(panel) == stream);
    tile.stop({});
    drain();
    REQUIRE(overlay.is_visible());
    REQUIRE(panel.has_stream());

    SECTION("another screen on top") {
        lv_obj_t* cover = lv_obj_create(test_screen());
        nav.register_overlay_instance(cover, nullptr);
        nav.push_overlay(cover);
        drain();
        CHECK_FALSE(panel.has_stream());
        nav.go_back();
        drain();
    }
    SECTION("the display asleep") {
        nav.suspend_active(DeactivateReason::Suspended);
        drain();
        CHECK_FALSE(panel.has_stream());
        nav.resume_active();
        drain();
    }
    CHECK(overlay.is_visible());
    REQUIRE(panel.has_stream());

    // On the way back the tile joins before the panel leaves.
    stream = CameraViewTestAccess::fan_out(panel);
    nav.go_back();
    helix::ui::UpdateQueue::instance().drain();
    join(tile);
    CHECK(CameraViewTestAccess::fan_out(tile) == stream);
    drain();
    tile.stop({});
}

#endif // HELIX_HAS_CAMERA
