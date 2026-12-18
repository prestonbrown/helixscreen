// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// Slicer-style thumbnails for G-code HelixScreen writes itself.
//
// A generated test print knows its part exactly, as a handful of boxes, so its
// thumbnail is drawn from that shape rather than from the toolpath: a shaded
// isometric view in the filament's color on a transparent background, the way
// OrcaSlicer draws one. The generators describe their part with
// state/part_shape.h; rendering and PNG encoding live here, which the ESP32
// firmware leaves out.

#include "state/part_shape.h"

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace helix::thumbs {

using shape::Box;

/// The color a part draws in when the filament's is unknown.
inline constexpr uint32_t kDefaultPartColor = 0x4CAF50;

/// The sizes OrcaSlicer writes for a Klipper printer: a small one for printer
/// screens and the large one the file list and status card show.
inline constexpr int kThumbnailSizes[] = {48, 300};

/// RGBA8888 rows, top-down, straight alpha.
struct Image {
    int width = 0;
    int height = 0;
    std::vector<uint8_t> rgba;
};

/// The boxes from the front-right, above, scaled to fill a @p size square
/// with a small margin: the top faces lit, the two visible sides shaded, edges
/// anti-aliased, the background transparent. Empty boxes or size draw nothing.
Image render(const std::vector<Box>& boxes, uint32_t rgb, int size);

/// render() encoded as PNG; empty when encoding fails.
std::vector<uint8_t> render_png(const std::vector<Box>& boxes, uint32_t rgb, int size);

/// The "; thumbnail begin WxH LEN" ... "; thumbnail end" comment blocks for
/// every kThumbnailSizes entry, smallest first. Empty when nothing renders.
std::string thumbnail_blocks(const std::vector<Box>& boxes, uint32_t rgb);

/// @p gcode with @p blocks placed after its leading comment lines, where
/// slicers keep them and where thumbnail readers stop looking once motion
/// starts.
std::string insert_after_header(const std::string& gcode, const std::string& blocks);

/// @p gcode carrying thumbnails of @p boxes in @p rgb, or the default color
/// when the filament's is unknown.
std::string with_thumbnails(const std::string& gcode, const std::vector<Box>& boxes,
                            std::optional<uint32_t> rgb);

/// with_thumbnails() on a worker of the fast HTTP pool, so the render stays
/// off the UI thread; @p done receives the file on that worker. Runs inline
/// when the pool is not running. Main thread only.
void with_thumbnails_async(std::string gcode, std::vector<Box> boxes, std::optional<uint32_t> rgb,
                           std::function<void(std::string)> done);

} // namespace helix::thumbs
