// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../helix_test_fixture.h"
#include "lvgl.h"
#include "panel_widget.h"
#include "panel_widget_registry.h"

#include "../catch_amalgamated.hpp"

#if HELIX_HAS_CAMERA
#include "../lvgl_test_fixture.h"
#include "../test_helpers/camera_stream_test_access.h"
#include "../test_helpers/camera_widget_test_access.h"
#include "../test_helpers/loopback_http_server.h"
#include "camera_stream.h"
#include "core/update_queue.h"
#include "helix-xml/src/xml/lv_xml.h"

#include <atomic>
#include <chrono>
#include <cstring>
#include <fstream>
#include <iterator>
#include <memory>
#include <new>
#include <thread>
#include <vector>
#endif

using namespace helix;

#if HELIX_HAS_CAMERA

// Decode-time downscaling is gated on tjGetScalingFactors, so a platform with
// no libturbojpeg decodes every frame at full camera resolution and then pays
// for an LVGL software rescale. That was Android until the APK started shipping
// its own libturbojpeg (prestonbrown/helixscreen#1245). The gate is what these
// tests pin down; the table is injected so the result does not depend on
// whether the host running the suite happens to have libturbojpeg installed.
TEST_CASE("CameraStream: decode-time downscale is gated on the turbojpeg scaling table",
          "[camera][1245]") {
    CameraStream stream;

    SECTION("no scaling-factor symbol decodes at full resolution") {
        CameraStreamTestAccess::clear_scaling_factors(stream);
        stream.set_target_size(800, 480);
        auto s = stream.compute_scaled_size(1920, 1080);
        CHECK(s.w == 1920);
        CHECK(s.h == 1080);
    }

    SECTION("smallest factor still covering the target is chosen") {
        CameraStreamTestAccess::install_turbojpeg_scaling_factors(stream);
        stream.set_target_size(800, 480);
        auto s = stream.compute_scaled_size(1920, 1080);
        CHECK(s.w == 960); // 1/2 — 3/8 would be 720x405, under the 800px target
        CHECK(s.h == 540);
    }

    SECTION("a larger target stops at a larger factor") {
        CameraStreamTestAccess::install_turbojpeg_scaling_factors(stream);
        stream.set_target_size(1280, 720);
        auto s = stream.compute_scaled_size(1920, 1080);
        CHECK(s.w == 1440); // 3/4 — 5/8 would be 1200x675, under 1280x720
        CHECK(s.h == 810);
    }

    SECTION("90 degree rotation compares against transposed targets") {
        CameraStreamTestAccess::install_turbojpeg_scaling_factors(stream);
        stream.set_rotation(CameraRotation::Rotate90);
        // Portrait widget: the decoder still sees a landscape frame, so the
        // target must be swapped back into camera space before comparing.
        stream.set_target_size(480, 800);
        auto s = stream.compute_scaled_size(1920, 1080);
        CHECK(s.w == 960);
        CHECK(s.h == 540);
    }

    SECTION("source already below target is never upscaled") {
        CameraStreamTestAccess::install_turbojpeg_scaling_factors(stream);
        stream.set_target_size(1920, 1080);
        auto s = stream.compute_scaled_size(640, 480);
        CHECK(s.w == 640);
        CHECK(s.h == 480);
    }
}

// Pixel copy: stb_image output is RGB and needs the swap to LVGL's BGR; turbojpeg's is BGR.

TEST_CASE("CameraStream: copy_pixels_to_lvgl swaps and flips as asked", "[camera]") {
    // 2x2 source, three bytes a pixel.
    const uint8_t src[12] = {0xAA, 0xBB, 0xCC, 0x11, 0x22, 0x33,
                             0x44, 0x55, 0x66, 0x77, 0x88, 0x99};
    struct Row {
        const char* name;
        bool flip_h, flip_v, swap;
        uint8_t dst[12];
    };
    const Row rows[] = {
        {"straight copy",
         false,
         false,
         false,
         {0xAA, 0xBB, 0xCC, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88, 0x99}},
        {"flip h",
         true,
         false,
         false,
         {0x11, 0x22, 0x33, 0xAA, 0xBB, 0xCC, 0x77, 0x88, 0x99, 0x44, 0x55, 0x66}},
        {"flip v",
         false,
         true,
         false,
         {0x44, 0x55, 0x66, 0x77, 0x88, 0x99, 0xAA, 0xBB, 0xCC, 0x11, 0x22, 0x33}},
        {"swap",
         false,
         false,
         true,
         {0xCC, 0xBB, 0xAA, 0x33, 0x22, 0x11, 0x66, 0x55, 0x44, 0x99, 0x88, 0x77}},
        {"swap, flip h",
         true,
         false,
         true,
         {0x33, 0x22, 0x11, 0xCC, 0xBB, 0xAA, 0x99, 0x88, 0x77, 0x66, 0x55, 0x44}},
        {"swap, flip v",
         false,
         true,
         true,
         {0x66, 0x55, 0x44, 0x99, 0x88, 0x77, 0xCC, 0xBB, 0xAA, 0x33, 0x22, 0x11}},
        {"swap, both flips",
         true,
         true,
         true,
         {0x99, 0x88, 0x77, 0x66, 0x55, 0x44, 0x33, 0x22, 0x11, 0xCC, 0xBB, 0xAA}},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        uint8_t dst[12] = {};
        CameraStream::copy_pixels_to_lvgl(src, dst, 2, 2, 6, 6, row.flip_h, row.flip_v, row.swap);
        CHECK(std::vector<uint8_t>(dst, dst + 12) == std::vector<uint8_t>(row.dst, row.dst + 12));
    }
}

// Boundary parsing from Content-Type

TEST_CASE("CameraStream: parse_boundary extracts boundary from Content-Type", "[camera]") {
    const std::pair<const char*, const char*> rows[] = {
        {"multipart/x-mixed-replace;boundary=myboundary", "--myboundary"},
        {"multipart/x-mixed-replace; boundary=frame", "--frame"},
        {"multipart/x-mixed-replace; boundary=\"someboundary\"", "--someboundary"},
        {"multipart/x-mixed-replace;boundary=--existing", "--existing"},
        {"image/jpeg", ""},
        {"", ""},
    };
    for (const auto& [header, boundary] : rows) {
        INFO(header);
        CHECK(CameraStream::parse_boundary(header) == boundary);
    }
}

// Worker-thread liveness — running_ must mean "the worker is alive" (#1245)

/// Bounded, real-clock wait for the worker to drop its liveness flag. Bounded
/// so a regression fails the assertion instead of hanging the suite; the
/// worker does no I/O on this path and normally clears it within microseconds.
static bool wait_for_worker_exit(const CameraStream& s, int timeout_ms = 2000) {
    auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while (std::chrono::steady_clock::now() < deadline) {
        if (!s.is_running()) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    return !s.is_running();
}

TEST_CASE_METHOD(HelixTestFixture, "CameraStream: restart after the worker gave up spawns again",
                 "[camera][1245]") {
    CameraStream stream;
    CameraStreamTestAccess::spawn_worker_to_exhaustion(stream);
    REQUIRE(wait_for_worker_exit(stream));
    REQUIRE_FALSE(stream.is_running());
    // The dead worker is still attached to the std::thread object — nothing
    // has joined it, exactly as in production.
    REQUIRE(CameraStreamTestAccess::worker_joinable(stream));

    // start() must reap it before assigning a new one — assigning over a
    // joinable std::thread is std::terminate, and with is_running() now false
    // the old "if (running_) stop();" guard would sail straight past it.
    std::atomic<int> frames{0};
    stream.start("http://127.0.0.1:9/stream", "", [&](lv_draw_buf_t*) { frames.fetch_add(1); });
    CHECK(stream.is_running());

    stream.stop();
    CHECK_FALSE(stream.is_running());
    CHECK(frames.load() == 0); // nothing is listening on port 9

    helix::ui::UpdateQueue::instance().drain();
}

TEST_CASE_METHOD(HelixTestFixture,
                 "CameraStream: a timed-out stop leaves nothing touching the stream object",
                 "[camera][camera_stop]") {
    // The stream lives in raw storage so the test can destroy it, poison the
    // bytes, and see whether anything still writes there once the wedged
    // worker finally exits.
    alignas(CameraStream) unsigned char storage[sizeof(CameraStream)];
    auto* stream = new (storage) CameraStream();
    CameraStreamTestAccess::set_join_timeout(*stream, std::chrono::milliseconds(50));

    auto release = std::make_shared<std::atomic<bool>>(false);
    auto exited = std::make_shared<std::atomic<bool>>(false);
    CameraStreamTestAccess::spawn_wedged_worker(*stream, release, exited);

    REQUIRE_NOTHROW(stream->stop());
    CHECK(stream->was_detached());
    CHECK_FALSE(stream->is_running());
    CHECK_FALSE(CameraStreamTestAccess::worker_joinable(*stream));

    const size_t offset = CameraStreamTestAccess::worker_offset(*stream);
    stream->~CameraStream();
    constexpr unsigned char kPoison = 0xA5;
    std::memset(storage, kPoison, sizeof(storage));

    // Whatever still waits on the worker wakes now. It must own everything it
    // touches: the CameraStream it came from is gone.
    release->store(true);
    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (!exited->load() && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    REQUIRE(exited->load());

    // The helper's join returns at some point after the worker exits; nothing
    // signals when. Watch the bytes for a full second and stop at the first write.
    auto worker_bytes_untouched = [&] {
        for (size_t i = offset; i < offset + sizeof(std::thread); ++i) {
            if (storage[i] != kPoison) {
                return false;
            }
        }
        return true;
    };
    bool untouched = true;
    deadline = std::chrono::steady_clock::now() + std::chrono::seconds(1);
    while (untouched && std::chrono::steady_clock::now() < deadline) {
        untouched = worker_bytes_untouched();
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    CHECK(untouched);

    helix::ui::UpdateQueue::instance().drain();
}

namespace {

/// A snapshot endpoint that answers 404 until told to serve a real JPEG.
class SnapshotServer : public test::LoopbackHttpServer {
  public:
    ~SnapshotServer() {
        stop();
    }
    SnapshotServer() {
        std::ifstream in("assets/test_timelapse/benchy_timelapse_20260310.thumb.jpg",
                         std::ios::binary);
        jpeg_.assign(std::istreambuf_iterator<char>(in), {});
        service().GET("/snapshot", [this](HttpRequest*, HttpResponse* resp) {
            if (!serve_jpeg.load()) {
                resp->body = "no camera";
                return 404;
            }
            resp->content_type = IMAGE_JPEG;
            resp->body = jpeg_;
            return 200;
        });
        start();
    }

    std::atomic<bool> serve_jpeg{false};
    [[nodiscard]] bool has_jpeg() const {
        return !jpeg_.empty();
    }

  private:
    std::string jpeg_;
};

/// Drives single snapshot fetches against a SnapshotServer and records what
/// the stream reports, draining the deferred error callbacks after each.
struct SnapshotFetcher {
    CameraStream stream;
    SnapshotServer server;
    std::vector<std::string> errors;
    int frames = 0;

    void fetch() {
        CameraStreamTestAccess::fetch_snapshot_once(
            stream, server.url("/snapshot"),
            [this](const char* msg) { errors.emplace_back(msg ? msg : ""); },
            [this](lv_draw_buf_t*) { ++frames; });
        helix::ui::UpdateQueue::instance().drain(); // report_error() defers to the main thread
    }
    void fail(int times) {
        server.serve_jpeg.store(false);
        for (int i = 0; i < times; ++i) {
            fetch();
        }
    }
};

} // namespace

TEST_CASE_METHOD(HelixTestFixture,
                 "CameraStream: a snapshot feed that keeps failing reports an error once",
                 "[camera][1891]") {
    SnapshotFetcher f;
    REQUIRE(f.server.started());
    const int max = CameraStreamTestAccess::max_snapshot_failures();

    f.fail(max - 1);
    CHECK(f.errors.empty());

    // A view waiting on its first frame shows this instead of spinning forever.
    f.fail(1);
    REQUIRE(f.errors.size() == 1);
    CHECK_FALSE(f.errors.front().empty());

    // One message per run of failures, not one per poll.
    f.fail(2);
    CHECK(f.errors.size() == 1);
}

TEST_CASE_METHOD(HelixTestFixture, "CameraStream: a decoded snapshot starts a new run of failures",
                 "[camera][1891]") {
    SnapshotFetcher f;
    REQUIRE(f.server.started());
    REQUIRE(f.server.has_jpeg());
    const int max = CameraStreamTestAccess::max_snapshot_failures();

    // One short of reporting, then a good frame: the count starts over.
    f.fail(max - 1);
    f.server.serve_jpeg.store(true);
    f.fetch();
    REQUIRE(f.frames == 1);
    f.fail(max - 1);
    CHECK(f.errors.empty());

    // A run that reported, then a good frame: the next full run reports again.
    f.fail(1);
    REQUIRE(f.errors.size() == 1);
    f.server.serve_jpeg.store(true);
    f.fetch();
    f.fail(max);
    CHECK(f.errors.size() == 2);

    // A restart starts the count over too: one short of a run, restart, then
    // one more failure stays silent. The restart's own no-URL report is the
    // only new message.
    f.server.serve_jpeg.store(true);
    f.fetch();
    f.fail(max - 1);
    REQUIRE(f.errors.size() == 2);
    f.stream.start(
        "", "", [](lv_draw_buf_t*) {},
        [&f](const char* msg) { f.errors.emplace_back(msg ? msg : ""); });
    helix::ui::UpdateQueue::instance().drain();
    REQUIRE(f.errors.size() == 3);
    f.fail(1);
    CHECK(f.errors.size() == 3);
}

TEST_CASE("CameraStream: an https stream without client TLS is shown by snapshot polling",
          "[camera][1891]") {
    using Mode = CameraStream::FetchMode;
    const std::string https_stream = "https://cam.example/stream";
    const std::string https_snap = "https://cam.example/snapshot";
    const std::string http_stream = "http://192.168.1.5/stream";

    // libhv without TLS (Android): an https stream cannot be streamed.
    CHECK(CameraStream::choose_fetch_mode(https_stream, https_snap, false) == Mode::Snapshot);
    CHECK(CameraStream::choose_fetch_mode(https_stream, "", false) == Mode::None);
    CHECK(CameraStream::choose_fetch_mode(http_stream, https_snap, false) == Mode::Stream);

    // With client TLS, a stream URL streams whatever its scheme.
    CHECK(CameraStream::choose_fetch_mode(https_stream, https_snap, true) == Mode::Stream);

    CHECK(CameraStream::choose_fetch_mode("", https_snap, true) == Mode::Snapshot);
    CHECK(CameraStream::choose_fetch_mode("", "", true) == Mode::None);
}

TEST_CASE_METHOD(HelixTestFixture, "CameraStream: a start with no URL at all reports an error",
                 "[camera][1891]") {
    // The stream never starts; destroying it here is the never-started teardown path.
    CameraStream stream;
    std::vector<std::string> errors;
    int frames = 0;
    stream.start(
        "", "", [&](lv_draw_buf_t*) { ++frames; },
        [&](const char* msg) { errors.emplace_back(msg ? msg : ""); });
    helix::ui::UpdateQueue::instance().drain();

    CHECK_FALSE(stream.is_running());
    CHECK(frames == 0);
    CHECK(errors.size() == 1);
}

TEST_CASE_METHOD(HelixTestFixture, "CameraStream: snapshot fallback keeps is_running() true",
                 "[camera][1245]") {
    CameraStream stream;
    // Paused: fetch_snapshot() returns before issuing any HTTP request, so the
    // poll loop spins on its sleep alone and the test touches no network.
    stream.set_max_fps(0);

    std::atomic<bool> saw_running{false};
    std::atomic<bool> released{false};
    std::thread watcher([&] {
        for (int i = 0; i < 200 && !saw_running.load(); ++i) {
            if (stream.is_running()) {
                saw_running.store(true);
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        // Let the poll loop actually run for a beat before releasing it.
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        CameraStreamTestAccess::release_worker(stream);
        released.store(true);
    });

    // Blocks in snapshot_poll_loop() until the watcher releases it. Clearing
    // running_ where the reconnect loop gives up (rather than where the worker
    // body actually returns) would skip the fallback entirely and this would
    // return with saw_running still false.
    CameraStreamTestAccess::run_worker_inline_with_snapshot(stream,
                                                            "http://127.0.0.1:9/snapshot.jpg");
    watcher.join();

    CHECK(saw_running.load());
    CHECK(released.load());
    CHECK_FALSE(stream.is_running());

    helix::ui::UpdateQueue::instance().drain();
}

// Two camera tiles

TEST_CASE_METHOD(LVGLTestFixture, "CameraWidget: two tiles keep their own status line",
                 "[camera][panel_widget][multi_instance]") {
    CameraWidget first("camera");
    CameraWidget second("camera:2");
    REQUIRE(CameraWidgetTestAccess::status_text(first) == lv_tr("No Camera"));
    REQUIRE(CameraWidgetTestAccess::status_text(second) == lv_tr("No Camera"));

    CameraWidgetTestAccess::set_status_text(first, "Stream error");
    CHECK(CameraWidgetTestAccess::status_text(first) == "Stream error");
    CHECK(CameraWidgetTestAccess::status_text(second) == lv_tr("No Camera"));

    CameraWidgetTestAccess::set_status_key(second, "Connecting Camera...");
    CHECK(CameraWidgetTestAccess::status_text(first) == "Stream error");
    CHECK(CameraWidgetTestAccess::status_text(second) == lv_tr("Connecting Camera..."));
}

TEST_CASE_METHOD(LVGLTestFixture, "CameraWidget: detach leaves the tile showing no frame",
                 "[camera][panel_widget]") {
    // The tile lives on until a deferred clean, and the frame it showed can be
    // freed in the meantime.
    lv_obj_t* tile = lv_obj_create(lv_screen_active());
    lv_obj_t* image = lv_image_create(tile);
    lv_obj_set_name(image, "camera_image");
    lv_draw_buf_t* frame = lv_draw_buf_create(4, 4, LV_COLOR_FORMAT_RGB888, 0);
    {
        CameraWidget widget("camera");
        widget.attach(tile, lv_screen_active());
        REQUIRE(CameraWidgetTestAccess::camera_image(widget) == image);
        lv_image_set_src(image, frame);
        widget.detach();
        CHECK(lv_image_get_src(image) == nullptr);
    }
    lv_obj_delete(tile);
    lv_draw_buf_destroy(frame);
    helix::ui::UpdateQueue::instance().drain();
}

#else // !HELIX_HAS_CAMERA

TEST_CASE("CameraWidget: not registered on embedded platforms", "[camera][panel_widget]") {
    const auto* def = find_widget_def("camera");
    REQUIRE(def == nullptr);
}

#endif // HELIX_HAS_CAMERA
