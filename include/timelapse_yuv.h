// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// Turning a hardware decoder's YUV 4:2:0 image into the player's packed raw
// frames. The plane, stride and crop rules are plain arithmetic; the
// conversion itself is libyuv's, which only the builds whose backend hands
// over YUV images (Android) and the unit tests compile.

#include "timelapse_playback.h"

#include <cstdint>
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
/// pixels, so left and top round down to even. Width 0 for an empty crop.
[[nodiscard]] YuvImage crop_yuv(const YuvImage& image, CropRect crop);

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
