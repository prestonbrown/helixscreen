// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_camera_view.cpp
 * @brief CameraView's stream teardown and its one-client-per-camera rule
 */

#include "lvgl.h"
#include "printer_capabilities_state.h"

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

#if HELIX_HAS_CAMERA
#include "../lvgl_test_fixture.h"
#include "../test_helpers/camera_stream_test_access.h"
#include "../test_helpers/camera_view_test_access.h"
#include "../test_helpers/loopback_http_server.h"
#include "app_globals.h"
#include "camera_view.h"
#include "core/http_executor.h"
#include "core/update_queue.h"
#include "panel_widget_config.h"
#include "printer_state.h"

#include <atomic>
#include <chrono>
#include <cstring>
#include <fstream>
#include <functional>
#include <iterator>
#include <memory>
#include <thread>

using namespace helix;

namespace {

constexpr const char* kStreamUrl = "http://127.0.0.1:9/stream";

/// A printer whose one webcam refuses connections, so a stream starts and
/// stops without a camera.
class CameraViewFixture : public LVGLTestFixture {
  public:
    CameraViewFixture() {
        get_printer_state().capabilities_state().set_webcam_available(true, kStreamUrl, "");
        drain();
    }
    ~CameraViewFixture() override {
        get_printer_state().capabilities_state().set_webcam_available(false);
        drain();
    }
    static void drain() {
        helix::ui::UpdateQueue::instance().drain();
    }
    static WebcamInfo feed() {
        WebcamInfo f;
        f.stream_url = kStreamUrl;
        return f;
    }
};

bool wait_until_true(const std::atomic<bool>& flag, int timeout_ms = 2000) {
    auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while (!flag.load() && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    return flag.load();
}

} // namespace

TEST_CASE_METHOD(CameraViewFixture,
                 "CameraView: a start after the worker gave up clears the image first",
                 "[camera][camera_view]") {
    CameraView view;
    auto dead = std::make_unique<CameraStream>();
    CameraStreamTestAccess::spawn_worker_to_exhaustion(*dead);
    for (int i = 0; i < 1000 && dead->is_running(); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    REQUIRE_FALSE(dead->is_running());
    CameraViewTestAccess::adopt(view, std::move(dead), feed());
    LifetimeToken old_token = view.stream_token();

    // The image still shows a frame of the stream that gave up.
    lv_draw_buf_t* frame = lv_draw_buf_create(4, 4, LV_COLOR_FORMAT_RGB888, 0);
    lv_obj_t* image = lv_image_create(lv_screen_active());
    lv_image_set_src(image, frame);
    REQUIRE(lv_image_get_src(image) == frame);

    REQUIRE(view.start("", nlohmann::json::object(), {image}, nullptr, nullptr));
    CHECK(lv_image_get_src(image) == nullptr);
    CHECK(old_token.expired());

    view.stop({image});
    lv_obj_delete(image);
    lv_draw_buf_destroy(frame);
    drain();
}

TEST_CASE_METHOD(CameraViewFixture, "CameraView: stop hands a wedged join off the main thread",
                 "[camera][camera_view]") {
    auto& pool = http::HttpExecutor::fast();
    const bool pool_was_running = pool.running();
    pool.start();

    auto release = std::make_shared<std::atomic<bool>>(false);
    auto exited = std::make_shared<std::atomic<bool>>(false);
    {
        CameraView view;
        auto wedged = std::make_unique<CameraStream>();
        CameraStreamTestAccess::set_join_timeout(*wedged, std::chrono::milliseconds(3000));
        CameraStreamTestAccess::spawn_wedged_worker(*wedged, release, exited);
        CameraViewTestAccess::adopt(view, std::move(wedged), feed());

        const auto before = std::chrono::steady_clock::now();
        view.stop({});
        const auto took = std::chrono::steady_clock::now() - before;
        CHECK(took < std::chrono::milliseconds(1000));
        CHECK_FALSE(view.has_stream());
    }

    release->store(true);
    REQUIRE(wait_until_true(*exited));
    // Let the pool finish reaping before anything else uses it.
    for (int i = 0; i < 1000 && pool.inflight() > 0; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    if (!pool_was_running) {
        pool.stop();
    }
    drain();
}

TEST_CASE_METHOD(CameraViewFixture,
                 "CameraView: a reap job dropped unrun still leaks a detached stream",
                 "[camera][camera_view]") {
    auto release = std::make_shared<std::atomic<bool>>(false);
    auto exited = std::make_shared<std::atomic<bool>>(false);
    auto wedged = std::make_unique<CameraStream>();
    CameraStreamTestAccess::set_join_timeout(*wedged, std::chrono::milliseconds(50));
    CameraStreamTestAccess::spawn_wedged_worker(*wedged, release, exited);
    const int leaked_before = CameraViewTestAccess::leaked_streams();
    // The stream production leaks; the test frees it once its worker is gone.
    CameraStream* leaked = wedged.get();

    {
        // What a stopping pool does with a queued job: destroys it unrun.
        auto owner = CameraViewTestAccess::reaping_owner(std::move(wedged));
        std::function<void()> job = [owner]() {};
        owner.reset();
    }

    // The join timed out and detached the worker, so the stream must be
    // leaked rather than freed under it.
    CHECK(CameraViewTestAccess::leaked_streams() == leaked_before + 1);

    release->store(true);
    REQUIRE(wait_until_true(*exited));
    // The wedged worker touches nothing of the stream, so it can go now.
    delete leaked;
    drain();
}

TEST_CASE_METHOD(CameraViewFixture, "CameraView: views of one camera share its stream",
                 "[camera][camera_view]") {
    CameraView first;
    CameraView second;
    lv_obj_t* first_image = lv_image_create(lv_screen_active());
    lv_obj_t* second_image = lv_image_create(lv_screen_active());

    REQUIRE(first.start("", nlohmann::json::object(), {first_image}, nullptr, nullptr));
    REQUIRE(second.start("", nlohmann::json{{"rotation", 90}}, {second_image}, nullptr, nullptr));
    const CameraStream* stream = CameraViewTestAccess::stream(first);
    REQUIRE(stream != nullptr);
    CHECK(CameraViewTestAccess::stream(second) == stream);
    CHECK(CameraViewTestAccess::fan_out(first)->size() == 2);
    CHECK(stream->is_running());

    // One leaving keeps the stream running for the other.
    first.stop({first_image});
    CHECK_FALSE(first.has_stream());
    REQUIRE(second.has_stream());
    CHECK(CameraViewTestAccess::stream(second) == stream);
    CHECK(stream->is_running());
    CHECK(CameraViewTestAccess::fan_out(second)->size() == 1);

    // The camera's next view joins it rather than opening a second client.
    REQUIRE(first.start("", nlohmann::json::object(), {first_image}, nullptr, nullptr));
    CHECK(CameraViewTestAccess::stream(first) == stream);

    // The last view leaving stops it.
    first.stop({first_image});
    second.stop({second_image});
    CHECK(CameraViewTestAccess::live_streams() == 0);

    lv_obj_delete(first_image);
    lv_obj_delete(second_image);
    drain();
}

TEST_CASE_METHOD(CameraViewFixture,
                 "CameraView: a shared stream decodes for its largest view and fastest rate",
                 "[camera][camera_view]") {
    CameraView tile;
    CameraView card;
    REQUIRE(tile.start_feed(feed(), nlohmann::json::object(), {}, nullptr, nullptr, 200, 150));
    const CameraStream* stream = CameraViewTestAccess::stream(tile);
    REQUIRE(stream != nullptr);
    CHECK(CameraStreamTestAccess::target_size(*stream) == std::make_pair(200, 150));

    // Shown 100 wide by 300 tall after a quarter turn: the camera's 300 x 100.
    REQUIRE(
        card.start_feed(feed(), nlohmann::json{{"rotation", 90}}, {}, nullptr, nullptr, 100, 300));
    REQUIRE(CameraViewTestAccess::stream(card) == stream);
    CHECK(CameraStreamTestAccess::target_size(*stream) == std::make_pair(300, 150));

    tile.set_max_fps(2);
    card.set_max_fps(10);
    CHECK(stream->get_max_fps() == 10);
    card.set_max_fps(0);
    CHECK(stream->get_max_fps() == 2);

    card.stop({});
    CHECK(CameraStreamTestAccess::target_size(*stream) == std::make_pair(200, 150));
    CHECK(stream->get_max_fps() == 2);
    tile.stop({});
    drain();
}

TEST_CASE_METHOD(CameraViewFixture, "CameraView: each view gets frames turned its own way",
                 "[camera][camera_view]") {
    CameraView plain;
    CameraView turned;
    lv_draw_buf_t* plain_frame = nullptr;
    lv_draw_buf_t* turned_frame = nullptr;
    REQUIRE(plain.start_feed(
        feed(), nlohmann::json::object(), {}, [&](lv_draw_buf_t* f) { plain_frame = f; }, nullptr));
    REQUIRE(turned.start_feed(
        feed(), nlohmann::json{{"rotation", 90}}, {}, [&](lv_draw_buf_t* f) { turned_frame = f; },
        nullptr));

    // What the stream thread hands the fan-out after a decode.
    lv_draw_buf_t* frame = CameraStream::create_draw_buf(4, 2, LV_COLOR_FORMAT_RGB888);
    CameraViewTestAccess::fan_out(plain)->deliver(frame);
    drain();

    REQUIRE(plain_frame != nullptr);
    CHECK(plain_frame->header.w == 4);
    CHECK(plain_frame->header.h == 2);
    REQUIRE(turned_frame != nullptr);
    CHECK(turned_frame->header.w == 2);
    CHECK(turned_frame->header.h == 4);

    // A view that left gets no frame queued before it left.
    plain_frame = nullptr;
    CameraViewTestAccess::fan_out(plain)->deliver(frame);
    plain.stop({});
    drain();
    CHECK(plain_frame == nullptr);

    turned.stop({});
    CameraStream::destroy_draw_buf(frame);
    drain();
}

namespace {

/// An MJPEG endpoint that sends a few frames and keeps the connection open,
/// as a streamer does, counting the clients that connect.
class MjpegServer : public test::LoopbackHttpServer {
  public:
    ~MjpegServer() {
        stop();
    }
    static constexpr int kFramesPerConnection = 3;
    MjpegServer() {
        // From this file's own location, so the run's working directory does not matter.
        const std::string src = __FILE__;
        const auto tests = src.rfind("/tests/");
        const std::string root = tests == std::string::npos ? "" : src.substr(0, tests + 1);
        std::ifstream in(root + "assets/test_timelapse/benchy_timelapse_20260310.thumb.jpg",
                         std::ios::binary);
        const std::string jpeg{std::istreambuf_iterator<char>(in), {}};
        for (int i = 0; i < kFramesPerConnection; ++i) {
            body_ += "--frame\r\nContent-Type: image/jpeg\r\nContent-Length: " +
                     std::to_string(jpeg.size()) + "\r\n\r\n" + jpeg + "\r\n";
        }
        has_jpeg_ = !jpeg.empty();
        service().GET("/stream", [this](const HttpContextPtr& ctx) {
            ++clients;
            ctx->writer->Begin();
            ctx->writer->WriteStatus(HTTP_STATUS_OK);
            ctx->writer->WriteHeader("Content-Type", "multipart/x-mixed-replace; boundary=frame");
            ctx->writer->EndHeaders();
            ctx->writer->setKeepaliveTimeout(0);
            ctx->writer->WriteBody(body_);
            return static_cast<int>(HTTP_STATUS_UNFINISHED);
        });
        start();
    }
    std::atomic<int> clients{0};
    bool has_jpeg() const {
        return has_jpeg_;
    }

  private:
    std::string body_;
    bool has_jpeg_ = false;
};

} // namespace

TEST_CASE_METHOD(CameraViewFixture,
                 "CameraView: two views of one MJPEG camera share one client, each turned its way",
                 "[camera][camera_view][slow]") {
    // [slow]: a real loopback stream and two decodes.
    MjpegServer server;
    REQUIRE(server.started());
    REQUIRE(server.has_jpeg());
    WebcamInfo cam;
    cam.stream_url = server.url("/stream");

    CameraView plain;
    CameraView turned;
    lv_draw_buf_t* plain_frame = nullptr;
    lv_draw_buf_t* turned_frame = nullptr;
    REQUIRE(plain.start_feed(
        cam, nlohmann::json::object(), {}, [&](lv_draw_buf_t* f) { plain_frame = f; }, nullptr));
    REQUIRE(turned.start_feed(
        cam, nlohmann::json{{"rotation", 90}}, {}, [&](lv_draw_buf_t* f) { turned_frame = f; },
        nullptr));

    REQUIRE(wait_until([&] {
        drain();
        return plain_frame && turned_frame;
    }));
    CHECK(server.clients.load() == 1);
    CHECK(turned_frame->header.w == plain_frame->header.h);
    CHECK(turned_frame->header.h == plain_frame->header.w);

    plain.stop({});
    turned.stop({});
    drain();
}

TEST_CASE_METHOD(CameraViewFixture,
                 "CameraView: a view holding a frame keeps it while a larger view joins",
                 "[camera][camera_view]") {
    CameraView small;
    CameraView large;
    lv_draw_buf_t* shown = nullptr;
    // Turned, so it draws from buffers of its own rather than the stream's.
    REQUIRE(small.start_feed(
        feed(), nlohmann::json{{"rotation", 180}}, {}, [&](lv_draw_buf_t* f) { shown = f; },
        nullptr, 200, 150));
    CameraFanOut* fan_out = CameraViewTestAccess::fan_out(small);
    const int retired_before = RetiredFrameBuffers::live_buffers();
    lv_draw_buf_t* frame = CameraStream::create_draw_buf(4, 2, LV_COLOR_FORMAT_RGB888);
    std::memset(frame->data, 42, frame->data_size);
    fan_out->deliver(frame);
    drain();
    REQUIRE(shown != nullptr);
    lv_draw_buf_t* held = shown;

    REQUIRE(large.start_feed(feed(), nlohmann::json::object(), {}, nullptr, nullptr, 800, 600));
    REQUIRE(CameraViewTestAccess::fan_out(large) == fan_out);
    // The stream now decodes larger; the small view's next frame is a new size.
    lv_draw_buf_t* bigger = CameraStream::create_draw_buf(8, 4, LV_COLOR_FORMAT_RGB888);
    fan_out->deliver(bigger);
    // Not yet drained: the image still shows `held`, which must still be there.
    CHECK(static_cast<const uint8_t*>(held->data)[0] == 42);
    CHECK(RetiredFrameBuffers::live_buffers() > retired_before);
    drain();
    REQUIRE(shown != held);
    CHECK(shown->header.w == 8);
    // Shown, the new frame lets the old buffers go.
    CHECK(RetiredFrameBuffers::live_buffers() == retired_before);

    small.stop({});
    large.stop({});
    CameraStream::destroy_draw_buf(frame);
    CameraStream::destroy_draw_buf(bigger);
    drain();
}

TEST_CASE_METHOD(CameraViewFixture,
                 "CameraView: a paused sole view freezes on a copy, not the stream's buffer",
                 "[camera][camera_view]") {
    CameraView paused;
    lv_draw_buf_t* shown = nullptr;
    REQUIRE(paused.start_feed(
        feed(), nlohmann::json::object(), {}, [&](lv_draw_buf_t* f) { shown = f; }, nullptr));
    CameraFanOut* fan_out = CameraViewTestAccess::fan_out(paused);
    const int retired_before = RetiredFrameBuffers::live_buffers();
    lv_draw_buf_t* frame = CameraStream::create_draw_buf(4, 2, LV_COLOR_FORMAT_RGB888);
    fan_out->deliver(frame);
    drain();
    REQUIRE(shown == frame); // sole and plain: the stream's own buffer

    paused.set_max_fps(0);
    drain();
    REQUIRE(shown != nullptr);
    CHECK(shown != frame);
    CHECK(shown->header.w == 4);

    // Another view resizes the stream again and again; nothing piles up.
    CameraView other;
    REQUIRE(other.start_feed(feed(), nlohmann::json{{"rotation", 90}}, {}, nullptr, nullptr));
    for (int i = 0; i < 5; ++i) {
        fan_out->retire_handler()(CameraStream::create_draw_buf(4, 2, LV_COLOR_FORMAT_RGB888));
        fan_out->deliver(frame);
        drain();
    }
    CHECK(RetiredFrameBuffers::live_buffers() == retired_before);
    CHECK(shown != frame);

    other.stop({});
    paused.stop({});
    CameraStream::destroy_draw_buf(frame);
    drain();
}

TEST_CASE_METHOD(CameraViewFixture,
                 "Camera stills are turned like the placed Camera tile showing that camera",
                 "[camera][camera_frame]") {
    auto& wc = cached_panel_widget_config("home");
    if (wc.page_count() == 0) {
        wc.add_page();
    }
    struct Restore {
        PanelWidgetConfig& wc;
        std::vector<PanelWidgetEntry> saved = wc.page_entries(0);
        ~Restore() {
            wc.page_entries_mut(0) = saved;
        }
    } restore{wc};

    // Only a second copy is placed; the base id's config is not what shows.
    PanelWidgetEntry base;
    base.id = "camera";
    base.enabled = false;
    base.config = {{"rotation", 90}};
    PanelWidgetEntry copy;
    copy.id = "camera:2";
    copy.enabled = true;
    copy.config = {{"rotation", 180}};
    wc.page_entries_mut(0) = {base, copy};

    const auto cam = CameraStream::resolve_from_printer("");
    REQUIRE(cam);
    CHECK(camera_view_transform(*cam).rotation == CameraRotation::Rotate180);
}

#endif // HELIX_HAS_CAMERA

TEST_CASE_METHOD(CameraViewFixture,
                 "CameraView: a feed started for a tile decodes at the tile's size",
                 "[camera][camera_view][printer-dashboard]") {
    CameraView view;
    lv_obj_t* image = lv_image_create(lv_screen_active());
    REQUIRE(view.start_feed(feed(), nlohmann::json::object(), {image}, nullptr, nullptr, 200, 150));
    const CameraStream* stream = CameraViewTestAccess::stream(view);
    REQUIRE(stream != nullptr);
    CHECK(CameraStreamTestAccess::target_size(*stream) == std::make_pair(200, 150));

    view.stop({image});
    lv_obj_delete(image);
    drain();
}
