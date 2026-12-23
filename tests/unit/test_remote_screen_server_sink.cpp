// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2025-2026 356C LLC

#include "jpeg_encode.h"
#include "remote_screen_blit.h"
#include "remote_screen_fb0_sink.h"
#include "remote_screen_server_sink.h"
#include "remote_screen_sink.h"

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <fstream>
#include <string>
#include <thread>
#include <unistd.h>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix;
using namespace std::chrono_literals;

// ScreenFrameStore: viewer gating, the encode cache and rate cap, resizes.
//
// Every case drives an injected clock, so idle and rate windows are exact.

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

// blit_remote_frame: format conversion, source origin and both bounds guards.
//
// Every remote-screen sink copies dirty rects through this one function, into an
// mmapped framebuffer or a heap shadow. A heap shadow has no mapping slack, so the
// target bound matters as much as the source one.

namespace {

RemoteScreenFrame frame_of(const uint8_t* px, int32_t x1, int32_t y1, int32_t x2, int32_t y2,
                           uint32_t src_stride, RemoteScreenPixelFormat fmt, int32_t disp_w,
                           int32_t disp_h) {
    RemoteScreenFrame f;
    f.px_map = px;
    f.x1 = x1;
    f.y1 = y1;
    f.x2 = x2;
    f.y2 = y2;
    f.disp_w = disp_w;
    f.disp_h = disp_h;
    f.src_stride = src_stride;
    f.src_format = fmt;
    return f;
}

struct Target {
    std::vector<uint8_t> bytes;
    BlitTarget view;
    Target(int w, int h, int bpp) : bytes(static_cast<size_t>(w) * h * (bpp / 8), 0) {
        view =
            BlitTarget{bytes.data(), bytes.size(), static_cast<uint32_t>(w * (bpp / 8)), w, h, bpp};
    }
};

} // namespace

TEST_CASE("blit: each source format converts into each target depth or is refused",
          "[remote_screen][blit]") {
    using F = RemoteScreenPixelFormat;
    struct Row {
        const char* name;
        F fmt;
        std::vector<uint8_t> src;
        int dst_bpp;
        std::vector<uint8_t> out; // empty: the pair is refused
    };
    const Row rows[] = {
        {"BGRA to 32bpp", F::BGRA8888, {0x11, 0x22, 0x33, 0x44}, 32, {0x11, 0x22, 0x33, 0x44}},
        {"RGB565 red to 32bpp", F::RGB565, {0x00, 0xF8}, 32, {0x00, 0x00, 0xFF, 0xFF}},
        {"RGB565 to 16bpp", F::RGB565, {0x34, 0x12}, 16, {0x34, 0x12}},
        {"BGRA to 16bpp", F::BGRA8888, {0x10, 0x20, 0xF0, 0xFF}, 16, {0x02, 0xF1}},
        {"RGB888 to 24bpp",
         F::RGB888,
         {0x11, 0x22, 0x33, 0x44, 0x55, 0x66},
         24,
         {0x11, 0x22, 0x33, 0x44, 0x55, 0x66}},
        // Each would read or write at the wrong stride.
        {"RGB888 into 16bpp", F::RGB888, std::vector<uint8_t>(12, 0x7E), 16, {}},
        {"RGB888 into 32bpp", F::RGB888, std::vector<uint8_t>(12, 0x7E), 32, {}},
        {"RGB565 into 24bpp", F::RGB565, std::vector<uint8_t>(8, 0x7E), 24, {}},
        {"BGRA into 24bpp", F::BGRA8888, std::vector<uint8_t>(16, 0x7E), 24, {}},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        const int width = static_cast<int>(row.src.size()) / remote_frame_src_bpp(row.fmt);
        Target t(width, 1, row.dst_bpp);
        auto f = frame_of(row.src.data(), 0, 0, width - 1, 0, static_cast<uint32_t>(row.src.size()),
                          row.fmt, width, 1);
        f.px_map_len = row.src.size();
        const BlitResult r = blit_remote_frame(f, t.view);
        CHECK_FALSE(r.changed); // compare is off
        if (row.out.empty()) {
            CHECK(r.status == BlitStatus::UnknownFormat);
            CHECK(t.bytes == std::vector<uint8_t>(t.bytes.size(), 0));
        } else {
            CHECK(r.status == BlitStatus::Copied);
            CHECK(t.bytes == row.out);
        }
    }
}

TEST_CASE("blit: a rect that would leave the source or target writes nothing",
          "[remote_screen][blit]") {
    constexpr size_t kBytes = 8 * 8 * 4;
    struct Row {
        const char* name;
        int32_t y1, y2;
        size_t px_map_len; // 0: inferred from stride and display height
        int32_t origin;    // px_map_x and px_map_y
        size_t target_len;
        BlitStatus status;
    };
    const Row rows[] = {
        {"source one byte short", 0, 7, kBytes - 1, 0, kBytes, BlitStatus::SourceOutOfBounds},
        // The display is 8 rows, the renderer's buffer only 3.
        {"past px_map_len", 5, 6, 3 * 32, 0, kBytes, BlitStatus::SourceOutOfBounds},
        {"before the source origin", 0, 3, 0, 4, kBytes, BlitStatus::BeforeOrigin},
        {"target one byte short", 6, 7, 0, 0, kBytes - 1, BlitStatus::TargetOutOfBounds},
    };
    const std::vector<uint8_t> src(kBytes, 0xAB);
    for (const auto& row : rows) {
        INFO(row.name);
        auto f =
            frame_of(src.data(), 0, row.y1, 7, row.y2, 32, RemoteScreenPixelFormat::BGRA8888, 8, 8);
        f.px_map_len = row.px_map_len;
        f.px_map_x = row.origin;
        f.px_map_y = row.origin;
        Target t(8, 8, 32);
        t.view.len = row.target_len;
        CHECK(blit_remote_frame(f, t.view).status == row.status);
        CHECK(t.bytes == std::vector<uint8_t>(t.bytes.size(), 0));
    }
}

// Fb0MailboxSink dirty-rect blit tests, backed by a temp file.
//
// The sink is pointed at a regular temp file sized like the U1's fb0
// (480x320, stride 1920, 32bpp = 614400 bytes). The fbdev ioctls fail on a
// regular file, so start() falls back to configure_geometry().
//
// Where px_map's pixel (0,0) sits is declared by the producer in
// px_map_x/px_map_y, because it differs by LVGL render mode: DIRECT/FULL (SDL,
// DRM) hands the whole display buffer, PARTIAL (the fbdev fallback) a buffer
// reshaped to the dirty area (#1334). The blit cases above own the
// format, clamp and origin rules.

namespace {

constexpr int kFbW = 480;
constexpr int kFbH = 320;
constexpr uint32_t kFbStride = 1920;                              // 480 * 4, no row padding
constexpr size_t kFbSize = static_cast<size_t>(kFbStride) * kFbH; // 614400

std::vector<uint8_t> read_file(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    return std::vector<uint8_t>((std::istreambuf_iterator<char>(in)),
                                std::istreambuf_iterator<char>());
}

std::string make_temp_fb_sized(size_t bytes) {
    char tmpl[] = "/tmp/helix_fb0_XXXXXX";
    int fd = ::mkstemp(tmpl);
    REQUIRE(fd >= 0);
    REQUIRE(::ftruncate(fd, static_cast<off_t>(bytes)) == 0);
    ::close(fd);
    return std::string(tmpl);
}

std::string make_temp_fb() {
    return make_temp_fb_sized(kFbSize);
}

// A frame whose px_map is a FULL-buffer-origin source (stride spans the whole
// display width). x1..y2 are absolute coords into that buffer.
RemoteScreenFrame make_frame(const uint8_t* px, int32_t x1, int32_t y1, int32_t x2, int32_t y2,
                             uint32_t src_stride,
                             RemoteScreenPixelFormat fmt = RemoteScreenPixelFormat::BGRA8888) {
    RemoteScreenFrame f;
    f.px_map = px;
    f.x1 = x1;
    f.y1 = y1;
    f.x2 = x2;
    f.y2 = y2;
    f.disp_w = kFbW;
    f.disp_h = kFbH;
    f.color_format = 18;
    f.src_stride = src_stride;
    f.src_format = fmt;
    return f;
}

// Fill a BGRA rect [x1,x2]x[y1,y2] within a full-size (kFbW x kFbH) buffer.
void fill_bgra_rect(std::vector<uint8_t>& buf, uint32_t stride, int x1, int y1, int x2, int y2,
                    uint8_t b, uint8_t g, uint8_t r, uint8_t a) {
    for (int y = y1; y <= y2; ++y) {
        for (int x = x1; x <= x2; ++x) {
            size_t o = static_cast<size_t>(y) * stride + static_cast<size_t>(x) * 4;
            buf[o + 0] = b;
            buf[o + 1] = g;
            buf[o + 2] = r;
            buf[o + 3] = a;
        }
    }
}

} // namespace

TEST_CASE("Fb0MailboxSink: partial rect copies ITS content, not top-left (ghost regression)",
          "[remote_screen][fb0]") {
    std::string path = make_temp_fb();

    Fb0MailboxSink sink(path);
    sink.configure_geometry(kFbW, kFbH, kFbStride, 32);
    REQUIRE(sink.start());

    // Full-buffer source: RED across the whole buffer (incl. top-left), GREEN
    // only in the dirty rect (100,50)..(131,81). px_map is buffer origin.
    std::vector<uint8_t> src(kFbSize);
    fill_bgra_rect(src, kFbStride, 0, 0, kFbW - 1, kFbH - 1, 0x00, 0x00, 0xFF,
                   0xFF);                                                     // red everywhere
    fill_bgra_rect(src, kFbStride, 100, 50, 131, 81, 0x00, 0xFF, 0x00, 0xFF); // green rect

    // Flush only the green rect.
    sink.on_frame(make_frame(src.data(), 100, 50, 131, 81, kFbStride));
    sink.stop();

    std::vector<uint8_t> fb = read_file(path);
    REQUIRE(fb.size() == kFbSize);

    // fb0 at the rect must be GREEN (the rect's content) — NOT red (top-left).
    for (int r = 50; r <= 81; ++r) {
        const size_t off = static_cast<size_t>(r) * kFbStride + static_cast<size_t>(100) * 4;
        INFO("row " << r);
        REQUIRE(fb[off + 0] == 0x00); // B
        REQUIRE(fb[off + 1] == 0xFF); // G  <-- green, would be 0x00 if ghosting top-left
        REQUIRE(fb[off + 2] == 0x00); // R  <-- would be 0xFF (red) under the old bug
    }
    // Last column of the rect (131) is green too.
    const size_t last = static_cast<size_t>(60) * kFbStride + static_cast<size_t>(131) * 4;
    REQUIRE(fb[last + 1] == 0xFF);

    // Outside the flushed rect: fb0 was never written for this frame -> stays 0.
    REQUIRE(fb[0] == 0x00);
    const size_t left = static_cast<size_t>(60) * kFbStride + static_cast<size_t>(99) * 4;
    REQUIRE(fb[left + 0] == 0x00);
    REQUIRE(fb[left + 1] == 0x00);

    ::unlink(path.c_str());
}
