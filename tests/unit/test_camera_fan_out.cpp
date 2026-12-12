// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_camera_fan_out.cpp
 * @brief One stream's frames handed to every view of it, each turned and
 *        paced its own way.
 */

#include "lvgl.h"

#include "../catch_amalgamated.hpp"

#if HELIX_HAS_CAMERA
#include "camera_fan_out.h"

#include <cstdint>
#include <memory>
#include <string>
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
    std::vector<std::string> statuses;
    CameraFanOut::DeliverFn deliver() {
        return [this](lv_draw_buf_t* f) { frames.push_back(f); };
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

    // Untransformed: the stream's own buffer, no copy.
    CHECK(plain.frames[0] == frame.buf);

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

    fan_out.remove(tall);
    CHECK(fan_out.decode_target() == std::make_pair(400, 200));
}

#endif // HELIX_HAS_CAMERA
