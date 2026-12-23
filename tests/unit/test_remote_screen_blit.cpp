// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_remote_screen_blit.cpp
 * @brief blit_remote_frame: format conversion, source origin and both bounds guards.
 *
 * Every remote-screen sink copies dirty rects through this one function, into an
 * mmapped framebuffer or a heap shadow. A heap shadow has no mapping slack, so the
 * target bound matters as much as the source one.
 */

#include "remote_screen_blit.h"
#include "remote_screen_sink.h"

#include <cstdint>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix;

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

TEST_CASE("blit: partial-mode origin reads the rect's own row 0", "[remote_screen][blit]") {
    // A 4x2 source holding only the dirty rect, which sits at (10,20) on a 32x32 display.
    std::vector<uint8_t> src(4 * 2 * 4);
    for (size_t i = 0; i < src.size(); ++i) {
        src[i] = static_cast<uint8_t>(i + 1);
    }
    auto f = frame_of(src.data(), 10, 20, 13, 21, 16, RemoteScreenPixelFormat::BGRA8888, 32, 32);
    f.px_map_x = 10;
    f.px_map_y = 20;
    f.px_map_len = src.size();
    Target t(32, 32, 32);
    auto r = blit_remote_frame(f, t.view);
    REQUIRE(r.status == BlitStatus::Copied);
    const size_t at = static_cast<size_t>(20) * t.view.stride + 10 * 4;
    CHECK(t.bytes[at] == 1);
    CHECK(t.bytes[at + t.view.stride] == src[16]); // second rect row comes from source row 1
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

TEST_CASE("blit: rect clamped at the right/bottom edge reports the clamped w/h",
          "[remote_screen][blit]") {
    std::vector<uint8_t> src(16 * 16 * 4, 0x55);
    auto f = frame_of(src.data(), 4, 6, 15, 15, 64, RemoteScreenPixelFormat::BGRA8888, 16, 16);
    Target t(8, 8, 32);
    auto r = blit_remote_frame(f, t.view);
    REQUIRE(r.status == BlitStatus::Copied);
    CHECK(r.x == 4);
    CHECK(r.y == 6);
    CHECK(r.w == 4);
    CHECK(r.h == 2);
}

TEST_CASE("blit: Unknown format and null px_map return their statuses", "[remote_screen][blit]") {
    std::vector<uint8_t> src(16, 0);
    Target t(2, 2, 32);
    CHECK(blit_remote_frame(
              frame_of(src.data(), 0, 0, 1, 1, 8, RemoteScreenPixelFormat::Unknown, 2, 2), t.view)
              .status == BlitStatus::UnknownFormat);
    CHECK(blit_remote_frame(
              frame_of(nullptr, 0, 0, 1, 1, 8, RemoteScreenPixelFormat::BGRA8888, 2, 2), t.view)
              .status == BlitStatus::NoSource);
    CHECK(remote_frame_src_bpp(RemoteScreenPixelFormat::BGRA8888) == 4);
    CHECK(remote_frame_src_bpp(RemoteScreenPixelFormat::RGB565) == 2);
    CHECK(remote_frame_src_bpp(RemoteScreenPixelFormat::RGB888) == 3);
    CHECK(remote_frame_src_bpp(RemoteScreenPixelFormat::Unknown) == 0);
}

TEST_CASE("blit: with compare on, changed says whether any written byte differed",
          "[remote_screen][blit]") {
    // One case per conversion path: each compares in its own loop.
    struct Path {
        const char* name;
        RemoteScreenPixelFormat fmt;
        int src_bpp;
        int dst_bpp;
    };
    const Path paths[] = {
        {"same format", RemoteScreenPixelFormat::BGRA8888, 4, 32},
        {"RGB565 to 32bpp", RemoteScreenPixelFormat::RGB565, 2, 32},
        {"BGRA to 16bpp", RemoteScreenPixelFormat::BGRA8888, 4, 16},
    };
    for (const Path& p : paths) {
        DYNAMIC_SECTION(p.name) {
            std::vector<uint8_t> src(4 * 2 * static_cast<size_t>(p.src_bpp), 0x5A);
            const auto f =
                frame_of(src.data(), 0, 0, 3, 1, static_cast<uint32_t>(4 * p.src_bpp), p.fmt, 4, 2);
            Target t(4, 2, p.dst_bpp);
            t.view.compare = true;

            CHECK(blit_remote_frame(f, t.view).changed); // an empty target differs
            const std::vector<uint8_t> after_first = t.bytes;
            CHECK_FALSE(blit_remote_frame(f, t.view).changed);
            CHECK(t.bytes == after_first);

            // One color byte of the last pixel alone (BGRA's alpha does not reach RGB565).
            src[src.size() - 2] ^= 0xFF;
            const auto r = blit_remote_frame(f, t.view);
            CHECK(r.changed);
            CHECK(t.bytes != after_first);
            CHECK_FALSE(blit_remote_frame(f, t.view).changed);
        }
    }
}
