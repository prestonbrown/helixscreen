// SPDX-License-Identifier: GPL-3.0-or-later
#include "recovery_display.h"

#include "board_display.h"
#include "esp_attr.h"
#include "esp_lcd_panel_rgb.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "ktouch.h"
#include "recovery_font.h"

#include <string.h>

#define W BOARD_LCD_H_RES
#define H BOARD_LCD_V_RES
#define ROW_BYTES (W / 8)
#define LINE_BYTES (W * 2)

// Internal RAM (no EXT_RAM_BSS_ATTR): the bounce interrupt reads both while the cache is off,
// so it may call nothing in flash either (no memset, no 64-bit arithmetic helpers).
static uint8_t s_canvas[H][ROW_BYTES];
static uint16_t s_ink[H];

// Four pixels of one ink: a nibble of the canvas, bit 3 the leftmost pixel, as two 32-bit stores
// (the lower half of each word is the earlier pixel). Inlined into the refill, which runs with
// the cache off and so may call nothing in flash.
static inline __attribute__((always_inline)) void expand(uint32_t* out, uint8_t nibble,
                                                         uint16_t ink) {
    const uint32_t a = (nibble & 8) ? ink : 0, b = (nibble & 4) ? ink : 0;
    const uint32_t c = (nibble & 2) ? ink : 0, d = (nibble & 1) ? ink : 0;
    out[0] = a | (b << 16);
    out[1] = c | (d << 16);
}

// GCC may turn a zero-fill loop into a memset call, which lives in flash; the attribute keeps
// every loop here inline. CI disassembles this function and fails on any call.
static IRAM_ATTR __attribute__((optimize("no-tree-loop-distribute-patterns"))) bool
on_bounce_empty(esp_lcd_panel_handle_t panel, void* bounce_buf, int pos_px, int len_bytes,
                void* user_ctx) {
    (void)panel;
    (void)user_ctx;
    const int y0 = pos_px / W;
    const int lines = len_bytes / LINE_BYTES;
    for (int l = 0; l < lines; l++) {
        const int y = y0 + l;
        uint32_t* out = (uint32_t*)((uint8_t*)bounce_buf + (size_t)l * LINE_BYTES);
        if (y >= H) {
            for (int i = 0; i < LINE_BYTES / 4; i++)
                out[i] = 0;
            continue;
        }
        const uint8_t* row = s_canvas[y];
        const uint16_t ink = s_ink[y];
        for (int i = 0; i < ROW_BYTES; i++) {
            expand(out + 4 * i, row[i] >> 4, ink);
            expand(out + 4 * i + 2, row[i] & 0xf, ink);
        }
    }
    return false;
}

void recovery_display_init(void) {
    memset(s_canvas, 0, sizeof(s_canvas));
    for (int y = 0; y < H; y++)
        s_ink[y] = RECOVERY_INK_WHITE;
    esp_lcd_panel_handle_t panel = board_display_init();
    const esp_lcd_rgb_panel_event_callbacks_t cbs = {.on_bounce_empty = on_bounce_empty};
    esp_lcd_rgb_panel_register_event_callbacks(panel, &cbs, NULL);
    board_display_backlight(RECOVERY_BACKLIGHT_PERCENT);
}

void recovery_display_backlight(uint8_t percent) {
    board_display_backlight(percent);
}

// The panel refills from the canvas on every frame; one frame period after a draw, the
// canvas is what it shows.
void recovery_display_reveal(void) {
    vTaskDelay(pdMS_TO_TICKS(50));
    board_display_reveal();
}

void recovery_display_clear_rows(int y, int h) {
    for (int r = y; r < y + h && r < H; r++) {
        if (r >= 0)
            memset(s_canvas[r], 0, ROW_BYTES);
    }
}

static void set_px(int x, int y) {
    if (x >= 0 && x < W && y >= 0 && y < H)
        s_canvas[y][x >> 3] |= (uint8_t)(0x80 >> (x & 7));
}

int recovery_display_text(int y, int scale, uint16_t ink, const char* text) {
    if (scale < 1)
        scale = 1;
    const int cell_w = RECOVERY_FONT_W * scale, cell_h = RECOVERY_FONT_H * scale;
    int n = (int)strlen(text);
    if (n * cell_w > W)
        n = W / cell_w;
    recovery_display_clear_rows(y, cell_h);
    for (int r = y; r < y + cell_h && r < H; r++) {
        if (r >= 0)
            s_ink[r] = ink;
    }
    int x = (W - n * cell_w) / 2;
    for (int i = 0; i < n; i++, x += cell_w) {
        unsigned char c = (unsigned char)text[i];
        if (c < RECOVERY_FONT_FIRST || c > RECOVERY_FONT_LAST)
            c = '?';
        const uint8_t* glyph = kRecoveryFont[c - RECOVERY_FONT_FIRST];
        for (int gy = 0; gy < RECOVERY_FONT_H; gy++) {
            for (int gx = 0; gx < RECOVERY_FONT_W; gx++) {
                if (!(glyph[gy] & (0x80 >> gx)))
                    continue;
                for (int sy = 0; sy < scale; sy++)
                    for (int sx = 0; sx < scale; sx++)
                        set_px(x + gx * scale + sx, y + gy * scale + sy);
            }
        }
    }
    return cell_h;
}

void recovery_display_bar(int y, int h, int percent, uint16_t ink) {
    const int x0 = W / 8, x1 = W - W / 8;
    if (percent < 0)
        percent = 0;
    if (percent > 100)
        percent = 100;
    const int fill = x0 + (x1 - x0) * percent / 100;
    recovery_display_clear_rows(y, h);
    for (int r = y; r < y + h && r < H; r++) {
        s_ink[r] = ink;
        const bool edge = r == y || r == y + h - 1;
        for (int x = x0; x <= x1; x++) {
            if (edge || x == x0 || x == x1 || x < fill)
                set_px(x, r);
        }
    }
}
