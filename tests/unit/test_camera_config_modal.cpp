// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "lvgl.h"

#if HELIX_HAS_CAMERA

#include "../lvgl_test_fixture.h"
#include "../test_helpers/camera_config_modal_test_access.h"
#include "camera_config_modal.h"

#include <memory>

#include "../catch_amalgamated.hpp"

using helix::CameraConfigModal;
using Access = helix::CameraConfigModalTestAccess;

namespace {

// A panel no dashboard has, so on_ok()'s write to PanelWidgetManager finds
// no widget entry and touches nothing on disk; the on_save callback carries
// the config the modal built.
constexpr const char* kTestPanel = "camera_config_modal_test";

WebcamInfo cam(const std::string& name, const std::string& service = "mjpegstreamer") {
    WebcamInfo c;
    c.name = name;
    c.service = service;
    c.stream_url = "/" + name + "/?action=stream";
    c.snapshot_url = "/" + name + "/?action=snapshot";
    return c;
}

} // namespace

TEST_CASE_METHOD(LVGLTestFixture, "CameraConfigModal: what Save stores for each pick",
                 "[camera][modal][webcam]") {
    struct Row {
        const char* name;
        nlohmann::json stored;
        int pick;           // -1: Save without picking
        int active;         // the row shown as picked at Save
        const char* source; // empty: the key is absent
        int rotation;
        bool flip_h;
    };
    const Row rows[] = {
        // "Bed" is not in the list (rediscovered without it): the preference stays.
        {"a stored source and transform carry through",
         {{"source", "Bed"}, {"rotation", 90}, {"flip_h", true}},
         -1,
         0,
         "Bed",
         90,
         true},
        {"wrong-typed fields keep their defaults",
         {{"source", 5}, {"rotation", 90.0}, {"flip_h", 1}},
         -1,
         0,
         "",
         0,
         false},
        {"a stored name shows as picked", {{"source", "Nozzle"}}, -1, 1, "Nozzle", 0, false},
        {"picking a row writes its name", nlohmann::json::object(), 2, 2, "Chamber", 0, false},
        {"Automatic removes the source key", {{"source", "Nozzle"}}, 0, 0, "", 0, false},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        nlohmann::json saved;
        CameraConfigModal modal("camera", kTestPanel,
                                [&saved](const nlohmann::json& config) { saved = config; });
        Access::load_config(modal, row.stored);
        Access::publish_sources(modal, {cam("Nozzle"), cam("Chamber", "webrtc-go2rtc")});
        if (row.pick >= 0) {
            Access::select_source(modal, row.pick);
        }
        for (int i = 0; i < 3; ++i) {
            CAPTURE(i);
            CHECK(Access::row_active(modal, i) == (i == row.active ? 1 : 0));
        }
        Access::ok(modal);

        REQUIRE(saved.is_object());
        CHECK(saved.contains("source") == (*row.source != '\0'));
        CHECK(saved.value("source", "") == row.source);
        CHECK(saved.value("rotation", -1) == row.rotation);
        CHECK(saved.value("flip_h", !row.flip_h) == row.flip_h);
        CHECK(saved.value("flip_v", true) == false);
    }
}

TEST_CASE_METHOD(LVGLTestFixture, "CameraConfigModal: rows mirror the named webcams",
                 "[camera][modal][webcam]") {
    CameraConfigModal modal("camera", kTestPanel);
    Access::load_config(modal, nlohmann::json::object());

    WebcamInfo local; // discovery's loopback probe result: unnamed, not pickable
    local.snapshot_url = "http://127.0.0.1:8080/?action=snapshot";
    WebcamInfo down = cam("Toolhead");
    down.unavailable_reason = "service not running: crowsnest (failed/failed)";

    Access::publish_sources(modal, {cam("Nozzle"), local, cam("Chamber", "webrtc-go2rtc"), down});

    CHECK(Access::source_count(modal) == 4); // Automatic + three named
    CHECK(std::string(Access::row_name(modal, 0)) == "Automatic");
    CHECK(std::string(Access::row_name(modal, 1)) == "Nozzle");
    CHECK(std::string(Access::row_note(modal, 1)).empty());
    CHECK(std::string(Access::row_name(modal, 2)) == "Chamber");
    CHECK(std::string(Access::row_note(modal, 2)) == "Snapshot only");
    CHECK(std::string(Access::row_name(modal, 3)) == "Toolhead");
    CHECK(std::string(Access::row_note(modal, 3)) == "Unavailable");
    CHECK(std::string(Access::row_name(modal, 4)).empty());

    // The note under the picker follows the pick: Automatic is the Nozzle
    // (streams), the WebRTC camera says which video it sends.
    CHECK(Access::why_shown(modal) == 0);
    Access::select_source(modal, 2);
    CHECK(Access::why_shown(modal) == 1);
    CHECK(std::string(Access::why(modal)).find("WebRTC") != std::string::npos);
    Access::select_source(modal, 0);
    CHECK(Access::why_shown(modal) == 0);
    Access::publish_sources(modal, {cam("Camera", "somethingnew")});
    CHECK(Access::why_shown(modal) == 1);
    CHECK(std::string(Access::why(modal)).find("isn't supported") != std::string::npos);

    // A saved name no row carries reads as Automatic in the picker.
    Access::load_config(modal, {{"source", "Gone"}});
    CHECK(Access::row_active(modal, 0) == 1);
    CHECK(Access::source(modal) == "Gone");
}

TEST_CASE_METHOD(LVGLTestFixture, "CameraConfigModal: destroying the modal withdraws its XML names",
                 "[camera][modal][xml_name]") {
    {
        CameraConfigModal modal("camera", kTestPanel, [](const nlohmann::json&) {});
        REQUIRE(lv_xml_get_subject(nullptr, "cam_rot_0_active") != nullptr);
        REQUIRE(lv_xml_get_subject(nullptr, "cam_source_0_name") != nullptr);
    }
    CHECK(lv_xml_get_subject(nullptr, "cam_rot_0_active") == nullptr);
    CHECK(lv_xml_get_subject(nullptr, "cam_source_0_name") == nullptr);
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "CameraConfigModal: reopening before the old modal is freed keeps the new names",
                 "[camera][modal][xml_name]") {
    auto first =
        std::make_unique<CameraConfigModal>("camera", kTestPanel, [](const nlohmann::json&) {});
    CameraConfigModal second("camera", kTestPanel, [](const nlohmann::json&) {});
    lv_subject_t* rot = lv_xml_get_subject(nullptr, "cam_rot_0_active");
    REQUIRE(rot != nullptr);

    first.reset();
    CHECK(lv_xml_get_subject(nullptr, "cam_rot_0_active") == rot);
    CHECK(lv_xml_get_subject(nullptr, "cam_source_0_name") != nullptr);
}

#endif // HELIX_HAS_CAMERA
