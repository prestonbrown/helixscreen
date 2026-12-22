// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "lvgl.h"
#include "printer_capabilities_state.h"

#include "hv/json.hpp"

#if HELIX_HAS_CAMERA

#include "../lvgl_test_fixture.h"
#include "../test_helpers/camera_widget_test_access.h"
#include "app_globals.h"
#include "camera_stream.h"
#include "core/update_queue.h"
#include "printer_state.h"
#include "src/ui/panel_widgets/camera_widget.h"

#include "../catch_amalgamated.hpp"

using namespace helix;

namespace {

WebcamInfo mjpeg(const std::string& name, const std::string& path) {
    WebcamInfo cam;
    cam.name = name;
    cam.service = "mjpegstreamer";
    cam.stream_url = path + "?action=stream";
    cam.snapshot_url = path + "?action=snapshot";
    return cam;
}

/// The global PrinterState is process-wide: publish a list, and put it back
/// to "no webcam" on the way out so a later test starts from what it expects.
struct WebcamListScope {
    explicit WebcamListScope(std::vector<WebcamInfo> cams) {
        get_printer_state().capabilities_state().set_webcams(std::move(cams));
        helix::ui::UpdateQueue::instance().drain();
    }
    ~WebcamListScope() {
        get_printer_state().capabilities_state().set_webcam_available(false);
        helix::ui::UpdateQueue::instance().drain();
    }
};

} // namespace

TEST_CASE_METHOD(LVGLTestFixture,
                 "CameraStream::resolve_from_printer takes a usable source, else the auto-pick",
                 "[camera][webcam]") {
    const WebcamInfo nozzle = mjpeg("Nozzle", "/nozzle/");
    const WebcamInfo bed = mjpeg("Bed", "/bed/");
    WebcamInfo bed_down = bed;
    bed_down.unavailable_reason = "service not running: crowsnest (failed/failed)";
    struct Row {
        const char* name;
        std::vector<WebcamInfo> cams;
        const char* source;
        const char* picked; // empty: nothing
        const char* url;
    };
    const Row rows[] = {
        {"named camera", {nozzle, bed}, "Bed", "Bed", "/bed/?action=stream"},
        {"no preference", {nozzle, bed}, "", "Nozzle", "/nozzle/?action=stream"},
        {"named camera absent", {nozzle}, "Bed", "Nozzle", "/nozzle/?action=stream"},
        {"its service down", {nozzle, bed_down}, "Bed", "Nozzle", "/nozzle/?action=stream"},
        {"no cameras, named", {}, "Bed", "", ""},
        {"no cameras, no preference", {}, "", "", ""},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        WebcamListScope scope(row.cams);
        auto feed = CameraStream::resolve_from_printer(row.source);
        REQUIRE(feed.has_value() == (*row.picked != '\0'));
        if (feed) {
            CHECK(feed->name == row.picked);
            CHECK(feed->stream_url == row.url);
        }
    }
}

TEST_CASE_METHOD(LVGLTestFixture, "CameraWidget reads its source from the per-widget config",
                 "[camera][webcam]") {
    CameraWidget w("camera");
    CHECK(CameraWidgetTestAccess::configured_source(w).empty());

    w.set_config({{"rotation", 90}, {"source", "Bed"}});
    CHECK(CameraWidgetTestAccess::configured_source(w) == "Bed");
    // Nothing is streaming, so a config change asks nothing of the stream.
    CHECK_FALSE(CameraWidgetTestAccess::has_stream(w));
    CHECK(CameraWidgetTestAccess::stop_stream_calls(w) == 0);

    w.set_config({{"source", 42}}); // wrong type reads as no preference
    CHECK(CameraWidgetTestAccess::configured_source(w).empty());
}

#endif // HELIX_HAS_CAMERA
