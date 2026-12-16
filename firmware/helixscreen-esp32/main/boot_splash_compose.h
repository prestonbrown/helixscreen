// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Lays the boot splash into an RGB565 frame, free of ESP-IDF so the host suite tests
// it: the background colour everywhere, the image centred on top and clipped to the
// frame. The image is RGB888 rows (3 bytes a pixel, no padding); a 0x0 image leaves
// the plain background.

#include <stddef.h>
#include <stdint.h>

static inline uint16_t boot_splash_rgb565(const uint8_t* rgb) {
    return (uint16_t)(((rgb[0] >> 3) << 11) | ((rgb[1] >> 2) << 5) | (rgb[2] >> 3));
}

static inline void boot_splash_compose(uint16_t* frame, uint32_t frame_w, uint32_t frame_h,
                                       uint16_t background, const uint8_t* rgb, uint32_t img_w,
                                       uint32_t img_h) {
    for (size_t i = 0; i < (size_t)frame_w * frame_h; i++) {
        frame[i] = background;
    }
    // A side larger than the frame shows its middle.
    const uint32_t src_x = img_w > frame_w ? (img_w - frame_w) / 2 : 0;
    const uint32_t src_y = img_h > frame_h ? (img_h - frame_h) / 2 : 0;
    const uint32_t dst_x = img_w < frame_w ? (frame_w - img_w) / 2 : 0;
    const uint32_t dst_y = img_h < frame_h ? (frame_h - img_h) / 2 : 0;
    const uint32_t w = img_w < frame_w ? img_w : frame_w;
    const uint32_t h = img_h < frame_h ? img_h : frame_h;
    for (uint32_t y = 0; y < h; y++) {
        const uint8_t* src = rgb + ((size_t)(src_y + y) * img_w + src_x) * 3;
        uint16_t* dst = frame + (size_t)(dst_y + y) * frame_w + dst_x;
        for (uint32_t x = 0; x < w; x++, src += 3) {
            dst[x] = boot_splash_rgb565(src);
        }
    }
}
