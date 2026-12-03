// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// Pictures for the user icon tests: a dark square on a light ground, in each format the
// icons folder takes, written with the encoders the app links.

#pragma once

#include "lodepng_encode.h"
#include "lvgl/lvgl.h"

#include <cstdint>
#include <cstdlib>
#include <fstream>
#include <string>
#include <vector>

#ifndef STBI_WRITE_NO_STDIO
#define STBI_WRITE_NO_STDIO
#endif
#include "stb_image_write.h"

namespace helix::test {

/// RGBA, @p w x @p h: the centered half-size square opaque black, the rest @p ground
/// (transparent black when @p alpha, else opaque white).
inline std::vector<uint8_t> square_rgba(uint32_t w, uint32_t h, bool alpha) {
    std::vector<uint8_t> px(static_cast<size_t>(w) * h * 4);
    for (uint32_t y = 0; y < h; ++y) {
        for (uint32_t x = 0; x < w; ++x) {
            const bool ink = x >= w / 4 && x < w - w / 4 && y >= h / 4 && y < h - h / 4;
            uint8_t* p = &px[(static_cast<size_t>(y) * w + x) * 4];
            const uint8_t ground = alpha ? 0 : 255;
            p[0] = p[1] = p[2] = ink ? 0 : ground;
            p[3] = ink || !alpha ? 255 : 0;
        }
    }
    return px;
}

inline void write_bytes(const std::string& path, const void* data, size_t size) {
    std::ofstream(path, std::ios::binary)
        .write(static_cast<const char*>(data), static_cast<std::streamsize>(size));
}

/// A PNG of square_rgba(); true when written.
inline bool write_square_png(const std::string& path, uint32_t w, uint32_t h, bool alpha = true) {
    const auto px = square_rgba(w, h, alpha);
    unsigned char* out = nullptr;
    size_t size = 0;
    if (lodepng_encode32(&out, &size, px.data(), w, h) != 0) {
        return false;
    }
    write_bytes(path, out, size);
    free(out);
    return true;
}

/// RGB of an opaque square_rgba().
inline std::vector<uint8_t> square_rgb(uint32_t w, uint32_t h) {
    const auto rgba = square_rgba(w, h, false);
    std::vector<uint8_t> rgb;
    rgb.reserve(static_cast<size_t>(w) * h * 3);
    for (size_t i = 0; i < rgba.size(); i += 4) {
        rgb.insert(rgb.end(), {rgba[i], rgba[i + 1], rgba[i + 2]});
    }
    return rgb;
}

/// stb's writers are built without stdio: they hand their bytes to a sink.
inline void append_bytes(void* context, void* data, int size) {
    auto* out = static_cast<std::string*>(context);
    out->append(static_cast<const char*>(data), static_cast<size_t>(size));
}

inline bool write_square_jpg(const std::string& path, uint32_t w, uint32_t h) {
    const auto rgb = square_rgb(w, h);
    std::string out;
    if (!stbi_write_jpg_to_func(append_bytes, &out, static_cast<int>(w), static_cast<int>(h), 3,
                                rgb.data(), 95)) {
        return false;
    }
    write_bytes(path, out.data(), out.size());
    return true;
}

inline bool write_square_bmp(const std::string& path, uint32_t w, uint32_t h) {
    const auto rgb = square_rgb(w, h);
    std::string out;
    if (!stbi_write_bmp_to_func(append_bytes, &out, static_cast<int>(w), static_cast<int>(h), 3,
                                rgb.data())) {
        return false;
    }
    write_bytes(path, out.data(), out.size());
    return true;
}

/// An LVGL bin file's header and pixel bytes.
struct BinImage {
    lv_image_header_t header{};
    std::vector<uint8_t> data;
};

inline BinImage read_bin(const std::string& path) {
    BinImage img;
    std::ifstream in(path, std::ios::binary);
    in.read(reinterpret_cast<char*>(&img.header), sizeof(img.header));
    img.data.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    return img;
}

} // namespace helix::test
