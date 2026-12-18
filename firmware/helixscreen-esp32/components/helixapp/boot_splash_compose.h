// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Lays the boot splash into an RGB565 frame, free of ESP-IDF so the host suite tests
// it: the background colour everywhere, the image centred on top and clipped to the
// frame. The image is RGB565 rows with no padding; a 0x0 image leaves the plain
// background.

#include <stddef.h>
#include <stdint.h>

static inline void boot_splash_compose(uint16_t* frame, uint32_t frame_w, uint32_t frame_h,
                                       uint16_t background, const uint16_t* img, uint32_t img_w,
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
        const uint16_t* src = img + (size_t)(src_y + y) * img_w + src_x;
        uint16_t* dst = frame + (size_t)(dst_y + y) * frame_w + dst_x;
        for (uint32_t x = 0; x < w; x++) {
            dst[x] = src[x];
        }
    }
}
