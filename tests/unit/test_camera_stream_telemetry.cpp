// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_camera_stream_telemetry.cpp
 * @brief How a camera view session is judged (started, failed, frame rate,
 *        snapshot fallback), and that each session lands in panel_usage under
 *        its webcam service.
 */

#include "../test_helpers/telemetry_manager_test_access.h"
#include "../test_helpers/telemetry_test_fixture.h"
#include "lvgl.h"
#include "system/camera_stream_telemetry.h"
#include "system/telemetry_manager.h"
#include "webcam_service_health.h"

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

#if HELIX_HAS_CAMERA
#include "../lvgl_test_fixture.h"
#include "app_globals.h"
#include "camera_view.h"
#include "core/update_queue.h"
#include "printer_capabilities_state.h"
#include "printer_state.h"
#endif

using json = nlohmann::json;
using namespace helix::camera_telemetry;
using std::chrono::milliseconds;

namespace {

const Clock::time_point kT0{};

Clock::time_point at(int ms) {
    return kT0 + milliseconds(ms);
}

/// A session that saw @p frames frames, the first at @p first_ms (none when negative).
std::unique_ptr<SessionProbe> probe(int first_ms, int frames = 1) {
    auto p = std::make_unique<SessionProbe>(kT0);
    for (int i = 0; i < frames && first_ms >= 0; ++i) {
        p->frame(at(first_ms + i));
    }
    return p;
}

json camera_streams(TelemetryManager& tm) {
    json total = json::object();
    for (const auto& e : tm.get_queue_snapshot()) {
        if (e.value("event", "") == "panel_usage" && e.contains("camera_streams")) {
            for (const auto& [k, v] : e["camera_streams"].items()) {
                total[k] = total.value(k, 0) + v.get<int>();
            }
        }
    }
    return total;
}

} // namespace

TEST_CASE("Camera session: a start fails on an error or a slow first frame, not an early exit",
          "[telemetry][camera_streams]") {
    CHECK_FALSE(summarize(*probe(-1), at(9000), std::nullopt).failed);
    CHECK(summarize(*probe(-1), at(10000), std::nullopt).failed);

    auto errored = probe(-1);
    errored->error();
    CHECK(summarize(*errored, at(500), std::nullopt).failed);

    CHECK_FALSE(summarize(*probe(10000), at(20000), std::nullopt).failed);
    CHECK(summarize(*probe(10001), at(20000), std::nullopt).failed);

    // An error after the first frame is not a failed start.
    auto later = probe(100);
    later->error();
    CHECK_FALSE(summarize(*later, at(500), std::nullopt).failed);
}

TEST_CASE("Camera session: the frame rate counts from the first frame, and short sessions "
          "have none",
          "[telemetry][camera_streams]") {
    // 31 frames over 3 s after the first: 10 fps.
    auto ten = std::make_unique<SessionProbe>(kT0);
    for (int i = 0; i <= 30; ++i) {
        ten->frame(at(1000 + i * 100));
    }
    CHECK(summarize(*ten, at(4000), std::nullopt).fps_bucket == 3u);
    CHECK(summarize(*ten, at(4001), std::nullopt).fps_bucket == 2u);

    CHECK_FALSE(summarize(*probe(1000, 5), at(2999), std::nullopt).fps_bucket.has_value());
    CHECK(summarize(*probe(1000, 1), at(3000), std::nullopt).fps_bucket == 0u);

    CHECK(fps_bucket(0.99) == 0);
    CHECK(fps_bucket(1.0) == 1);
    CHECK(fps_bucket(4.99) == 1);
    CHECK(fps_bucket(5.0) == 2);
    CHECK(fps_bucket(19.99) == 3);
    CHECK(fps_bucket(20.0) == 4);
}

TEST_CASE("Camera session: fallback time runs from the fallback to the end",
          "[telemetry][camera_streams]") {
    CHECK(summarize(*probe(100), at(30000), at(6000)).fallback_sec == 24);
    CHECK(summarize(*probe(100), at(30000), std::nullopt).fallback_sec == 0);
}

TEST_CASE("Camera session: a webcam service reports under its known name or none",
          "[telemetry][camera_streams]") {
    CHECK(helix::webcam::known_service("webrtc-go2rtc") == "webrtcgo2rtc");
    CHECK(helix::webcam::known_service("mjpegstreamer") == "mjpegstreamer");
    CHECK(helix::webcam::known_service("my-home-cam").empty());
}

TEST_CASE_METHOD(TelemetryTestFixture,
                 "Camera session: panel_usage sums sessions per service, and a recovered "
                 "window keeps only known fields",
                 "[telemetry][camera_streams][panel_usage]") {
    auto& tm = TelemetryManager::instance();
    TelemetryManagerTestAccess::disable_network(tm);

    Summary rated;
    rated.fps_bucket = 2;
    rated.fallback_sec = 7;
    Summary failed;
    failed.failed = true;
    tm.notify_camera_session("ustreamer", rated); // telemetry off: not counted

    tm.set_enabled(true);
    tm.notify_panel_changed("home");
    tm.notify_camera_session("ustreamer", rated);
    tm.notify_camera_session("ustreamer", failed);
    tm.record_panel_usage();
    tm.notify_camera_session("other", failed);
    tm.record_panel_usage();
    CHECK(camera_streams(tm) == json{{"ustreamer:starts", 2},
                                     {"ustreamer:start_failures", 1},
                                     {"ustreamer:fps_5_10", 1},
                                     {"ustreamer:fallback_sec", 7},
                                     {"other:starts", 1},
                                     {"other:start_failures", 1}});

    TelemetryManagerTestAccess::simulate_unclean_exit(tm);
    write_file("telemetry_snapshot.json", json{{"boot_id", "oldboot0"},
                                               {"snapshot_seq", 1},
                                               {"app_version", "1.2.0"},
                                               {"persisted_at", "2026-12-01T00:00:00Z"},
                                               {"panel_usage",
                                                {{"session_duration_sec", 60},
                                                 {"camera_streams",
                                                  {{"ustreamer:starts", 1},
                                                   {"ustreamer:frames", 9},
                                                   {"ustreamer:fps_5_10:x", 1},
                                                   {"cam at 10.0.0.5:starts", 1}}}}}}
                                              .dump());
    tm.init(temp_dir().string());
    json recovered;
    for (const auto& e : tm.get_queue_snapshot()) {
        if (e.value("boot_id", "") == "oldboot0") {
            recovered = e;
        }
    }
    REQUIRE(recovered.contains("camera_streams"));
    CHECK(recovered["camera_streams"] == json{{"ustreamer:starts", 1}});
}

#if HELIX_HAS_CAMERA
namespace {

struct CameraViewTelemetryFixture : LVGLTestFixture, TelemetryTestFixture {
    CameraViewTelemetryFixture() {
        get_printer_state().capabilities_state().set_webcam_available(
            true, "http://127.0.0.1:9/stream", "");
        helix::ui::UpdateQueue::instance().drain();
    }
    ~CameraViewTelemetryFixture() override {
        get_printer_state().capabilities_state().set_webcam_available(false);
        helix::ui::UpdateQueue::instance().drain();
    }
};

} // namespace

TEST_CASE_METHOD(CameraViewTelemetryFixture, "Camera session: a camera view reports each session",
                 "[telemetry][camera_streams][camera_view]") {
    auto& tm = TelemetryManager::instance();
    TelemetryManagerTestAccess::disable_network(tm);
    tm.set_enabled(true);
    tm.notify_panel_changed("home");

    helix::CameraView view;
    REQUIRE(view.start("", json::object(), {}, nullptr, nullptr));
    view.stop({});
    view.stop({}); // a second stop is no second session
    tm.record_panel_usage();
    // set_webcam_available() publishes an mjpegstreamer webcam.
    CHECK(camera_streams(tm) == json{{"mjpegstreamer:starts", 1}});
}
#endif
