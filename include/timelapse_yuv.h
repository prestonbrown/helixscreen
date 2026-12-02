// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// Turning a hardware decoder's YUV 4:2:0 image into the player's packed raw
// frames. The plane, stride and crop rules are plain arithmetic; the
// conversion itself is libyuv's, which only the builds whose backend hands
// over YUV images (Android) and the unit tests compile.

#include "timelapse_playback.h"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace helix::timelapse {

/// One plane of a YUV image as a decoder hands it over.
struct YuvPlane {
    const uint8_t* data = nullptr;
    int row_stride = 0;   ///< bytes from one row to the next
    int pixel_stride = 1; ///< bytes from one sample to the next: 1 planar, 2 interleaved
};

/// A 4:2:0 image: full-size luma, half-size chroma in each direction.
struct YuvImage {
    YuvPlane y;
    YuvPlane u;
    YuvPlane v;
    int width = 0;
    int height = 0;
};

/// The part of a decoded buffer that is picture; right and bottom exclusive.
struct CropRect {
    int left = 0;
    int top = 0;
    int right = 0;
    int bottom = 0;
};

/// @p image narrowed to @p crop, clamped inside it. Chroma is shared by 2x2
/// pixels, so an odd left or top moves back one pixel and its right or bottom
/// edge moves with it. Width 0 for an empty crop.
[[nodiscard]] YuvImage crop_yuv(const YuvImage& image, CropRect crop);

/// How a decoder's output ByteBuffer is laid out, from its output MediaFormat.
struct ByteBufferLayout {
    int color_format = 0; ///< MediaCodecInfo.CodecCapabilities COLOR_Format*
    int width = 0;
    int height = 0;
    int stride = 0;       ///< bytes per luma row; 0 or less means width
    int slice_height = 0; ///< luma rows before the chroma starts; 0 or less means height
    /// The picture inside the buffer, as MediaFormat's crop-* keys give it:
    /// right and bottom INCLUSIVE. All -1 when the format has no crop.
    int crop_left = -1;
    int crop_top = -1;
    int crop_right = -1;
    int crop_bottom = -1;
    /// The video's own size (its track format), the picture when the crop
    /// is missing or does not fit the buffer: decoders pad the buffer to
    /// their block size. 0 when unknown.
    int picture_width = 0;
    int picture_height = 0;
    /// The output format's "image-data" (a MediaImage2), empty when it has
    /// none. Where it describes 8-bit 4:2:0 YUV it says where each plane is,
    /// whatever the color format: Codec2's flexible output and vendor NV12.
    std::vector<uint8_t> image_data;
};

/// The cropped YUV image in a decoder's output buffer @p data of @p size bytes.
/// Reads the planes a MediaImage2 in image_data places, else the planar
/// (COLOR_FormatYUV420Planar, PackedPlanar) and NV12 (SemiPlanar,
/// PackedSemiPlanar) layouts; nullopt for any other format,
/// vendor ones included, or a buffer too small for the layout it claims, with
/// the reason in @p why when given. A crop that does not lie inside the
/// buffer is ignored in favor of the picture size.
[[nodiscard]] std::optional<YuvImage> yuv_image_in_buffer(const uint8_t* data, size_t size,
                                                          const ByteBufferLayout& layout,
                                                          std::string* why = nullptr);

/// The darkest and brightest of a grid of luma samples across @p image.
struct LumaRange {
    int min = 255;
    int max = 0;
};
[[nodiscard]] LumaRange sample_luma(const YuvImage& image);

/// The YUV to RGB equation a video uses.
enum class YuvMatrix {
    Bt601,     ///< standard definition, limited range
    Bt709,     ///< high definition, limited range
    Bt601Full, ///< JPEG: BT.601, full range
    Bt709Full, ///< BT.709, full range
};

/// The matrix for a video whose decoder reports Android's MediaFormat
/// @p color_standard (1 BT.709, 2 and 4 BT.601, 6 BT.2020; 0 unknown) and
/// @p color_range (1 full, 2 limited; 0 unknown). An unknown standard is
/// guessed from @p height as players do: BT.709 from 720 lines up.
[[nodiscard]] YuvMatrix yuv_matrix_for(int color_standard, int color_range, int height);

/**
 * @brief Converts YUV 4:2:0 images to packed frames, scaling to the output size
 *
 * Planar (I420) and interleaved (NV12, NV21) chroma are both read; whatever
 * the layout, the result is the same packed frame RawPixelFormat names. Keeps
 * its scratch buffers between frames.
 */
class YuvConverter {
  public:
    /// Convert @p image to @p out in @p format into @p dst (resized to
    /// frame_bytes()). False for an image it cannot read (empty, odd chroma
    /// layout) or an empty @p out.
    bool convert(const YuvImage& image, FrameSize out, RawPixelFormat format, YuvMatrix matrix,
                 std::vector<uint8_t>& dst);

  private:
    std::vector<uint8_t> i420_;   ///< interleaved chroma split out, source size
    std::vector<uint8_t> scaled_; ///< I420 at the output size
};

} // namespace helix::timelapse
