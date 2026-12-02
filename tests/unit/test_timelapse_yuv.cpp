// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "timelapse_yuv.h"

#include <algorithm>
#include <cstdlib>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix::timelapse;

namespace {

// Pure red in each matrix's limited-range YUV.
constexpr uint8_t kRed601[3] = {81, 90, 240};
constexpr uint8_t kRed709[3] = {63, 102, 240};

enum class Chroma { Planar, Nv12, Nv21 };

/// A solid @p yuv image of @p w x @p h whose rows are @p pad bytes wider than
/// the picture, the padding filled with a value that would show as color.
struct TestImage {
    std::vector<uint8_t> y, u, v, uv;
    YuvImage image;

    TestImage(int w, int h, const uint8_t yuv[3], Chroma chroma = Chroma::Planar, int pad = 0) {
        const int y_stride = w + pad;
        const int cw = w / 2;
        const int ch = h / 2;
        y.assign(static_cast<size_t>(y_stride) * h, 255);
        for (int r = 0; r < h; ++r) {
            std::fill_n(y.begin() + r * y_stride, w, yuv[0]);
        }
        image.width = w;
        image.height = h;
        image.y = {y.data(), y_stride, 1};
        if (chroma == Chroma::Planar) {
            const int c_stride = cw + pad;
            u.assign(static_cast<size_t>(c_stride) * ch, 0);
            v.assign(static_cast<size_t>(c_stride) * ch, 0);
            for (int r = 0; r < ch; ++r) {
                std::fill_n(u.begin() + r * c_stride, cw, yuv[1]);
                std::fill_n(v.begin() + r * c_stride, cw, yuv[2]);
            }
            image.u = {u.data(), c_stride, 1};
            image.v = {v.data(), c_stride, 1};
            return;
        }
        const int c_stride = cw * 2 + pad;
        uv.assign(static_cast<size_t>(c_stride) * ch, 0);
        for (int r = 0; r < ch; ++r) {
            for (int c = 0; c < cw; ++c) {
                uv[r * c_stride + 2 * c] = chroma == Chroma::Nv12 ? yuv[1] : yuv[2];
                uv[r * c_stride + 2 * c + 1] = chroma == Chroma::Nv12 ? yuv[2] : yuv[1];
            }
        }
        const uint8_t* first = uv.data();
        const uint8_t* second = uv.data() + 1;
        image.u = {chroma == Chroma::Nv12 ? first : second, c_stride, 2};
        image.v = {chroma == Chroma::Nv12 ? second : first, c_stride, 2};
    }
};

bool near(int a, int b) {
    return std::abs(a - b) <= 4;
}

/// Every XRGB8888 pixel of @p frame is pure red: B,G,R,X in memory.
bool all_red_xrgb(const std::vector<uint8_t>& frame) {
    for (size_t i = 0; i + 3 < frame.size(); i += 4) {
        if (!near(frame[i], 0) || !near(frame[i + 1], 0) || !near(frame[i + 2], 255)) {
            return false;
        }
    }
    return !frame.empty();
}

} // namespace

TEST_CASE("YUV crop: planes move to the crop's corner, chroma at half",
          "[timelapse][player][yuv]") {
    TestImage t(16, 8, kRed601, Chroma::Nv12, 4);
    const YuvImage c = crop_yuv(t.image, {4, 2, 14, 8});
    CHECK(c.width == 10);
    CHECK(c.height == 6);
    CHECK(c.y.data == t.image.y.data + 2 * t.image.y.row_stride + 4);
    // Half the rows and half the columns, each chroma sample two bytes apart.
    CHECK(c.u.data == t.image.u.data + 1 * t.image.u.row_stride + 2 * 2);
    CHECK(c.v.data == t.image.v.data + 1 * t.image.v.row_stride + 2 * 2);
    CHECK(c.y.row_stride == t.image.y.row_stride);
}

TEST_CASE("YUV crop: an odd corner rounds down to a chroma sample, a crop past the edge clamps",
          "[timelapse][player][yuv]") {
    TestImage t(16, 8, kRed601);
    const YuvImage c = crop_yuv(t.image, {3, 1, 40, 40});
    CHECK(c.y.data == t.image.y.data + 0 * t.image.y.row_stride + 2);
    CHECK(c.width == 14);
    CHECK(c.height == 8);
    CHECK(crop_yuv(t.image, {8, 4, 8, 6}).width == 0);
}

TEST_CASE("YUV matrix: the decoder's color standard and range, else the height",
          "[timelapse][player][yuv]") {
    CHECK(yuv_matrix_for(0, 0, 1080) == YuvMatrix::Bt709);
    CHECK(yuv_matrix_for(0, 0, 480) == YuvMatrix::Bt601);
    CHECK(yuv_matrix_for(1, 2, 480) == YuvMatrix::Bt709);
    CHECK(yuv_matrix_for(4, 0, 1080) == YuvMatrix::Bt601);
    CHECK(yuv_matrix_for(2, 1, 1080) == YuvMatrix::Bt601Full);
    CHECK(yuv_matrix_for(0, 1, 1080) == YuvMatrix::Bt709Full);
}

TEST_CASE("YUV convert: red comes out in each display layout's byte order",
          "[timelapse][player][yuv]") {
    TestImage t(8, 8, kRed601);
    YuvConverter conv;
    std::vector<uint8_t> out;

    REQUIRE(conv.convert(t.image, {8, 8}, RawPixelFormat::Xrgb8888, YuvMatrix::Bt601, out));
    CHECK(out.size() == frame_bytes({8, 8}, RawPixelFormat::Xrgb8888));
    CHECK(all_red_xrgb(out));

    REQUIRE(conv.convert(t.image, {8, 8}, RawPixelFormat::Rgb888, YuvMatrix::Bt601, out));
    REQUIRE(out.size() == 8 * 8 * 3);
    CHECK((near(out[0], 0) && near(out[1], 0) && near(out[2], 255))); // B,G,R

    REQUIRE(conv.convert(t.image, {8, 8}, RawPixelFormat::Rgb565, YuvMatrix::Bt601, out));
    REQUIRE(out.size() == 8 * 8 * 2);
    CHECK((out[1] & 0xF8) == 0xF8); // rgb565le: red in the high byte's top bits
    CHECK(out[0] == 0x00);
}

TEST_CASE("YUV convert: interleaved chroma either way round reads as planar",
          "[timelapse][player][yuv]") {
    YuvConverter conv;
    std::vector<uint8_t> out;
    for (Chroma chroma : {Chroma::Nv12, Chroma::Nv21}) {
        TestImage t(8, 8, kRed601, chroma, 6);
        REQUIRE(conv.convert(t.image, {8, 8}, RawPixelFormat::Xrgb8888, YuvMatrix::Bt601, out));
        CHECK(all_red_xrgb(out));
    }
}

TEST_CASE("YUV convert: a padded, cropped image scales to the output without its padding",
          "[timelapse][player][yuv]") {
    TestImage t(32, 16, kRed709, Chroma::Nv12, 16);
    const YuvImage c = crop_yuv(t.image, {0, 0, 24, 16});
    YuvConverter conv;
    std::vector<uint8_t> out;
    REQUIRE(conv.convert(c, {12, 8}, RawPixelFormat::Xrgb8888, YuvMatrix::Bt709, out));
    CHECK(out.size() == frame_bytes({12, 8}, RawPixelFormat::Xrgb8888));
    CHECK(all_red_xrgb(out));
}

TEST_CASE("YUV convert: an image it cannot read is refused", "[timelapse][player][yuv]") {
    TestImage t(8, 8, kRed601);
    YuvConverter conv;
    std::vector<uint8_t> out;
    YuvImage odd = t.image;
    odd.u.pixel_stride = 3;
    CHECK_FALSE(conv.convert(odd, {8, 8}, RawPixelFormat::Xrgb8888, YuvMatrix::Bt601, out));
    CHECK_FALSE(conv.convert(t.image, {0, 8}, RawPixelFormat::Xrgb8888, YuvMatrix::Bt601, out));
    CHECK_FALSE(conv.convert(crop_yuv(t.image, {4, 4, 4, 4}), {8, 8}, RawPixelFormat::Xrgb8888,
                             YuvMatrix::Bt601, out));
}
