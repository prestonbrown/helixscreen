// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_remote_screen_server_sink.cpp
 * @brief ScreenFrameStore: viewer gating, the encode cache and rate cap, resizes.
 *
 * Every case drives an injected clock, so idle and rate windows are exact.
 */

#include "jpeg_encode.h"
#include "remote_screen_server_sink.h"

#include <chrono>
#include <cstdint>
#include <thread>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix;
using namespace std::chrono_literals;

namespace {

struct FakeClock {
    std::chrono::steady_clock::time_point now = std::chrono::steady_clock::time_point{} + 1h;
    ScreenFrameStore::Clock fn() {
        return [this] { return now; };
    }
};

/// A full-screen BGRA frame of one color, drawn with no secret on the display.
struct SolidFrame {
    std::vector<uint8_t> px;
    RemoteScreenFrame f;
    SolidFrame(int w, int h, uint8_t shade) : px(static_cast<size_t>(w) * h * 4, shade) {
        f.px_map = px.data();
        f.px_map_len = px.size();
        f.x2 = w - 1;
        f.y2 = h - 1;
        f.disp_w = w;
        f.disp_h = h;
        f.src_stride = static_cast<uint32_t>(w * 4);
        f.src_format = RemoteScreenPixelFormat::BGRA8888;
        f.secret = ScreenSecret::Absent;
    }
};

constexpr SnapshotRateCap kCap{5, 2};

std::vector<uint8_t> encode(const std::vector<uint8_t>& rgb, int w, int h) {
    std::vector<uint8_t> out;
    REQUIRE(encode_jpeg_rgb888(rgb.data(), w, h, kRemoteScreenJpegQuality, out));
    return out;
}

/// The JPEG the store serves for a SolidFrame of @p shade.
std::vector<uint8_t> solid_jpeg(int w, int h, uint8_t shade) {
    return encode(std::vector<uint8_t>(static_cast<size_t>(w) * h * 3, shade), w, h);
}

std::vector<uint8_t> placeholder_jpeg(int w, int h) {
    std::vector<uint8_t> rgb;
    draw_screen_placeholder_rgb888(w, h, rgb);
    return encode(rgb, w, h);
}

std::vector<uint8_t> served(ScreenFrameStore& store) {
    auto snap = store.snapshot(false, kCap);
    REQUIRE(snap.has_value());
    return *snap->jpeg;
}

} // namespace

TEST_CASE("store: release_if_idle frees buffers only after idle", "[remote_screen][server_sink]") {
    FakeClock clock;
    ScreenFrameStore store(clock.fn());
    store.note_request();
    SolidFrame frame(40, 30, 0x80);
    store.on_frame(frame.f);
    REQUIRE(store.snapshot(false, kCap).has_value());

    CHECK_FALSE(store.release_if_idle());
    CHECK(store.frame_size() == std::pair{40, 30});
    CHECK(store.snapshot(false, kCap).has_value());

    clock.now += std::chrono::milliseconds(kViewerIdleMs);
    CHECK(store.release_if_idle());
    CHECK(store.frame_size() == std::pair{0, 0});
    CHECK_FALSE(store.snapshot(false, kCap).has_value());
}

TEST_CASE("store: repainting the same pixels keeps the generation and the encoded JPEG",
          "[remote_screen][server_sink]") {
    FakeClock clock;
    ScreenFrameStore store(clock.fn());
    store.note_request();
    SolidFrame a(16, 16, 0x40);
    store.on_frame(a.f);
    const uint64_t gen = store.generation();
    auto first = store.snapshot(false, kCap);
    REQUIRE(first.has_value());

    store.on_frame(a.f);
    CHECK(store.generation() == gen);
    clock.now += 10s; // far past any rate window
    store.note_request();
    auto again = store.snapshot(false, kCap);
    REQUIRE(again.has_value());
    CHECK(again->jpeg.get() == first->jpeg.get()); // no second encode
    CHECK(again->generation == first->generation);

    SolidFrame b(16, 16, 0x41);
    store.on_frame(b.f);
    CHECK(store.generation() == gen + 1);
}

TEST_CASE("store: abort_waits wakes a waiter early", "[remote_screen][server_sink]") {
    ScreenFrameStore store;
    const uint64_t gen = store.full_generation();
    std::thread aborter([&] {
        std::this_thread::sleep_for(20ms);
        store.abort_waits();
    });
    const auto start = std::chrono::steady_clock::now();
    CHECK_FALSE(store.wait_for_full_refresh_after(gen, 5000ms));
    CHECK(std::chrono::steady_clock::now() - start < 2000ms);
    aborter.join();
}

TEST_CASE("server sink forwards gating and frames to its store", "[remote_screen][server_sink]") {
    FakeClock clock;
    auto store = std::make_shared<ScreenFrameStore>(clock.fn());
    ScreenServerSink sink(store);
    REQUIRE(sink.start());
    CHECK_FALSE(sink.wants_frames());
    store->note_request();
    CHECK(sink.wants_frames());
    const uint64_t gen = store->generation();
    SolidFrame frame(8, 8, 9);
    sink.on_frame(frame.f);
    CHECK(store->generation() == gen + 1);
    REQUIRE(store->frame_size() == std::pair{8, 8});
    sink.stop();
    CHECK(store->frame_size() == std::pair{0, 0});
}

// The pairing code is never served: a frame drawn while it was on the display is
// replaced by the placeholder until a whole repaint without it has landed.

TEST_CASE("secret: a frame not known to be free of the code serves the placeholder",
          "[remote_screen][server_sink][secret]") {
    for (auto secret : {ScreenSecret::Shown, ScreenSecret::Unknown}) {
        CAPTURE(static_cast<int>(secret));
        FakeClock clock;
        ScreenFrameStore store(clock.fn());
        store.note_request();
        SolidFrame live(32, 24, 0x55);
        store.on_frame(live.f);
        REQUIRE(served(store) == solid_jpeg(32, 24, 0x55));
        const uint64_t live_gen = store.snapshot(false, kCap)->generation;

        SolidFrame code(32, 24, 0x99);
        code.f.secret = secret;
        store.on_frame(code.f);
        const auto snap = store.snapshot(false, kCap);
        REQUIRE(snap.has_value());
        CHECK(*snap->jpeg == placeholder_jpeg(32, 24));
        CHECK(*snap->jpeg != solid_jpeg(32, 24, 0x99));
        // A new generation, so an open stream sends the placeholder too.
        CHECK(snap->generation > live_gen);
        CHECK_FALSE(store.screen_clean());

        // Neither the rate window nor more such refreshes reveal the screen.
        clock.now += 10s;
        store.on_frame(code.f);
        CHECK(served(store) == placeholder_jpeg(32, 24));
    }
}

TEST_CASE("secret: the screen comes back only after a full repaint drawn without the code",
          "[remote_screen][server_sink][secret]") {
    FakeClock clock;
    ScreenFrameStore store(clock.fn());
    store.note_request();
    SolidFrame code(32, 24, 0x99);
    code.f.secret = ScreenSecret::Shown;
    store.on_frame(code.f);
    REQUIRE(served(store) == placeholder_jpeg(32, 24));

    // A partial refresh with the code gone may leave its pixels elsewhere in the shadow.
    SolidFrame gone(32, 24, 0x44);
    store.on_frame(gone.f);
    CHECK(served(store) == placeholder_jpeg(32, 24));
    CHECK(store.note_request() == ScreenFrameStore::Need::FullRedraw);

    // A whole repaint that has the code on it again does not count.
    store.note_full_invalidate();
    store.on_frame(code.f);
    store.on_frame(gone.f);
    CHECK(served(store) == placeholder_jpeg(32, 24));

    store.note_full_invalidate();
    store.on_frame(gone.f);
    CHECK(store.screen_clean());
    CHECK(served(store) == solid_jpeg(32, 24, 0x44));
}

TEST_CASE("secret: a repaint in stripes reveals the screen only on its last stripe",
          "[remote_screen][server_sink][secret]") {
    ScreenFrameStore store;
    store.note_request();
    SolidFrame code(8, 8, 0x99);
    code.f.secret = ScreenSecret::Shown;
    store.on_frame(code.f);

    store.note_full_invalidate();
    SolidFrame stripe(8, 8, 0x22);
    stripe.f.last_in_refresh = false;
    store.on_frame(stripe.f);
    CHECK_FALSE(store.screen_clean());
    CHECK(served(store) == placeholder_jpeg(8, 8));
    stripe.f.last_in_refresh = true;
    store.on_frame(stripe.f);
    CHECK(store.screen_clean());
}
