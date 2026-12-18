// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// The boot splash as runs of palette colours, small enough for internal RAM, so the
// panel refill can draw it while the flash cache is off and the PSRAM framebuffer is
// out of reach. Free of ESP-IDF so the host suite tests it. C: the refill is C.
//
// A row is a sequence of runs, each one or three bytes:
//   0x00-0xF7  colour (byte >> 3), 0-30, for (byte & 7) + 1 pixels
//   0xF8-0xFF  then a length byte and a colour byte: ((byte & 7) << 8 | length) + 1 pixels
// The encoded block is one allocation: the header, then a row offset per row, then
// the runs.
//
// The refill runs from IRAM with the cache off, so boot_splash_rle_row must not be
// placed in flash: define BOOT_SPLASH_RLE_ROW_ATTR (lvgl_glue.c makes it IRAM_ATTR)
// before including this header.

#include <stddef.h>
#include <stdint.h>

#ifndef BOOT_SPLASH_RLE_ROW_ATTR
#define BOOT_SPLASH_RLE_ROW_ATTR
#endif

#define BOOT_SPLASH_RLE_MAX_COLORS 32
#define BOOT_SPLASH_RLE_SHORT_COLORS 31
#define BOOT_SPLASH_RLE_SHORT_MAX 8
#define BOOT_SPLASH_RLE_LONG_MAX 2048
// The most internal RAM the encoded splash may take. Freed once the first UI frame
// replaces it, before then it shares internal RAM with WiFi's start.
#define BOOT_SPLASH_RLE_MAX_BYTES (32 * 1024)

typedef struct {
    uint32_t width;
    uint32_t height;
    uint16_t palette[BOOT_SPLASH_RLE_MAX_COLORS];
    const uint32_t* row_offset; // height entries, into runs
    const uint8_t* runs;
} boot_splash_rle_t;

// Encodes (or, with block NULL, only measures) the frame's runs. Returns the bytes
// the runs take, or 0 when the frame has more colours than the palette holds.
static inline size_t boot_splash_rle_runs(const uint16_t* frame, uint32_t w, uint32_t h,
                                          uint16_t* palette, uint32_t* row_offset, uint8_t* runs) {
    uint16_t local[BOOT_SPLASH_RLE_MAX_COLORS];
    uint16_t* pal = palette ? palette : local;
    uint32_t colors = 0;
    size_t n = 0;
    for (uint32_t y = 0; y < h; y++) {
        if (row_offset)
            row_offset[y] = (uint32_t)n;
        const uint16_t* row = frame + (size_t)y * w;
        uint32_t x = 0;
        while (x < w) {
            const uint16_t c = row[x];
            uint32_t len = 1;
            while (x + len < w && row[x + len] == c && len < BOOT_SPLASH_RLE_LONG_MAX)
                len++;
            uint32_t idx = 0;
            while (idx < colors && pal[idx] != c)
                idx++;
            if (idx == colors) {
                if (colors == BOOT_SPLASH_RLE_MAX_COLORS)
                    return 0;
                pal[colors++] = c;
            }
            if (idx < BOOT_SPLASH_RLE_SHORT_COLORS && len <= BOOT_SPLASH_RLE_SHORT_MAX) {
                if (runs)
                    runs[n] = (uint8_t)(idx << 3 | (len - 1));
                n += 1;
            } else {
                if (runs) {
                    runs[n] = (uint8_t)(0xF8 | ((len - 1) >> 8));
                    runs[n + 1] = (uint8_t)((len - 1) & 0xFF);
                    runs[n + 2] = (uint8_t)idx;
                }
                n += 3;
            }
            x += len;
        }
    }
    return n;
}

// The bytes one block takes for this frame, or 0 when it cannot be encoded.
static inline size_t boot_splash_rle_size(const uint16_t* frame, uint32_t w, uint32_t h) {
    if (w == 0 || h == 0)
        return 0;
    const size_t runs = boot_splash_rle_runs(frame, w, h, NULL, NULL, NULL);
    if (runs == 0)
        return 0;
    return sizeof(boot_splash_rle_t) + (size_t)h * sizeof(uint32_t) + runs;
}

// Encodes the frame into @p block of @p block_bytes (boot_splash_rle_size). NULL when
// it does not fit or cannot be encoded.
static inline const boot_splash_rle_t* boot_splash_rle_encode(const uint16_t* frame, uint32_t w,
                                                              uint32_t h, void* block,
                                                              size_t block_bytes) {
    const size_t need = boot_splash_rle_size(frame, w, h);
    if (!block || need == 0 || block_bytes < need)
        return NULL;
    boot_splash_rle_t* rle = (boot_splash_rle_t*)block;
    uint32_t* row_offset = (uint32_t*)(rle + 1);
    uint8_t* runs = (uint8_t*)(row_offset + h);
    for (uint32_t i = 0; i < BOOT_SPLASH_RLE_MAX_COLORS; i++)
        rle->palette[i] = 0;
    boot_splash_rle_runs(frame, w, h, rle->palette, row_offset, runs);
    rle->width = w;
    rle->height = h;
    rle->row_offset = row_offset;
    rle->runs = runs;
    return rle;
}

// Draws row @p y (below height) into @p out, width pixels. Trusts the block: the
// encoder never writes a run past the row's end or a colour past the palette.
static inline BOOT_SPLASH_RLE_ROW_ATTR void boot_splash_rle_row(const boot_splash_rle_t* rle,
                                                                uint32_t y, uint16_t* out) {
    const uint8_t* p = rle->runs + rle->row_offset[y];
    uint32_t x = 0;
    while (x < rle->width) {
        const uint32_t b = *p++;
        uint32_t len;
        uint32_t idx;
        if (b < 0xF8) {
            idx = b >> 3;
            len = (b & 7) + 1;
        } else {
            len = (((b & 7) << 8) | p[0]) + 1;
            idx = p[1];
            p += 2;
        }
        const uint16_t c = rle->palette[idx];
        for (uint32_t i = 0; i < len; i++)
            out[x + i] = c;
        x += len;
    }
}
