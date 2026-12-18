// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// Needs lib/libyuv: compiled into the Android app and the unit tests only
// (the Makefile leaves it out of the desktop and cross app builds).

#include "timelapse_yuv.h"

#include <algorithm>
#include <cstring>
#include <libyuv/convert.h>
#include <libyuv/convert_argb.h>
#include <libyuv/scale.h>
#include <string>
#include <utility>

namespace helix::timelapse {

YuvImage crop_yuv(const YuvImage& image, CropRect crop) {
    // An odd corner moves back to a chroma sample, and the far edges move with
    // it, so the crop keeps its size.
    const int want_left = std::clamp(crop.left, 0, image.width);
    const int want_top = std::clamp(crop.top, 0, image.height);
    const int left = want_left & ~1;
    const int top = want_top & ~1;
    const int right = std::clamp(crop.right - (want_left - left), left, image.width);
    const int bottom = std::clamp(crop.bottom - (want_top - top), top, image.height);

    YuvImage out = image;
    out.width = right - left;
    out.height = bottom - top;
    if (out.width <= 0 || out.height <= 0 || !image.y.data || !image.u.data || !image.v.data) {
        out.width = 0;
        out.height = 0;
        return out;
    }
    out.y.data = image.y.data + static_cast<ptrdiff_t>(top) * image.y.row_stride +
                 static_cast<ptrdiff_t>(left) * image.y.pixel_stride;
    out.u.data = image.u.data + static_cast<ptrdiff_t>(top / 2) * image.u.row_stride +
                 static_cast<ptrdiff_t>(left / 2) * image.u.pixel_stride;
    out.v.data = image.v.data + static_cast<ptrdiff_t>(top / 2) * image.v.row_stride +
                 static_cast<ptrdiff_t>(left / 2) * image.v.pixel_stride;
    return out;
}

namespace {

// MediaCodecInfo.CodecCapabilities color formats this reader understands.
constexpr int kColorYuv420Planar = 19;
constexpr int kColorYuv420PackedPlanar = 20;
constexpr int kColorYuv420SemiPlanar = 21;
constexpr int kColorYuv420PackedSemiPlanar = 39;

} // namespace

namespace {

std::optional<YuvImage> refuse(std::string* why, std::string reason) {
    if (why) {
        *why = std::move(reason);
    }
    return std::nullopt;
}

/// The planes a MediaImage2 (media/hardware/VideoAPI.h) places in a buffer of
/// @p size bytes: 8-bit YUV, Y then U then V, chroma halved both ways.
std::optional<YuvImage> planes_from_media_image(const uint8_t* data, size_t size,
                                                const std::vector<uint8_t>& blob) {
    constexpr size_t kHeader = 6;    // mType .. mBitDepthAllocated, uint32 each
    constexpr size_t kPlaneInfo = 5; // mOffset, mColInc, mRowInc, mHorizSub, mVertSub
    constexpr uint32_t kTypeYuv = 1;
    if (blob.size() < (kHeader + 3 * kPlaneInfo) * 4) {
        return std::nullopt;
    }
    auto word = [&](size_t i) {
        uint32_t w = 0;
        std::memcpy(&w, blob.data() + i * 4, 4);
        return w;
    };
    const auto width = static_cast<int>(word(2));
    const auto height = static_cast<int>(word(3));
    if (word(0) != kTypeYuv || word(1) < 3 || word(4) != 8 || width <= 0 || height <= 0) {
        return std::nullopt;
    }
    YuvImage image;
    image.width = width;
    image.height = height;
    YuvPlane* planes[3] = {&image.y, &image.u, &image.v};
    for (size_t p = 0; p < 3; ++p) {
        const size_t at = kHeader + p * kPlaneInfo;
        const uint32_t offset = word(at);
        const auto col = static_cast<int32_t>(word(at + 1));
        const auto row = static_cast<int32_t>(word(at + 2));
        const uint32_t sub = p == 0 ? 1 : 2;
        const int w = (width + static_cast<int>(sub) - 1) / static_cast<int>(sub);
        const int h = (height + static_cast<int>(sub) - 1) / static_cast<int>(sub);
        if (word(at + 3) != sub || word(at + 4) != sub || col < 1 || row < col * w ||
            static_cast<uint64_t>(offset) + static_cast<uint64_t>(row) * (h - 1) +
                    static_cast<uint64_t>(col) * (w - 1) >=
                size) {
            return std::nullopt;
        }
        *planes[p] = {data + offset, row, col};
    }
    return image;
}

} // namespace

std::optional<YuvImage> yuv_image_in_buffer(const uint8_t* data, size_t size,
                                            const ByteBufferLayout& layout, std::string* why) {
    const bool planar = layout.color_format == kColorYuv420Planar ||
                        layout.color_format == kColorYuv420PackedPlanar;
    const bool semi = layout.color_format == kColorYuv420SemiPlanar ||
                      layout.color_format == kColorYuv420PackedSemiPlanar;
    if (!data) {
        return refuse(why, "no buffer");
    }
    std::optional<YuvImage> described = planes_from_media_image(data, size, layout.image_data);
    if (!described && !planar && !semi) {
        return refuse(why, "unreadable color format " + std::to_string(layout.color_format));
    }
    if (!described && (layout.width <= 0 || layout.height <= 0)) {
        return refuse(why, "no buffer size in the output format");
    }
    YuvImage laid_out;
    if (described) {
        laid_out = *described;
    } else {
        const int stride = layout.stride > 0 ? layout.stride : layout.width;
        const int slice = layout.slice_height > 0 ? layout.slice_height : layout.height;
        if (stride < layout.width || slice < layout.height) {
            return refuse(why, "stride " + std::to_string(stride) + " or slice height " +
                                   std::to_string(slice) + " smaller than the buffer");
        }
        const size_t luma = static_cast<size_t>(stride) * static_cast<size_t>(slice);
        const int chroma_rows = (layout.height + 1) / 2;
        const int chroma_cols = (layout.width + 1) / 2;

        YuvImage& image = laid_out;
        image.width = layout.width;
        image.height = layout.height;
        image.y = {data, stride, 1};
        size_t needed = 0;
        if (planar) {
            const int c_stride = (stride + 1) / 2;
            const size_t c_plane =
                static_cast<size_t>(c_stride) * static_cast<size_t>((slice + 1) / 2);
            image.u = {data + luma, c_stride, 1};
            image.v = {data + luma + c_plane, c_stride, 1};
            needed =
                luma + c_plane + static_cast<size_t>(c_stride) * (chroma_rows - 1) + chroma_cols;
        } else {
            image.u = {data + luma, stride, 2};
            image.v = {data + luma + 1, stride, 2};
            needed = luma + static_cast<size_t>(stride) * (chroma_rows - 1) + 2 * chroma_cols;
        }
        if (needed > size) {
            return refuse(why, "buffer holds " + std::to_string(size) +
                                   " bytes, the layout needs " + std::to_string(needed));
        }
    }
    YuvImage image = laid_out;
    const bool crop_fits = layout.crop_left >= 0 && layout.crop_top >= 0 &&
                           layout.crop_right > layout.crop_left &&
                           layout.crop_bottom > layout.crop_top &&
                           layout.crop_right < image.width && layout.crop_bottom < image.height;
    CropRect crop{0, 0, image.width, image.height};
    if (crop_fits) {
        crop = {layout.crop_left, layout.crop_top, layout.crop_right + 1, layout.crop_bottom + 1};
    } else if (layout.picture_width > 0 && layout.picture_height > 0) {
        crop.right = std::min(image.width, layout.picture_width);
        crop.bottom = std::min(image.height, layout.picture_height);
    }
    image = crop_yuv(image, crop);
    if (image.width <= 0) {
        return refuse(why, "empty picture");
    }
    return image;
}

LumaRange sample_luma(const YuvImage& image) {
    constexpr int kGrid = 16;
    LumaRange range;
    if (!image.y.data || image.width <= 0 || image.height <= 0) {
        return range;
    }
    for (int gy = 0; gy < kGrid; ++gy) {
        const int row = (2 * gy + 1) * image.height / (2 * kGrid);
        for (int gx = 0; gx < kGrid; ++gx) {
            const int col = (2 * gx + 1) * image.width / (2 * kGrid);
            const int v = image.y.data[static_cast<ptrdiff_t>(row) * image.y.row_stride +
                                       static_cast<ptrdiff_t>(col) * image.y.pixel_stride];
            range.min = std::min(range.min, v);
            range.max = std::max(range.max, v);
        }
    }
    return range;
}

YuvMatrix yuv_matrix_for(int color_standard, int color_range, int height) {
    bool hd = height >= 720;
    if (color_standard == 1 || color_standard == 6) {
        // BT.2020 content has no matrix here; BT.709 is the nearer of the two.
        hd = true;
    } else if (color_standard == 2 || color_standard == 4) {
        hd = false;
    }
    const bool full = color_range == 1;
    if (hd) {
        return full ? YuvMatrix::Bt709Full : YuvMatrix::Bt709;
    }
    return full ? YuvMatrix::Bt601Full : YuvMatrix::Bt601;
}

namespace {

const libyuv::YuvConstants* constants_for(YuvMatrix matrix) {
    switch (matrix) {
    case YuvMatrix::Bt709:
        return &libyuv::kYuvH709Constants;
    case YuvMatrix::Bt601Full:
        return &libyuv::kYuvJPEGConstants;
    case YuvMatrix::Bt709Full:
        return &libyuv::kYuvF709Constants;
    case YuvMatrix::Bt601:
        break;
    }
    return &libyuv::kYuvI601Constants;
}

/// An I420 image in one buffer: Y, then U, then V, each tightly packed.
struct I420View {
    uint8_t* y;
    uint8_t* u;
    uint8_t* v;
    int y_stride;
    int uv_stride;
};

I420View i420_in(std::vector<uint8_t>& buf, int width, int height) {
    const int uv_w = (width + 1) / 2;
    const int uv_h = (height + 1) / 2;
    const size_t y_bytes = static_cast<size_t>(width) * static_cast<size_t>(height);
    const size_t uv_bytes = static_cast<size_t>(uv_w) * static_cast<size_t>(uv_h);
    buf.resize(y_bytes + 2 * uv_bytes);
    uint8_t* base = buf.data();
    return {base, base + y_bytes, base + y_bytes + uv_bytes, width, uv_w};
}

} // namespace

bool YuvConverter::convert(const YuvImage& image, FrameSize out, RawPixelFormat format,
                           YuvMatrix matrix, std::vector<uint8_t>& dst) {
    if (out.empty() || image.width <= 0 || image.height <= 0 || !image.y.data || !image.u.data ||
        !image.v.data || image.y.pixel_stride != 1 || image.u.pixel_stride < 1 ||
        image.u.pixel_stride > 2 || image.u.pixel_stride != image.v.pixel_stride) {
        return false;
    }

    // Planar chroma is read in place; interleaved chroma is split out first.
    const uint8_t* y = image.y.data;
    const uint8_t* u = image.u.data;
    const uint8_t* v = image.v.data;
    int y_stride = image.y.row_stride;
    int u_stride = image.u.row_stride;
    int v_stride = image.v.row_stride;
    if (image.u.pixel_stride != 1) {
        const I420View planar = i420_in(i420_, image.width, image.height);
        if (libyuv::Android420ToI420(y, y_stride, u, u_stride, v, v_stride, image.u.pixel_stride,
                                     planar.y, planar.y_stride, planar.u, planar.uv_stride,
                                     planar.v, planar.uv_stride, image.width, image.height) != 0) {
            return false;
        }
        y = planar.y;
        u = planar.u;
        v = planar.v;
        y_stride = planar.y_stride;
        u_stride = v_stride = planar.uv_stride;
    }

    if (image.width != out.width || image.height != out.height) {
        const I420View scaled = i420_in(scaled_, out.width, out.height);
        if (libyuv::I420Scale(y, y_stride, u, u_stride, v, v_stride, image.width, image.height,
                              scaled.y, scaled.y_stride, scaled.u, scaled.uv_stride, scaled.v,
                              scaled.uv_stride, out.width, out.height,
                              libyuv::kFilterBilinear) != 0) {
            return false;
        }
        y = scaled.y;
        u = scaled.u;
        v = scaled.v;
        y_stride = scaled.y_stride;
        u_stride = v_stride = scaled.uv_stride;
    }

    dst.resize(frame_bytes(out, format));
    const int dst_stride = out.width * bytes_per_pixel(format);
    const libyuv::YuvConstants* k = constants_for(matrix);
    int rc = -1;
    // libyuv names formats by their packed word, so its little-endian ARGB is
    // B,G,R,A in memory (XRGB8888), RGB24 is B,G,R (RGB888) and RGB565 is
    // rgb565le: each the byte order LVGL expects.
    switch (format) {
    case RawPixelFormat::Xrgb8888:
        rc = libyuv::I420ToARGBMatrix(y, y_stride, u, u_stride, v, v_stride, dst.data(), dst_stride,
                                      k, out.width, out.height);
        break;
    case RawPixelFormat::Rgb888:
        rc = libyuv::I420ToRGB24Matrix(y, y_stride, u, u_stride, v, v_stride, dst.data(),
                                       dst_stride, k, out.width, out.height);
        break;
    case RawPixelFormat::Rgb565:
        rc = libyuv::I420ToRGB565Matrix(y, y_stride, u, u_stride, v, v_stride, dst.data(),
                                        dst_stride, k, out.width, out.height);
        break;
    }
    return rc == 0;
}

} // namespace helix::timelapse
