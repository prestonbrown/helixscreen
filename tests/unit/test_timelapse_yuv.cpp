// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "timelapse_yuv.h"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <string>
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
        const int cw = (w + 1) / 2;
        const int ch = (h + 1) / 2;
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
    // The whole window moves back with an odd corner: its size stays.
    const YuvImage moved = crop_yuv(t.image, {1, 1, 9, 7});
    CHECK(moved.y.data == t.image.y.data);
    CHECK(moved.width == 8);
    CHECK(moved.height == 6);
}

TEST_CASE("YUV convert: an odd width and height convert, scaled or not",
          "[timelapse][player][yuv]") {
    YuvConverter conv;
    std::vector<uint8_t> out;
    for (Chroma chroma : {Chroma::Planar, Chroma::Nv12}) {
        TestImage t(7, 5, kRed601, chroma, 3);
        REQUIRE(conv.convert(t.image, {7, 5}, RawPixelFormat::Xrgb8888, YuvMatrix::Bt601, out));
        CHECK(all_red_xrgb(out));
        REQUIRE(conv.convert(t.image, {5, 3}, RawPixelFormat::Xrgb8888, YuvMatrix::Bt601, out));
        CHECK(out.size() == frame_bytes({5, 3}, RawPixelFormat::Xrgb8888));
        CHECK(all_red_xrgb(out));
    }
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

TEST_CASE("YUV buffer: a planar decoder buffer's planes follow its stride and slice height",
          "[timelapse][player][yuv]") {
    std::vector<uint8_t> buf(16 * 10 + 2 * 8 * 5, 0);
    ByteBufferLayout layout;
    layout.color_format = 19; // COLOR_FormatYUV420Planar
    layout.width = 12;
    layout.height = 8;
    layout.stride = 16;
    layout.slice_height = 10;
    const auto image = yuv_image_in_buffer(buf.data(), buf.size(), layout);
    REQUIRE(image.has_value());
    CHECK(image->y.row_stride == 16);
    CHECK(image->u.data == buf.data() + 160);
    CHECK(image->v.data == buf.data() + 160 + 8 * 5);
    CHECK(image->u.row_stride == 8);
    CHECK(image->u.pixel_stride == 1);
    CHECK(image->width == 12);
}

TEST_CASE("YUV buffer: a padded NV12 buffer with an inclusive crop converts to the picture only",
          "[timelapse][player][yuv]") {
    // 20x12 picture in a 32-byte stride, 16-row slice; padding holds values
    // that would show as color.
    const int stride = 32, slice = 16, w = 20, h = 12;
    std::vector<uint8_t> buf(static_cast<size_t>(stride) * slice * 3 / 2, 255);
    for (int r = 0; r < h; ++r) {
        std::fill_n(buf.begin() + r * stride, w, kRed601[0]);
    }
    for (int r = 0; r < h / 2; ++r) {
        for (int c = 0; c < w / 2; ++c) {
            buf[stride * slice + r * stride + 2 * c] = kRed601[1];
            buf[stride * slice + r * stride + 2 * c + 1] = kRed601[2];
        }
    }
    ByteBufferLayout layout;
    layout.color_format = 21; // COLOR_FormatYUV420SemiPlanar
    layout.width = stride;
    layout.height = slice;
    layout.stride = stride;
    layout.slice_height = slice;
    layout.crop_left = 0;
    layout.crop_top = 0;
    layout.crop_right = w - 1;
    layout.crop_bottom = h - 1;
    const auto image = yuv_image_in_buffer(buf.data(), buf.size(), layout);
    REQUIRE(image.has_value());
    CHECK(image->width == w);
    CHECK(image->height == h);
    YuvConverter conv;
    std::vector<uint8_t> out;
    REQUIRE(conv.convert(*image, {10, 6}, RawPixelFormat::Xrgb8888, YuvMatrix::Bt601, out));
    CHECK(all_red_xrgb(out));
}

namespace {

/// A MediaImage2 blob: 8-bit YUV @p w x @p h, each plane's {offset, column
/// step, row step}, chroma halved both ways.
std::vector<uint8_t> media_image2(int w, int h, const int planes[3][3], uint32_t bit_depth = 8) {
    std::vector<uint32_t> words = {
        1, 3, static_cast<uint32_t>(w), static_cast<uint32_t>(h), bit_depth, bit_depth};
    for (int p = 0; p < 3; ++p) {
        const uint32_t sub = p == 0 ? 1 : 2;
        words.insert(words.end(),
                     {static_cast<uint32_t>(planes[p][0]), static_cast<uint32_t>(planes[p][1]),
                      static_cast<uint32_t>(planes[p][2]), sub, sub});
    }
    words.resize(6 + 4 * 5, 0); // the fourth plane (alpha) is unused
    std::vector<uint8_t> blob(words.size() * 4);
    std::memcpy(blob.data(), words.data(), blob.size());
    return blob;
}

} // namespace

TEST_CASE("YUV buffer: a MediaImage2 places the planes of a flexible or vendor NV12 buffer",
          "[timelapse][player][yuv]") {
    constexpr int w = 8, h = 6, stride = 12, uv_at = stride * 8;
    std::vector<uint8_t> buf(uv_at + stride * 3, 255);
    for (int r = 0; r < h; ++r) {
        std::fill_n(buf.begin() + r * stride, w, kRed601[0]);
    }
    for (int r = 0; r < h / 2; ++r) {
        for (int c = 0; c < w / 2; ++c) {
            buf[uv_at + r * stride + 2 * c] = kRed601[1];
            buf[uv_at + r * stride + 2 * c + 1] = kRed601[2];
        }
    }
    const int planes[3][3] = {{0, 1, stride}, {uv_at, 2, stride}, {uv_at + 1, 2, stride}};
    ByteBufferLayout layout;
    layout.color_format = 0x7F420888; // COLOR_FormatYUV420Flexible
    layout.image_data = media_image2(w, h, planes);
    const auto image = yuv_image_in_buffer(buf.data(), buf.size(), layout);
    REQUIRE(image.has_value());
    CHECK(image->width == w);
    CHECK(image->height == h);
    YuvConverter conv;
    std::vector<uint8_t> out;
    REQUIRE(conv.convert(*image, {w, h}, RawPixelFormat::Xrgb8888, YuvMatrix::Bt601, out));
    CHECK(all_red_xrgb(out));

    // 10-bit samples, or a plane past the buffer's end, are not read.
    layout.image_data = media_image2(w, h, planes, 10);
    CHECK_FALSE(yuv_image_in_buffer(buf.data(), buf.size(), layout).has_value());
    const int past_end[3][3] = {{0, 1, stride}, {uv_at, 2, stride}, {uv_at + 40, 2, stride}};
    layout.image_data = media_image2(w, h, past_end);
    CHECK_FALSE(yuv_image_in_buffer(buf.data(), buf.size(), layout).has_value());
}

TEST_CASE("YUV buffer: vendor formats and short buffers are refused", "[timelapse][player][yuv]") {
    std::vector<uint8_t> buf(64 * 48 * 3 / 2, 0);
    ByteBufferLayout layout;
    layout.width = 64;
    layout.height = 48;
    layout.color_format = 0x7FA30C03; // a vendor tiled layout
    std::string why;
    CHECK_FALSE(yuv_image_in_buffer(buf.data(), buf.size(), layout, &why).has_value());
    CHECK_FALSE(why.empty()); // the reason reaches the log
    layout.color_format = 21;
    CHECK(yuv_image_in_buffer(buf.data(), buf.size(), layout).has_value());
    why.clear();
    CHECK_FALSE(yuv_image_in_buffer(buf.data(), buf.size() - 1, layout, &why).has_value());
    CHECK_FALSE(why.empty());
}

TEST_CASE("YUV buffer: a missing or impossible crop falls back to the video's own size",
          "[timelapse][player][yuv]") {
    // A 1280x720 video in a decoder buffer padded to 736 rows.
    std::vector<uint8_t> buf(1280 * 736 * 3 / 2, 0);
    ByteBufferLayout layout;
    layout.color_format = 19;
    layout.width = 1280;
    layout.height = 736;
    layout.picture_width = 1280;
    layout.picture_height = 720;

    auto image = yuv_image_in_buffer(buf.data(), buf.size(), layout);
    REQUIRE(image.has_value());
    CHECK(image->height == 720);

    // A crop the decoder could not report (all zero) or that leaves the buffer.
    layout.crop_left = layout.crop_top = layout.crop_right = layout.crop_bottom = 0;
    image = yuv_image_in_buffer(buf.data(), buf.size(), layout);
    REQUIRE(image.has_value());
    CHECK(image->width == 1280);
    CHECK(image->height == 720);
    layout.crop_right = 1919;
    layout.crop_bottom = 1079;
    image = yuv_image_in_buffer(buf.data(), buf.size(), layout);
    REQUIRE(image.has_value());
    CHECK(image->height == 720);

    // A crop that fits wins over the picture size.
    layout.crop_right = 639;
    layout.crop_bottom = 359;
    image = yuv_image_in_buffer(buf.data(), buf.size(), layout);
    REQUIRE(image.has_value());
    CHECK(image->width == 640);
    CHECK(image->height == 360);
}

TEST_CASE("YUV luma samples: the range spans the picture's darkest and brightest",
          "[timelapse][player][yuv]") {
    TestImage flat(64, 32, kRed601);
    const LumaRange flat_range = sample_luma(flat.image);
    CHECK(flat_range.min == kRed601[0]);
    CHECK(flat_range.max == kRed601[0]);
    TestImage picture(64, 32, kRed601);
    for (int r = 0; r < 16; ++r) {
        std::fill_n(picture.y.begin() + r * 64, 64, 235); // a bright top half
    }
    const LumaRange range = sample_luma(picture.image);
    CHECK(range.min == kRed601[0]);
    CHECK(range.max == 235);
}
