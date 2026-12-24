// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "lvgl.h"

#if HELIX_HAS_CAMERA

#include "ui_choice_subject.h"
#include "ui_nav_manager.h"

#include "../test_fixtures.h"
#include "../test_helpers/camera_settings_overlay_test_access.h"
#include "app_globals.h"
#include "camera_settings_overlay.h"
#include "core/update_queue.h"
#include "panel_widget_config.h"
#include "printer_capabilities_state.h"
#include "printer_state.h"
#include "scope_exit.h"

#include <array>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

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
        overlay.edit("home", "camera");
        overlay.ensure_subjects();
    }
    ~CameraSettingsFixture() override {
        wc_.page_entries_mut(0) = saved_;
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

TEST_CASE_METHOD(CameraSettingsFixture, "CameraSettingsOverlay: what each pick saves",
                 "[camera][webcam]") {
    struct Row {
        const char* name;
        nlohmann::json stored;
        int shown;          // the row lit before the pick
        int pick;           // the row picked
        const char* source; // empty: the key is absent
        int rotation;
        bool flip_h;
    };
    const Row rows[] = {
        {"the transform carries through a pick",
         {{"source", "Nozzle"}, {"rotation", 90}, {"flip_h", true}, {"kept", 1}},
         1,
         2,
         "Chamber",
         90,
         true},
        {"wrong-typed fields keep their defaults",
         {{"source", 5}, {"rotation", 90.0}, {"flip_h", 1}, {"kept", 1}},
         0,
         1,
         "Nozzle",
         0,
         false},
        {"Automatic removes a source that is gone from the list",
         {{"source", "Bed"}, {"kept", 1}},
         0,
         0,
         "",
         0,
         false},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        Access::load_config(overlay, row.stored);
        Access::publish_sources(overlay, {cam("Nozzle"), cam("Chamber", "webrtc-go2rtc")});
        CHECK(picked() == row.shown);
        Access::select_source(overlay, row.pick);
        CHECK(picked() == row.pick);

        CHECK(saved().contains("source") == (*row.source != '\0'));
        CHECK(saved().value("source", "") == row.source);
        CHECK(saved().value("rotation", -1) == row.rotation);
        CHECK(saved().value("flip_h", !row.flip_h) == row.flip_h);
        CHECK(saved().value("flip_v", true) == false);
        CHECK(saved().value("kept", 0) == 1); // a key the panel does not own
    }
}

TEST_CASE_METHOD(CameraSettingsFixture,
                 "CameraSettingsOverlay: the open panel lists the cameras and saves each tap",
                 "[camera][webcam]") {
    NavigationManager::instance().init();
    ScopeExit close([this] {
        overlay.destroy_overlay_ui();
        NavigationManager::instance().deinit_subjects();
    });
    REQUIRE(overlay.show(test_screen()));
    overlay.on_activate();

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

    // The note under the picture follows the pick: the Nozzle streams, the
    // WebRTC camera says which video it sends.
    CHECK(value("cam_source_why_shown") == 0);
    lv_obj_send_event(lv_obj_get_child(list, 2), LV_EVENT_CLICKED, nullptr);
    CHECK(saved().value("source", "") == "Chamber");
    CHECK(value("cam_source_why_shown") == 1);
    CHECK(std::string(lv_subject_get_string(lv_xml_get_subject(nullptr, "cam_source_why")))
              .find("WebRTC") != std::string::npos);

    const auto tap = [this](const char* button) {
        lv_obj_send_event(lv_obj_find_by_name(overlay.get_root(), button), LV_EVENT_CLICKED,
                          nullptr);
    };
    tap("btn_rot_270");
    CHECK(saved().value("rotation", 0) == 270);
    CHECK(value("cam_rotation") == 270);
    tap("btn_flip_h");
    tap("btn_flip_v");
    tap("btn_flip_h");
    CHECK(saved().value("flip_h", true) == false);
    CHECK(saved().value("flip_v", false) == true);
    CHECK(saved().value("source", "") == "Chamber");
}

TEST_CASE_METHOD(CameraSettingsFixture,
                 "CameraSettingsOverlay: covered or asleep, the panel lets the camera go",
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

    REQUIRE(overlay.show(test_screen()));
    drain();
    REQUIRE(overlay.is_visible());
    REQUIRE(Access::has_stream(overlay));

    SECTION("another screen on top") {
        lv_obj_t* cover = lv_obj_create(test_screen());
        nav.register_overlay_instance(cover, nullptr);
        nav.push_overlay(cover);
        drain();
        CHECK_FALSE(Access::has_stream(overlay));
        nav.go_back();
        drain();
    }
    SECTION("the display asleep") {
        nav.suspend_active(DeactivateReason::Suspended);
        drain();
        CHECK_FALSE(Access::has_stream(overlay));
        nav.resume_active();
        drain();
    }
    CHECK(overlay.is_visible());
    CHECK(Access::has_stream(overlay));
}

#endif // HELIX_HAS_CAMERA
