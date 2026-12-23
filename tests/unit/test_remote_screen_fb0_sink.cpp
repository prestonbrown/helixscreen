// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_remote_screen_fb0_sink.cpp
 * @brief Fb0MailboxSink dirty-rect blit tests, backed by a temp file.
 *
 * The sink is pointed at a regular temp file sized like the U1's fb0
 * (480x320, stride 1920, 32bpp = 614400 bytes). The fbdev ioctls fail on a
 * regular file, so start() falls back to configure_geometry().
 *
 * Where px_map's pixel (0,0) sits is declared by the producer in
 * px_map_x/px_map_y, because it differs by LVGL render mode: DIRECT/FULL (SDL,
 * DRM) hands the whole display buffer, PARTIAL (the fbdev fallback) a buffer
 * reshaped to the dirty area (#1334). test_remote_screen_blit.cpp owns the
 * format, clamp and origin rules.
 */

#include "remote_screen_fb0_sink.h"
#include "remote_screen_sink.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <string>
#include <unistd.h>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix;

namespace {

constexpr int kFbW = 480;
constexpr int kFbH = 320;
constexpr uint32_t FB_STRIDE = 1920;                              // 480 * 4, no row padding
constexpr size_t kFbSize = static_cast<size_t>(FB_STRIDE) * kFbH; // 614400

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
    sink.configure_geometry(kFbW, kFbH, FB_STRIDE, 32);
    REQUIRE(sink.start());

    // Full-buffer source: RED across the whole buffer (incl. top-left), GREEN
    // only in the dirty rect (100,50)..(131,81). px_map is buffer origin.
    std::vector<uint8_t> src(kFbSize);
    fill_bgra_rect(src, FB_STRIDE, 0, 0, kFbW - 1, kFbH - 1, 0x00, 0x00, 0xFF,
                   0xFF);                                                     // red everywhere
    fill_bgra_rect(src, FB_STRIDE, 100, 50, 131, 81, 0x00, 0xFF, 0x00, 0xFF); // green rect

    // Flush only the green rect.
    sink.on_frame(make_frame(src.data(), 100, 50, 131, 81, FB_STRIDE));
    sink.stop();

    std::vector<uint8_t> fb = read_file(path);
    REQUIRE(fb.size() == kFbSize);

    // fb0 at the rect must be GREEN (the rect's content) — NOT red (top-left).
    for (int r = 50; r <= 81; ++r) {
        const size_t off = static_cast<size_t>(r) * FB_STRIDE + static_cast<size_t>(100) * 4;
        INFO("row " << r);
        REQUIRE(fb[off + 0] == 0x00); // B
        REQUIRE(fb[off + 1] == 0xFF); // G  <-- green, would be 0x00 if ghosting top-left
        REQUIRE(fb[off + 2] == 0x00); // R  <-- would be 0xFF (red) under the old bug
    }
    // Last column of the rect (131) is green too.
    const size_t last = static_cast<size_t>(60) * FB_STRIDE + static_cast<size_t>(131) * 4;
    REQUIRE(fb[last + 1] == 0xFF);

    // Outside the flushed rect: fb0 was never written for this frame -> stays 0.
    REQUIRE(fb[0] == 0x00);
    const size_t left = static_cast<size_t>(60) * FB_STRIDE + static_cast<size_t>(99) * 4;
    REQUIRE(fb[left + 0] == 0x00);
    REQUIRE(fb[left + 1] == 0x00);

    ::unlink(path.c_str());
}

TEST_CASE("Fb0MailboxSink: unsupported bpp leaves an inactive no-op sink", "[remote_screen][fb0]") {
    std::string path = make_temp_fb_sized(static_cast<size_t>(kFbW) * kFbH * 3); // 24bpp-ish

    Fb0MailboxSink sink(path);
    sink.configure_geometry(kFbW, kFbH, kFbW * 3, 24); // 24bpp is rejected
    REQUIRE_FALSE(sink.start());
    REQUIRE_FALSE(sink.wants_frames());

    ::unlink(path.c_str());
}

TEST_CASE("Fb0MailboxSink: failed start leaves an inactive no-op sink", "[remote_screen][fb0]") {
    Fb0MailboxSink sink("/proc/nonexistent_helix_fb0");
    sink.configure_geometry(kFbW, kFbH, FB_STRIDE, 32);

    REQUIRE_FALSE(sink.start());
    REQUIRE_FALSE(sink.wants_frames());

    std::vector<uint8_t> src(kFbSize, 0xFF);
    sink.on_frame(make_frame(src.data(), 0, 0, kFbW - 1, kFbH - 1, FB_STRIDE));

    sink.stop();
    REQUIRE_FALSE(sink.wants_frames());
}
