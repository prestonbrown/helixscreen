// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_camera_fan_out.cpp
 * @brief One stream's frames handed to every view of it, each turned and
 *        paced its own way.
 */

#include "lvgl.h"

#include "../catch_amalgamated.hpp"

#if HELIX_HAS_CAMERA
#include "../test_helpers/camera_stream_test_access.h"
#include "camera_fan_out.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <string>
#include <thread>
#include <vector>

using namespace helix;

namespace {

constexpr int kW = 3;
constexpr int kH = 2;

/// A kW x kH RGB888 frame whose pixel (x, y) holds bytes {x, y, 7}.
struct TestFrame {
    lv_draw_buf_t* buf = CameraStream::create_draw_buf(kW, kH, LV_COLOR_FORMAT_RGB888);
    TestFrame() {
        for (int y = 0; y < kH; ++y) {
            for (int x = 0; x < kW; ++x) {
                uint8_t* px = static_cast<uint8_t*>(buf->data) + y * buf->header.stride + x * 3;
                px[0] = static_cast<uint8_t>(x);
                px[1] = static_cast<uint8_t>(y);
                px[2] = 7;
            }
        }
    }
    ~TestFrame() {
        CameraStream::destroy_draw_buf(buf);
    }
};

/// The (x, y) of the source pixel shown at (@p x, @p y) of @p frame.
std::pair<int, int> source_of(const lv_draw_buf_t* frame, int x, int y) {
    const uint8_t* px = static_cast<const uint8_t*>(frame->data) + y * frame->header.stride + x * 3;
    return {px[0], px[1]};
}

struct Received {
    std::vector<lv_draw_buf_t*> frames;
    std::vector<CameraFanOut::RetiredPtr> retired;
    std::vector<std::string> statuses;
    CameraFanOut::DeliverFn deliver() {
        return [this](lv_draw_buf_t* f, CameraFanOut::RetiredPtr r) {
            frames.push_back(f);
            retired.push_back(std::move(r));
        };
    }
    CameraFanOut::StatusFn status() {
        return [this](const std::string& s) { statuses.push_back(s); };
    }
};

CameraStream::Transform rotated(CameraRotation r) {
    CameraStream::Transform t;
    t.rotation = r;
    return t;
}

} // namespace

TEST_CASE("CameraFanOut: every view of a stream gets each frame, turned its own way",
          "[camera][camera_fan_out]") {
    CameraFanOut fan_out;
    Received plain;
    Received turned;
    Received mirrored;
    CameraStream::Transform flip;
    flip.flip_h = true;
    auto plain_sink = fan_out.add(plain.deliver(), plain.status(), {}, 0, 0, 15);
    auto turned_sink =
        fan_out.add(turned.deliver(), turned.status(), rotated(CameraRotation::Rotate90), 0, 0, 15);
    auto mirrored_sink = fan_out.add(mirrored.deliver(), mirrored.status(), flip, 0, 0, 15);

    TestFrame frame;
    fan_out.deliver(frame.buf);

    REQUIRE(plain.frames.size() == 1);
    REQUIRE(turned.frames.size() == 1);
    REQUIRE(mirrored.frames.size() == 1);

    // Untransformed: a copy of its own, pixel for pixel.
    const lv_draw_buf_t* p = plain.frames[0];
    REQUIRE(p != frame.buf);
    CHECK(p->header.w == kW);
    CHECK(source_of(p, 0, 0) == std::make_pair(0, 0));
    CHECK(source_of(p, kW - 1, 1) == std::make_pair(kW - 1, 1));

    // A quarter turn clockwise: 3x2 becomes 2x3, the bottom-left source pixel
    // lands top-left.
    const lv_draw_buf_t* t = turned.frames[0];
    REQUIRE(t != frame.buf);
    CHECK(t->header.w == kH);
    CHECK(t->header.h == kW);
    CHECK(source_of(t, 0, 0) == std::make_pair(0, kH - 1));
    CHECK(source_of(t, kH - 1, 0) == std::make_pair(0, 0));
    CHECK(source_of(t, 0, kW - 1) == std::make_pair(kW - 1, kH - 1));

    // Mirrored: same size, columns reversed.
    const lv_draw_buf_t* m = mirrored.frames[0];
    REQUIRE(m != frame.buf);
    REQUIRE(m != t);
    REQUIRE(m != p);
    CHECK(m->header.w == kW);
    CHECK(source_of(m, 0, 0) == std::make_pair(kW - 1, 0));
    CHECK(source_of(m, kW - 1, 1) == std::make_pair(0, 1));

    // The source frame itself is never turned in place.
    CHECK(source_of(frame.buf, 0, 0) == std::make_pair(0, 0));

    fan_out.status("Stream error");
    CHECK(plain.statuses == std::vector<std::string>{"Stream error"});
    CHECK(turned.statuses == std::vector<std::string>{"Stream error"});
    CHECK(mirrored.statuses == std::vector<std::string>{"Stream error"});
}

TEST_CASE("CameraFanOut: a view that left gets nothing, the others carry on",
          "[camera][camera_fan_out]") {
    CameraFanOut fan_out;
    Received staying;
    Received leaving;
    auto staying_sink = fan_out.add(staying.deliver(), staying.status(), {}, 0, 0, 15);
    auto leaving_sink = fan_out.add(leaving.deliver(), leaving.status(),
                                    rotated(CameraRotation::Rotate180), 0, 0, 15);
    TestFrame frame;

    fan_out.remove(leaving_sink);
    CHECK(fan_out.size() == 1);
    fan_out.deliver(frame.buf);
    fan_out.status("Stream error");

    CHECK(staying.frames.size() == 1);
    CHECK(staying.statuses.size() == 1);
    CHECK(leaving.frames.empty());
    CHECK(leaving.statuses.empty());
}

TEST_CASE("CameraFanOut: each view keeps its own frame rate", "[camera][camera_fan_out]") {
    CameraFanOut fan_out;
    Received fast;
    Received slow;
    Received paused;
    auto fast_sink = fan_out.add(fast.deliver(), fast.status(), {}, 0, 0, 30);
    auto slow_sink = fan_out.add(slow.deliver(), slow.status(), {}, 0, 0, 1);
    auto paused_sink = fan_out.add(paused.deliver(), paused.status(), {}, 0, 0, 0);
    CHECK(fan_out.stream_fps() == 30);

    TestFrame frame;
    fan_out.deliver(frame.buf);
    fan_out.deliver(frame.buf);

    // Two frames well inside one second: the 1 fps view takes the first only.
    CHECK(fast.frames.size() == 2);
    CHECK(slow.frames.size() == 1);
    CHECK(paused.frames.empty());

    fast_sink->set_max_fps(0);
    CHECK(fan_out.stream_fps() == 1);
    slow_sink->set_max_fps(-1);
    CHECK(fan_out.stream_fps() == -1);
    fan_out.remove(fast_sink);
    fan_out.remove(slow_sink);
    fan_out.remove(paused_sink);
    CHECK(fan_out.stream_fps() == 0);
}

TEST_CASE("CameraFanOut: the stream decodes at the largest view, a turned view's box turned back",
          "[camera][camera_fan_out]") {
    CameraFanOut fan_out;
    Received a;
    Received b;
    auto wide = fan_out.add(a.deliver(), a.status(), {}, 400, 200, 15);
    CHECK(fan_out.decode_target() == std::make_pair(400, 200));

    // Shown 150 wide by 600 tall after a quarter turn: the camera's 600 x 150.
    auto tall =
        fan_out.add(b.deliver(), b.status(), rotated(CameraRotation::Rotate270), 150, 600, 15);
    CHECK(fan_out.decode_target() == std::make_pair(600, 200));

    // A paused view asks for nothing.
    tall->set_max_fps(0);
    CHECK(fan_out.decode_target() == std::make_pair(400, 200));
    tall->set_max_fps(15);
    CHECK(fan_out.decode_target() == std::make_pair(600, 200));

    fan_out.remove(tall);
    CHECK(fan_out.decode_target() == std::make_pair(400, 200));
}

TEST_CASE("CameraFanOut: a frame of a new size hands the old buffers over, unfreed",
          "[camera][camera_fan_out]") {
    CameraFanOut fan_out;
    Received view;
    // Turned, so it draws from buffers of its own.
    auto sink =
        fan_out.add(view.deliver(), view.status(), rotated(CameraRotation::Rotate180), 0, 0, 15);
    TestFrame small;
    fan_out.deliver(small.buf);
    fan_out.deliver(small.buf);
    REQUIRE(view.frames.size() == 2);
    CHECK(view.retired[0] == nullptr);
    CHECK(view.retired[1] == nullptr);
    lv_draw_buf_t* shown = view.frames[1];
    lv_draw_buf_t* before = view.frames[0];

    // Another view joined larger: the stream decodes bigger.
    lv_draw_buf_t* big = CameraStream::create_draw_buf(kW * 2, kH * 2, LV_COLOR_FORMAT_RGB888);
    fan_out.deliver(big);
    REQUIRE(view.frames.size() == 3);
    CHECK(view.frames[2]->header.w == kW * 2);
    // The image still shows `shown` until this frame lands, so both old
    // buffers ride along with it instead of being freed under it.
    REQUIRE(view.retired[2] != nullptr);
    const auto& old = view.retired[2]->buffers();
    CHECK(std::find(old.begin(), old.end(), shown) != old.end());
    CHECK(std::find(old.begin(), old.end(), before) != old.end());
    CHECK(source_of(shown, kW - 1, 1) == std::make_pair(0, 0));
    CameraStream::destroy_draw_buf(big);
}

TEST_CASE("CameraFanOut: a failed allocation keeps the buffers the view shows",
          "[camera][camera_fan_out]") {
    CameraFanOut fan_out;
    Received view;
    auto sink =
        fan_out.add(view.deliver(), view.status(), rotated(CameraRotation::Rotate180), 0, 0, 15);
    TestFrame small;
    fan_out.deliver(small.buf);
    REQUIRE(view.frames.size() == 1);
    lv_draw_buf_t* shown = view.frames[0];
    const int retired_before = RetiredFrameBuffers::live_buffers();

    // A larger frame arrives with no memory to spare: the frame is skipped and
    // nothing the view may still show is handed over to be freed.
    lv_draw_buf_t* big = CameraStream::create_draw_buf(kW * 2, kH * 2, LV_COLOR_FORMAT_RGB888);
    CameraStreamTestAccess::fail_next_allocations(1);
    fan_out.deliver(big);
    CameraStreamTestAccess::fail_next_allocations(0);
    CHECK(view.frames.size() == 1);
    CHECK(RetiredFrameBuffers::live_buffers() == retired_before);
    CHECK(source_of(shown, 0, 0) == std::make_pair(kW - 1, kH - 1));

    // The old size still draws into the buffers it had.
    fan_out.deliver(small.buf);
    REQUIRE(view.frames.size() == 2);
    CHECK(view.retired[1] == nullptr);
    CameraStream::destroy_draw_buf(big);
}

TEST_CASE("CameraFanOut: a sole plain view shares the stream's buffer until a second view joins",
          "[camera][camera_fan_out]") {
    CameraFanOut fan_out;
    Received first;
    Received second;
    TestFrame frame;
    const int retired_before = RetiredFrameBuffers::live_buffers();
    auto first_sink = fan_out.add(first.deliver(), first.status(), {}, 0, 0, 15);

    // One view: the stream's own buffer, no copy.
    fan_out.deliver(frame.buf);
    REQUIRE(first.frames.size() == 1);
    CHECK(first.frames[0] == frame.buf);

    // A buffer the stream replaces now may still be on screen: it waits.
    lv_draw_buf_t* replaced = CameraStream::create_draw_buf(kW, kH, LV_COLOR_FORMAT_RGB888);
    fan_out.retire_handler()(replaced);
    CHECK(RetiredFrameBuffers::live_buffers() == retired_before + 1);

    // Two views: each gets a copy. The first view's copy carries the replaced
    // stream buffer's release: once shown, nothing shows a stream buffer.
    auto second_sink = fan_out.add(second.deliver(), second.status(), {}, 0, 0, 15);
    fan_out.deliver(frame.buf);
    REQUIRE(first.frames.size() == 2);
    REQUIRE(second.frames.size() == 1);
    CHECK(first.frames[1] != frame.buf);
    CHECK(second.frames[0] != frame.buf);
    CHECK(source_of(first.frames[1], kW - 1, 1) == std::make_pair(kW - 1, 1));
    REQUIRE(first.retired[1] != nullptr);
    CHECK(RetiredFrameBuffers::live_buffers() == retired_before + 1);
    first.retired[1].reset(); // the copy is shown
    CHECK(RetiredFrameBuffers::live_buffers() == retired_before);

    // No view shows a stream buffer, so one replaced now goes at once.
    fan_out.retire_handler()(CameraStream::create_draw_buf(kW, kH, LV_COLOR_FORMAT_RGB888));
    CHECK(RetiredFrameBuffers::live_buffers() == retired_before);

    // Back to one view: the stream's buffer again, the copies handed over.
    lv_draw_buf_t* copy = first.frames[1];
    fan_out.remove(second_sink);
    fan_out.deliver(frame.buf);
    REQUIRE(first.frames.size() == 3);
    CHECK(first.frames[2] == frame.buf);
    REQUIRE(first.retired[2] != nullptr);
    const auto& handed = first.retired[2]->buffers();
    CHECK(std::find(handed.begin(), handed.end(), copy) != handed.end());
    first.retired.clear();
    second.retired.clear();
    CHECK(RetiredFrameBuffers::live_buffers() == retired_before);

    fan_out.remove(first_sink);
}

TEST_CASE("CameraFanOut: views come and go while the stream thread delivers",
          "[camera][camera_fan_out][threading]") {
    CameraFanOut fan_out;
    std::atomic<bool> stop{false};
    std::atomic<int> late_frames{0};
    std::atomic<int> delivered{0};

    // A view whose deliveries count as late once remove() has returned.
    struct Watched {
        std::atomic<bool> gone{false};
        std::atomic<int> frames{0};
    };
    auto watched_deliver = [&](const std::shared_ptr<Watched>& w) {
        return [&, w](lv_draw_buf_t* f, CameraFanOut::RetiredPtr) {
            // Read the frame: a buffer freed under the delivery trips ASAN.
            volatile uint8_t first = static_cast<const uint8_t*>(f->data)[0];
            (void)first;
            if (w->gone.load()) {
                ++late_frames;
            }
            ++w->frames;
        };
    };

    const int retired_before = RetiredFrameBuffers::live_buffers();
    auto steady_plain = fan_out.add([&](lv_draw_buf_t*, CameraFanOut::RetiredPtr) { ++delivered; },
                                    nullptr, {}, 0, 0, -1);
    std::thread stream([&] {
        TestFrame small;
        lv_draw_buf_t* big = CameraStream::create_draw_buf(kW * 2, kH * 2, LV_COLOR_FORMAT_RGB888);
        for (int i = 0; !stop.load(); ++i) {
            fan_out.deliver(i % 7 == 0 ? big : small.buf);
            if (i % 11 == 0) {
                // The stream replacing a buffer on a resize.
                fan_out.retire_handler()(
                    CameraStream::create_draw_buf(kW, kH, LV_COLOR_FORMAT_RGB888));
            }
        }
        CameraStream::destroy_draw_buf(big);
    });

    // Wait for the stream thread to be delivering before the views churn.
    while (delivered.load() == 0) {
        std::this_thread::yield();
    }
    for (int i = 0; i < 2000; ++i) {
        auto w = std::make_shared<Watched>();
        auto sink = fan_out.add(watched_deliver(w), nullptr,
                                rotated(i % 2 ? CameraRotation::Rotate90 : CameraRotation::None),
                                100 + i, 50, i % 3 == 0 ? 0 : 15);
        sink->set_max_fps(i % 5);
        steady_plain->set_max_fps(i % 2 ? -1 : 30);
        (void)fan_out.decode_target();
        (void)fan_out.stream_fps();
        std::this_thread::yield();
        if (i == 1) {
            // One churning view is really delivered to while it lives. The
            // others leave as the scheduler lets them, frame or no frame.
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
            while (w->frames.load() == 0 && std::chrono::steady_clock::now() < deadline) {
                std::this_thread::yield();
            }
            CHECK(w->frames.load() > 0);
        }
        fan_out.remove(sink);
        w->gone.store(true);
    }
    stop.store(true);
    stream.join();

    CHECK(late_frames.load() == 0);
    // With every view gone, every retired buffer is freed.
    fan_out.remove(steady_plain);
    CHECK(RetiredFrameBuffers::live_buffers() == retired_before);
}

TEST_CASE("CameraFanOut: a paused view does not keep a plain view copying",
          "[camera][camera_fan_out]") {
    CameraFanOut fan_out;
    Received active;
    Received paused;
    auto active_sink = fan_out.add(active.deliver(), active.status(), {}, 0, 0, 15);
    auto paused_sink = fan_out.add(paused.deliver(), paused.status(), {}, 0, 0, 0);
    TestFrame frame;
    fan_out.deliver(frame.buf);
    REQUIRE(active.frames.size() == 1);
    CHECK(active.frames[0] == frame.buf);
    CHECK(paused.frames.empty());
}

TEST_CASE("CameraFanOut: freezing a sole plain view hands it a copy and lets stream buffers go",
          "[camera][camera_fan_out]") {
    CameraFanOut fan_out;
    Received view;
    const int retired_before = RetiredFrameBuffers::live_buffers();
    auto sink = fan_out.add(view.deliver(), view.status(), {}, 0, 0, 15);
    TestFrame frame;
    fan_out.deliver(frame.buf);
    REQUIRE(view.frames.size() == 1);
    REQUIRE(view.frames[0] == frame.buf);

    sink->set_max_fps(0);
    fan_out.freeze(sink);
    REQUIRE(view.frames.size() == 2);
    lv_draw_buf_t* frozen = view.frames[1];
    CHECK(frozen != frame.buf);
    CHECK(source_of(frozen, kW - 1, 1) == std::make_pair(kW - 1, 1));
    view.retired.clear(); // the copy is shown

    // Other views drive resizes; the paused one holds no stream buffer.
    Received other;
    auto other_sink =
        fan_out.add(other.deliver(), other.status(), rotated(CameraRotation::Rotate90), 0, 0, 15);
    for (int i = 0; i < 5; ++i) {
        fan_out.retire_handler()(CameraStream::create_draw_buf(kW, kH, LV_COLOR_FORMAT_RGB888));
        fan_out.deliver(frame.buf);
    }
    other.retired.clear();
    CHECK(RetiredFrameBuffers::live_buffers() == retired_before);
    CHECK(view.frames.size() == 2);
    CHECK(source_of(frozen, kW - 1, 1) == std::make_pair(kW - 1, 1));

    fan_out.remove(other_sink);
    fan_out.remove(sink);
}

#endif // HELIX_HAS_CAMERA
