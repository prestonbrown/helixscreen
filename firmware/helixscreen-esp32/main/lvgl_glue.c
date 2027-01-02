// SPDX-License-Identifier: GPL-3.0-or-later
#include "lvgl_glue.h"

#include "app_boot.h"
#include "board_display.h"
#include "boot_present_gate.h"
#include "boot_splash_esp.h"
#include "esp32s3/rom/cache.h"
#include "esp_attr.h"
#include "esp_cache.h"
#include "esp_heap_caps.h"
#include "esp_ipc.h"
#include "esp_lcd_panel_rgb.h"
#include "esp_log.h"
#include "esp_private/cache_utils.h"
#include "esp_private/gdma.h"
#include "esp_private/periph_ctrl.h"
#include "esp_pthread.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "hal/dma_types.h"
#include "hal/lcd_ll.h"
#include "ktouch.h"
#include "lvgl.h"
#include "ota_health.h"
#include "ota_update_esp.h"
#include "serial_snapshot.h"
#include "soc/extmem_reg.h"
#include "soc/lcd_cam_struct.h"
#include "src/xml/lv_xml.h"
#include "touch_input.h"

// The refill draws the splash with the cache off: its row decoder goes in IRAM.
#define BOOT_SPLASH_RLE_ROW_ATTR IRAM_ATTR
#include "boot_splash_rle.h"

#include <pthread.h>
#include <stdint.h>
#include <string.h>

static const char* TAG = "lvgl_glue";
static esp_lcd_panel_handle_t s_panel;
static void (*s_ui_build)(void);
static void (*s_ui_tick)(void);

// ---------------------------------------------------------------------------
// Shadow framebuffer + presenter.
//
// The RGB bounce ISR scans the panel framebuffer out continuously: 32.3 frames a
// second, ~17.7 lines/ms. A write into the FB that the scan-out overtakes shows as a
// tear, so the FB has exactly ONE writer, and it stays behind the scan-out:
//
//   - LVGL renders into its INTERNAL partial draw buffer and flush_cb stages each
//     chunk into a full-size PSRAM SHADOW buffer. LVGL never waits for the panel,
//     only for a blit that is still reading the shadow.
//   - A dedicated high-priority PRESENTER task wakes when a refresh cycle is
//     complete and blits the shadow's dirty band into the FB, top to bottom, each
//     row after the scan-out has read it in this frame and before it does in the
//     next (see "Beam-trailing blit"). A blit too late for that waits for a vsync.
//   - Frames present ATOMICALLY: the panel shows the old band whole, then the new.
//   - The blit is a GDMA copy. A CPU copy between two PSRAM buffers thrashes the
//     shared cache and runs slower than the scan.
//
// One scan-out FB (double-FB + bounce desyncs scan-out — see board_display.c
// DO-NOT-RETRY). Shadow is 768KB PSRAM, and s_shadow_lock gives it one owner at
// a time: flush_cb holds it from the first chunk of a refresh cycle to the last,
// the presenter from before any vsync wait to the end of its blit. Without it a
// blit can copy a band that is half the previous cycle and half the next, which
// shows as a torn widget on every animation and page change.
#define FB_BPP ((size_t)sizeof(lv_color16_t))
#define FB_STRIDE ((size_t)BOARD_LCD_H_RES * FB_BPP)
#define SHADOW_BYTES ((size_t)BOARD_LCD_V_RES * FB_STRIDE)

// Rows per step of a blit: half the 20-line RGB bounce buffer (board_display.c).
#define UI_BAND_LINES 10
#define UI_BAND_BYTES ((size_t)UI_BAND_LINES * FB_STRIDE)

static uint8_t* s_shadow; // full-frame PSRAM shadow (LVGL chunks land here)
// The blit's GDMA pair; s_dma = false when there was none to have, and the CPU copies.
static gdma_channel_handle_t s_dma_tx;
static gdma_channel_handle_t s_dma_rx;
static bool s_dma;
static uint8_t* s_fb;
static SemaphoreHandle_t s_dma_done;
static SemaphoreHandle_t s_shadow_lock;
static TaskHandle_t s_ui_task;
static bool s_writer_holds;

// Waits bounded so a wedged side can never freeze the other; a timeout proceeds
// unlocked and is counted as a tear.
#define SHADOW_LOCK_WAIT_MS 250
static volatile uint32_t s_writer_waits;
static volatile uint32_t s_writer_wait_ms;
static volatile uint32_t s_tears;
static volatile uint32_t s_presents;
static bool s_redraw_screen;        // rows were not where the list needs them. UI thread only.
static bool s_presented_once;       // the first UI frame has replaced the splash. Presenter only.
static volatile bool s_net_started; // WiFi's start has returned (boot_present_gate.h)

// vsync semaphore: given by the on_vsync ISR every frame, taken by the presenter
// to align each blit to a fresh frame top.
static SemaphoreHandle_t s_vsync_sem;

// Restart handshake: the shutdown handler sets s_stopping, the presenter gives
// s_present_parked from between blits and suspends itself, and only then is the
// panel stopped.
static volatile bool s_stopping;
static SemaphoreHandle_t s_present_parked;
#define PRESENT_PARK_WAIT_MS 500
// Two frame periods, rounded up to whole milliseconds.
#define PANEL_DRAIN_MS ((int)((2 * FRAME_LINES * LINE_US_X100 + 99999) / 100000))

// Presenter handoff: the completed-cycle dirty Y-union, published by flush_cb on
// flush_is_last and consumed by the presenter. Guarded by a portMUX critical
// section (a few int assignments — never blocks). Full width; band = [y1, y2].
static portMUX_TYPE s_present_mux = portMUX_INITIALIZER_UNLOCKED;
static bool s_frame_pending;
static int32_t s_pub_y1;
static int32_t s_pub_y2;

// Dirty Y-union accumulated across the current (in-progress) refresh cycle.
static bool s_cur_valid;
static int32_t s_cur_y1;
static int32_t s_cur_y2;

// Scan-out underrun tripwire. In bounce mode on_bounce_empty streams the PSRAM FB
// through the bounce ring via an EOF-ISR memcpy with a hard per-buffer
// deadline; when PSRAM bus contention makes that copy miss, the DMA re-sends
// stale lines (the one-frame downward-ghost glitch RESTART_IN_VSYNC then
// recovers). Public-API detector: on_frame_buf_complete fires once per frame
// ONLY when bounce_pos wraps the full FB — a frame whose EOFs coalesced never
// wraps, so (vsyncs - frame_completes) counts hard-underrun frames. Refills
// late by less than a full buffer period glitch identically but keep the wrap
// count, so this UNDERCOUNTS mild contention — a nonzero reading is proof, a
// zero is not exoneration (measured 741 late refills vs 34 counted here in one
// 10-line-bounce boot).
static volatile uint32_t s_vsync_n;
static volatile int64_t s_vsync_isr_us;
static volatile uint32_t s_frame_complete_n;

static IRAM_ATTR bool flush_on_vsync(esp_lcd_panel_handle_t panel,
                                     const esp_lcd_rgb_panel_event_data_t* edata, void* user_ctx) {
    (void)panel;
    (void)edata;
    (void)user_ctx;
    s_vsync_n++;
    s_vsync_isr_us = esp_timer_get_time();
    BaseType_t high_task_woken = pdFALSE;
    if (s_vsync_sem) {
        xSemaphoreGiveFromISR(s_vsync_sem, &high_task_woken);
    }
    return high_task_woken == pdTRUE;
}

static IRAM_ATTR bool on_frame_buf_complete(esp_lcd_panel_handle_t panel,
                                            const esp_lcd_rgb_panel_event_data_t* edata,
                                            void* user_ctx) {
    (void)panel;
    (void)edata;
    (void)user_ctx;
    s_frame_complete_n++;
    return false;
}

// ---------------------------------------------------------------------------
// Panel refill and the update screen.
//
// The driver keeps no framebuffer (board_display.c): on_bounce_empty below
// refills each 20-line bounce buffer, normally by copying the PSRAM FB exactly
// as the driver would. While flash is erased or written the cache is off and
// PSRAM unreachable; the ISR still runs (LCD_RGB_ISR_IRAM_SAFE) but cannot read
// the FB, so it leaves the buffer as it was and the panel repeats those lines.
// During an update that is every few milliseconds for a minute or more, so the
// screen flickers throughout. A flash operation started on the other core holds
// this one in its IPC task with the cache still on, then turns the cache off a
// moment later: a refill that began in between would be reading PSRAM when it
// goes. So a refill that interrupted this core's IPC task skips the copy too.
// A refill that interrupts this core's own flash operation while it suspends or
// resumes the cache can find the cache's ENABLE bit set with this core's bus to
// it still shut, so it also checks the bus (fb_readable).
//
// While an update screen is up (lvgl_glue_set_update_screen), the refill reads
// only internal RAM instead: a 2-bit grey band across the middle of the screen,
// where the update screens centre their text, and black everywhere else. That
// needs no cache, so the panel holds steady through every flash write. The
// presenter converts the band from the shadow after each frame into the buffer
// the panel is not showing, and the refill switches to it at the next frame
// top. The two band buffers (2 x 16KB internal) exist only while an update
// screen is up, and only when internal RAM keeps a floor beside them for WiFi;
// otherwise the update shows on the normal path, flickering.
#define QUIET_BAND_LINES 80
#define QUIET_BAND_Y0 ((BOARD_LCD_V_RES - QUIET_BAND_LINES) / 2)
#define QUIET_ROW_BYTES (BOARD_LCD_H_RES / 4)
#define QUIET_BAND_BYTES ((size_t)QUIET_BAND_LINES * QUIET_ROW_BYTES)
#define FB_PX ((int)BOARD_LCD_H_RES * BOARD_LCD_V_RES)
// Internal RAM left free beside the band: WiFi and the download need it.
#define QUIET_INTERNAL_FLOOR (48 * 1024)

// FreeRTOS's running task per core (tasks.c); internal RAM, so readable with the
// cache off, where xTaskGetCurrentTaskHandleForCore (in flash) is not.
extern void* volatile pxCurrentTCBs[];
// Each core's IPC task, the one a flash operation on the other core holds.
static void* s_ipc_task[portNUM_PROCESSORS];

static void record_ipc_task(void* arg) {
    *(void**)arg = xTaskGetCurrentTaskHandle();
}

// The boot splash, run-length encoded in internal RAM (boot_splash_rle.h). While it is
// set the refill draws every line from it and never reads the FB, so neither a flash
// operation with the cache off nor a write into the FB shows on the panel. The first
// present fills the whole FB, then asks for the switch (s_splash_leave); the refill
// drops the splash at the next frame top, so the panel goes from a whole splash frame
// to a whole UI frame. NULL when the splash did not fit: the refill reads the splash
// the FB holds.
static const boot_splash_rle_t* volatile s_splash;
static volatile bool s_splash_leave;
static void* s_splash_block;          // s_splash's allocation, freed once the refill let go
static uint32_t s_splash_leave_wraps; // s_frame_complete_n when the switch was asked for

static uint8_t* s_quiet_bufs[2];
static volatile bool s_quiet;                 // an update screen is up
static const uint8_t* volatile s_quiet_shown; // band the refill reads; NULL = the FB
static const uint8_t* volatile s_quiet_next;  // converted band, taken at the next frame top
// The four grey levels of a 2-bit band pixel as RGB565 (0, 85, 170, 255 per channel). In
// internal RAM: the refill reads it with the cache off.
static DRAM_ATTR const uint16_t kQuietGrey[4] = {0x0000, 0x52AA, 0xAD55, 0xFFFF};

// Whether this core can read the PSRAM FB through the data cache right now: the
// cache enabled and this core's bus to it open. spi_flash_cache_enabled() reads
// only the ENABLE bits, and a resume sets ENABLE before it opens the bus; a read
// in between returns 0xBAD00BAD and raises a cache-error panic.
static IRAM_ATTR bool fb_readable(int core) {
    const uint32_t shut = core ? EXTMEM_DCACHE_SHUT_CORE1_BUS : EXTMEM_DCACHE_SHUT_CORE0_BUS;
    return spi_flash_cache_enabled() && !(REG_READ(EXTMEM_DCACHE_CTRL1_REG) & shut);
}

static IRAM_ATTR bool on_bounce_empty(esp_lcd_panel_handle_t panel, void* bounce_buf, int pos_px,
                                      int len_bytes, void* user_ctx) {
    (void)panel;
    (void)user_ctx;
    if (pos_px == 0 && s_splash_leave)
        s_splash = NULL;
    const boot_splash_rle_t* splash = s_splash;
    if (splash) {
        const int y0 = pos_px / BOARD_LCD_H_RES;
        const int lines = len_bytes / (int)FB_STRIDE;
        for (int l = 0; l < lines; l++)
            boot_splash_rle_row(splash, (uint32_t)(y0 + l),
                                (uint16_t*)((uint8_t*)bounce_buf + (size_t)l * FB_STRIDE));
        return false;
    }
    if (pos_px == 0) {
        if (!s_quiet) {
            s_quiet_shown = NULL;
        } else if (s_quiet_next) {
            s_quiet_shown = s_quiet_next;
            s_quiet_next = NULL;
        }
    }
    const uint8_t* band = s_quiet_shown;
    if (band) {
        const int y0 = pos_px / BOARD_LCD_H_RES;
        const int lines = len_bytes / (int)FB_STRIDE;
        for (int l = 0; l < lines; l++) {
            // Two 32-bit stores per band byte (four pixels, lowest bits leftmost): no 64-bit
            // arithmetic, whose libgcc helpers live in flash.
            uint32_t* out = (uint32_t*)((uint8_t*)bounce_buf + (size_t)l * FB_STRIDE);
            const int row = y0 + l - QUIET_BAND_Y0;
            if (row < 0 || row >= QUIET_BAND_LINES) {
                for (int i = 0; i < 2 * QUIET_ROW_BYTES; i++)
                    out[i] = 0;
                continue;
            }
            const uint8_t* in = band + (size_t)row * QUIET_ROW_BYTES;
            for (int i = 0; i < QUIET_ROW_BYTES; i++) {
                const uint32_t b = in[i];
                out[2 * i] = kQuietGrey[b & 3] | ((uint32_t)kQuietGrey[(b >> 2) & 3] << 16);
                out[2 * i + 1] = kQuietGrey[(b >> 4) & 3] | ((uint32_t)kQuietGrey[b >> 6] << 16);
            }
        }
        return false;
    }
    const int core = xPortGetCoreID();
    if (!s_fb || !fb_readable(core))
        return false;
    if (s_ipc_task[core] && pxCurrentTCBs[core] == s_ipc_task[core])
        return false;
    memcpy(bounce_buf, s_fb + (size_t)pos_px * FB_BPP, (size_t)len_bytes);
    // Start fetching the next refill's lines, as the driver does for its own FB.
    int next = pos_px + len_bytes / (int)FB_BPP;
    if (next >= FB_PX)
        next = 0;
    Cache_Start_DCache_Preload((uint32_t)(s_fb + (size_t)next * FB_BPP), (uint32_t)len_bytes, 0);
    return false;
}

// Presenter side: grey levels of the shadow's band rows into the band buffer
// the panel is not showing, published for the next frame top. Waits up to
// three frames for the previous band to be taken.
static void quiet_publish_band(void) {
    for (int i = 0; i < 3 && s_quiet_next && !s_stopping; i++)
        xSemaphoreTake(s_vsync_sem, pdMS_TO_TICKS(50));
    if (s_quiet_next || s_stopping)
        return;
    uint8_t* back = (s_quiet_shown == s_quiet_bufs[0]) ? s_quiet_bufs[1] : s_quiet_bufs[0];
    for (int row = 0; row < QUIET_BAND_LINES; row++) {
        const uint16_t* in =
            (const uint16_t*)(s_shadow + (size_t)(QUIET_BAND_Y0 + row) * FB_STRIDE);
        uint8_t* out = back + (size_t)row * QUIET_ROW_BYTES;
        for (int x = 0; x < BOARD_LCD_H_RES; x += 4) {
            uint8_t b = 0;
            for (int i = 0; i < 4; i++)
                b |= (uint8_t)(((in[x + i] >> 9) & 3) << (2 * i)); // top 2 bits of green
            out[x / 4] = b;
        }
    }
    if (s_quiet)
        s_quiet_next = back;
}

// LVGL draw buffers — INTERNAL DRAM, PARTIAL mode (unchanged from the working
// bring-up; the shadow+presenter is layered on top of this, LVGL still renders
// into these). Static (link-time reserved, no runtime fragmentation lottery).
// Internal (not PSRAM) so LVGL's blends don't contend with scan-out. 12-line
// pair (2x19.2KB) double-buffers render N+1 while N is staged, at half the
// internal cost of the 24-line pair — the 40KB UI stack and 32KB RGB bounce DMA
// must still find contiguous internal blocks (see the boot heap-gate logs).
/* One 24-line buffer instead of the earlier 12-line double-buffer pair — SAME
 * 38.4KB internal total. Rationale: every chunk re-walks the widget tree and
 * re-resolves styles for each widget it intersects, so chunk count is a direct
 * multiplier on non-blend render overhead (measured: a 30-key buttonmatrix
 * rendered ~3x slower per pixel across 26 chunks than plain content). Halving
 * the chunks (40 -> 20 full-screen) buys more than double-buffering did: our
 * flush_cb is a fast synchronous memcpy into the PSRAM shadow (~1ms/chunk),
 * so render/stage overlap was worth almost nothing. */
#define UI_DRAW_BUF_LINES 24
#define UI_DRAW_BUF_BYTES (BOARD_LCD_H_RES * UI_DRAW_BUF_LINES * (int)FB_BPP)
LV_ATTRIBUTE_MEM_ALIGN static uint8_t s_draw_buf1[UI_DRAW_BUF_BYTES];

// XML/expat parsing recurses deeply during component registration and layout.
// Boot, the home page and the controls, filament and settings builds peak at
// ~15KB, so 40KB keeps ~25KB of margin; internal RAM is the scarce resource
// (the WebSocket task needs an 8KB block while WiFi is associating). Kept
// INTERNAL (not PSRAM) — the UI thread does settings→flash writes, which cannot
// run from a PSRAM stack.
#define UI_THREAD_STACK_BYTES (40 * 1024)
// Presenter: tiny body (union read + banded blit). 4KB internal stack, high
// priority so it preempts to blit at the vsync boundary. No affinity — the
// external-RAM cache is shared across cores, so shadow reads are coherent
// wherever it lands; priority, not pinning, is what keeps it on the vsync edge.
#define PRESENT_STACK_BYTES 4096
#define PRESENT_TASK_PRIO 10

// The list that scrolls. Its rows are kept rotated in the shadow: screen row y1 + i
// lies in row y1 + (i + top) % h, in columns [x1, x2] only, so a scroll changes `top`
// and copies nothing. Everything that reads or writes the shadow goes through
// shadow_runs(). h = 0: every row lies in its own place. Changed by the UI thread
// while it holds the shadow.
static struct {
    int32_t x1, x2, y1, h, top;
} s_ring;

typedef struct {
    uint8_t* p;
    size_t bytes;
} shadow_run;

static uint8_t* shadow_px(int32_t x, int32_t y) {
    return s_shadow + (size_t)y * FB_STRIDE + (size_t)x * FB_BPP;
}

// Where screen pixels [x1, x2] of row y lie in the shadow, left to right.
static int shadow_runs(int32_t x1, int32_t x2, int32_t y, shadow_run out[3]) {
    int n = 0;
    const int32_t i = y - s_ring.y1;
    if (s_ring.top == 0 || i < 0 || i >= s_ring.h || x2 < s_ring.x1 || x1 > s_ring.x2) {
        out[n++] = (shadow_run){shadow_px(x1, y), (size_t)(x2 - x1 + 1) * FB_BPP};
        return n;
    }
    if (x1 < s_ring.x1) {
        out[n++] = (shadow_run){shadow_px(x1, y), (size_t)(s_ring.x1 - x1) * FB_BPP};
        x1 = s_ring.x1;
    }
    const int32_t in_x2 = x2 < s_ring.x2 ? x2 : s_ring.x2;
    out[n++] = (shadow_run){shadow_px(x1, s_ring.y1 + (i + s_ring.top) % s_ring.h),
                            (size_t)(in_x2 - x1 + 1) * FB_BPP};
    if (x2 > in_x2)
        out[n++] = (shadow_run){shadow_px(in_x2 + 1, y), (size_t)(x2 - in_x2) * FB_BPP};
    return n;
}

// Puts the list's rows back in their own places, each copied once. UI thread, holding
// the shadow.
static void ring_straighten(void) {
    const int32_t h = s_ring.h, top = s_ring.top;
    if (top != 0) {
        uint8_t held[FB_STRIDE];
        const size_t bytes = (size_t)(s_ring.x2 - s_ring.x1 + 1) * FB_BPP;
        for (int32_t first = 0, moved = 0; moved < h; first++) {
            memcpy(held, shadow_px(s_ring.x1, s_ring.y1 + first), bytes);
            int32_t to = first;
            for (int32_t from; (from = (to + top) % h) != first; to = from, moved++)
                memcpy(shadow_px(s_ring.x1, s_ring.y1 + to), shadow_px(s_ring.x1, s_ring.y1 + from),
                       bytes);
            memcpy(shadow_px(s_ring.x1, s_ring.y1 + to), held, bytes);
            moved++;
        }
    }
    s_ring.h = s_ring.top = 0;
}

static void ring_scroll(const lv_area_t* area, int32_t dy) {
    const int32_t h = area->y2 - area->y1 + 1;
    if (s_ring.x1 != area->x1 || s_ring.x2 != area->x2 || s_ring.y1 != area->y1 || s_ring.h != h) {
        ring_straighten();
        s_ring.x1 = area->x1;
        s_ring.x2 = area->x2;
        s_ring.y1 = area->y1;
        s_ring.h = h;
    }
    s_ring.top = ((s_ring.top - dy) % h + h) % h;
    // The update screen's band is read straight from the shadow's rows.
    if (s_quiet)
        ring_straighten();
}

// Scrolls of the render in progress. They take effect when it stages its first chunk,
// so its drawing runs beside the previous frame's blit instead of waiting for it. As
// many as scroll_blit decides per render.
#define SCROLLS_MAX 4
static struct {
    lv_area_t area;
    int32_t dy;
} s_scrolls[SCROLLS_MAX];
static int s_scroll_n;

// Refresh-cycle cost tripwire: chunk count / staged px / first-to-last-chunk ms
// for each completed LVGL refresh cycle, logged only when the cycle is
// expensive (a slow cycle delays every tap queued behind it, so slow cycles
// are user-visible input lag). Cheap: three counters and one esp_timer read
// per chunk.
static uint32_t s_cyc_chunks;
static uint64_t s_cyc_px;
static int64_t s_cyc_t0_us;
#define CYCLE_LOG_MS 100

// Adds shadow rows [y1, y2] to the refresh cycle in progress, which is
// presented as one band once its last chunk lands. The cycle's first rows take
// the shadow from the presenter until then.
static void cycle_add_rows(int32_t y1, int32_t y2) {
    if (!s_cur_valid) {
        int64_t w0 = esp_timer_get_time();
        if (xSemaphoreTake(s_shadow_lock, 0) == pdTRUE) {
            s_writer_holds = true;
        } else {
            s_writer_holds =
                xSemaphoreTake(s_shadow_lock, pdMS_TO_TICKS(SHADOW_LOCK_WAIT_MS)) == pdTRUE;
            s_writer_waits++;
            s_writer_wait_ms += (uint32_t)((esp_timer_get_time() - w0) / 1000);
            if (!s_writer_holds)
                s_tears++;
        }
        s_cur_y1 = y1;
        s_cur_y2 = y2;
        s_cur_valid = true;
    } else {
        if (y1 < s_cur_y1)
            s_cur_y1 = y1;
        if (y2 > s_cur_y2)
            s_cur_y2 = y2;
    }
}

// app_boot_set_retained_frame's pair. The rows are claimed with the scroll, when the
// render stages its first chunk.
static bool scroll_claim_rows(int32_t y1, int32_t y2) {
    (void)y1;
    (void)y2;
    return s_scroll_n < SCROLLS_MAX;
}

static void scroll_move_rows(const lv_area_t* area, int32_t dy) {
    s_scrolls[s_scroll_n].area = *area;
    s_scrolls[s_scroll_n].dy = dy;
    s_scroll_n++;
}

static void flush_cb(lv_display_t* disp, const lv_area_t* area, uint8_t* px_map) {
    // Stage this chunk into the PSRAM shadow at its screen offset (internal
    // partial buffer -> PSRAM, row by row: the chunk is w*h tightly packed, the
    // shadow is full-width). Then extend the cycle's dirty union and return —
    // LVGL is free to reuse px_map immediately.
    int32_t w = area->x2 - area->x1 + 1;
    int32_t h = area->y2 - area->y1 + 1;
    cycle_add_rows(area->y1, area->y2);
    for (int i = 0; i < s_scroll_n; i++) {
        cycle_add_rows(s_scrolls[i].area.y1, s_scrolls[i].area.y2);
        // Without the shadow a blit may be reading these rows: they stay, and the next
        // refresh draws them in their new place.
        if (s_writer_holds)
            ring_scroll(&s_scrolls[i].area, s_scrolls[i].dy);
        else
            s_redraw_screen = true;
    }
    s_scroll_n = 0;
    if (s_cyc_chunks == 0) {
        s_cyc_t0_us = esp_timer_get_time();
    }
    s_cyc_chunks++;
    s_cyc_px += (uint64_t)w * (uint64_t)h;
    size_t row_bytes = (size_t)w * FB_BPP;
    for (int32_t r = 0; r < h; r++) {
        const uint8_t* src = px_map + (size_t)r * row_bytes;
        shadow_run runs[3];
        const int n = shadow_runs(area->x1, area->x2, area->y1 + r, runs);
        for (int i = 0; i < n; i++) {
            memcpy(runs[i].p, src, runs[i].bytes);
            src += runs[i].bytes;
        }
    }

    if (lv_display_flush_is_last(disp)) {
        // Publish the completed cycle to the presenter. If the presenter hasn't
        // consumed the previous publish yet, MERGE unions — both cycles' renders
        // are already in the shadow, so a merged blit presents both atomically
        // and nothing is dropped.
        portENTER_CRITICAL(&s_present_mux);
        if (s_frame_pending) {
            if (s_cur_y1 < s_pub_y1)
                s_pub_y1 = s_cur_y1;
            if (s_cur_y2 > s_pub_y2)
                s_pub_y2 = s_cur_y2;
        } else {
            s_pub_y1 = s_cur_y1;
            s_pub_y2 = s_cur_y2;
            s_frame_pending = true;
        }
        portEXIT_CRITICAL(&s_present_mux);
        s_cur_valid = false;
        if (s_writer_holds) {
            s_writer_holds = false;
            xSemaphoreGive(s_shadow_lock);
        }
        // Wakes the presenter now: left to the next vsync, it finds the shadow taken
        // again by the next cycle's render, and this frame is never shown.
        xSemaphoreGive(s_vsync_sem);

        int64_t cyc_ms = (esp_timer_get_time() - s_cyc_t0_us) / 1000;
        if (cyc_ms >= CYCLE_LOG_MS) {
            ESP_LOGW(TAG, "slow refresh cycle: %ldms, %lu chunks, %llu px, band y[%ld..%ld]",
                     (long)cyc_ms, (unsigned long)s_cyc_chunks, (unsigned long long)s_cyc_px,
                     (long)s_pub_y1, (long)s_pub_y2);
        }
        s_cyc_chunks = 0;
        s_cyc_px = 0;
    }

    lv_display_flush_ready(disp); // immediate — LVGL never blocks on the panel
}

// Beam-trailing blit. The copy (~7-20 lines/ms, PSRAM bound) is slower than the
// scan-out (17.7 lines/ms), so a blit that starts at frame top is overtaken and
// that frame shows old content below the crossing. Instead each band is written
// only once the bounce DMA has read it in the current frame; a writer that starts
// right behind the reader stays behind it, and must only finish each band before
// the NEXT frame reads it. Frame N then shows the old frame whole, frame N+1 the
// new one whole.
//
// The bounce DMA reads FB line y at vsync + (VSYNC_PW + VSYNC_BP + y - lead) line
// times, where lead is how far the two bounce buffers run ahead of the beam
// (between one and two buffers). The earliest read uses the longest lead.
#define LINE_US_X100                                                                               \
    ((int64_t)(BOARD_LCD_H_RES + BOARD_LCD_HSYNC_PW + BOARD_LCD_HSYNC_BP + BOARD_LCD_HSYNC_FP) *   \
     100000000LL / BOARD_LCD_PCLK_HZ)
#define FRAME_LINES (BOARD_LCD_V_RES + BOARD_LCD_VSYNC_PW + BOARD_LCD_VSYNC_BP + BOARD_LCD_VSYNC_FP)
#define BOUNCE_LINES 20
#define READ_LEAD_MIN BOUNCE_LINES
#define READ_LEAD_MAX (2 * BOUNCE_LINES)
#define TRAIL_GUARD_US 200
static volatile uint32_t s_late_presents;

// When scan-out reads line y in frame `frame` after the vsync at vsync_us.
static int64_t scan_read_us(int64_t vsync_us, int32_t y, int32_t frame, int32_t lead) {
    return vsync_us +
           ((int64_t)(BOARD_LCD_VSYNC_PW + BOARD_LCD_VSYNC_BP + y - lead + frame * FRAME_LINES) *
            LINE_US_X100) /
               100;
}

// What a row of the next blit is taken to cost: 64us on a quiet board, 70 to 100us while
// thumbnails load. At least 76, and after a slow blit as much as that one took, easing
// back over some 30 blits. BLIT_SPARE_US is kept between the end of a blit and the
// scan-out reaching its last band: it covers a WiFi burst, which bus_hold does not stop.
#define BLIT_ROW_MIN_US 76
// Above this no full-height blit ends in time; a higher estimate would only ease back later.
#define BLIT_ROW_MAX_US 120
#define BLIT_SPARE_US 5000
static int32_t s_blit_row_us = BLIT_ROW_MIN_US;

static void blit_row_cost(int32_t row_us) {
    const int32_t eased = s_blit_row_us - (s_blit_row_us - BLIT_ROW_MIN_US + 31) / 32;
    s_blit_row_us = row_us > eased ? row_us : eased;
    if (s_blit_row_us > BLIT_ROW_MAX_US)
        s_blit_row_us = BLIT_ROW_MAX_US;
}

static int64_t last_vsync_us(void) {
    // Two words, written by an ISR.
    int64_t a, b = s_vsync_isr_us;
    do {
        a = b;
        b = s_vsync_isr_us;
    } while (a != b);
    return a;
}

// Waits for the frame after the one that began at vsync_us. The semaphore only wakes the
// wait: flush_cb gives it too. Bounded, so a stalled panel cannot wedge the presenter.
static void wait_frame_after(int64_t vsync_us) {
    const int64_t give_up_us = esp_timer_get_time() + 100000;
    while (last_vsync_us() == vsync_us && esp_timer_get_time() < give_up_us)
        xSemaphoreTake(s_vsync_sem, pdMS_TO_TICKS(50));
}

// Whether a blit with rows [y1, y2] to go, in the frame that began at vsync_us, ends
// ahead of the next frame's read if the bus is held for it from now on. It trails this
// frame's read wherever that is, so it need not wait for a frame top. The copy is slower
// than the scan, so its last band is the tightest.
static bool blit_ends_in_time(int64_t vsync_us, int32_t y1, int32_t y2, int32_t row_us) {
    int64_t start =
        scan_read_us(vsync_us, y1 + UI_BAND_LINES - 1, 0, READ_LEAD_MIN) + TRAIL_GUARD_US;
    const int64_t now = esp_timer_get_time();
    if (start < now)
        start = now;
    return start + (int64_t)(y2 - y1 + 1) * row_us + BLIT_SPARE_US <=
           scan_read_us(vsync_us, y2 - UI_BAND_LINES + 1, 1, READ_LEAD_MAX);
}

static bool dma_done_cb(gdma_channel_handle_t chan, gdma_event_data_t* event, void* arg) {
    (void)chan;
    (void)event;
    BaseType_t woken = pdFALSE;
    xSemaphoreGiveFromISR((SemaphoreHandle_t)arg, &woken);
    return woken == pdTRUE;
}

// The most a descriptor carries in whole 64-byte bursts.
#define DMA_NODE_BYTES 4032
// A band is one block of the FB, gathered from wherever its rows lie in the shadow.
// Between two rows of the scrolled list, the pixels right of it and those left of it
// on the next row are one run, so a row takes two nodes; the band's first takes three.
static DMA_ATTR dma_descriptor_align4_t s_dma_to[UI_BAND_BYTES / DMA_NODE_BYTES + 1];
static DMA_ATTR dma_descriptor_align4_t s_dma_from[2 * UI_BAND_LINES + 1];

static void dma_node(dma_descriptor_align4_t* nodes, int i, uint8_t* p, size_t bytes, bool gather) {
    nodes[i] = (dma_descriptor_align4_t){
        .dw0 = {.size = bytes, .length = gather ? bytes : 0, .owner = 1}, .buffer = p};
    if (i > 0)
        nodes[i - 1].next = &nodes[i];
}

// One memory-to-memory GDMA pair for the blit. The async_memcpy driver takes one
// contiguous source per transfer and ~60us to set each up.
static bool dma_init(void) {
    const gdma_channel_alloc_config_t tx = {.direction = GDMA_CHANNEL_DIRECTION_TX,
                                            .flags.reserve_sibling = 1};
    if (gdma_new_ahb_channel(&tx, &s_dma_tx) != ESP_OK)
        return false;
    const gdma_channel_alloc_config_t rx = {.direction = GDMA_CHANNEL_DIRECTION_RX,
                                            .sibling_chan = s_dma_tx};
    if (gdma_new_ahb_channel(&rx, &s_dma_rx) != ESP_OK)
        return false;
    uint32_t free_ids = 0;
    gdma_get_free_m2m_trig_id_mask(s_dma_tx, &free_ids);
    if (!free_ids)
        return false;
    gdma_trigger_t m2m = GDMA_MAKE_TRIGGER(GDMA_TRIG_PERIPH_M2M, 0);
    m2m.instance_id = __builtin_ctz(free_ids);
    const gdma_strategy_config_t strategy = {
        .owner_check = true, .auto_update_desc = true, .eof_till_data_popped = true};
    const gdma_transfer_config_t transfer = {.max_data_burst_size = 64, .access_ext_mem = true};
    gdma_rx_event_callbacks_t cbs = {.on_recv_eof = dma_done_cb};
    return gdma_connect(s_dma_rx, m2m) == ESP_OK && gdma_connect(s_dma_tx, m2m) == ESP_OK &&
           gdma_apply_strategy(s_dma_tx, &strategy) == ESP_OK &&
           gdma_apply_strategy(s_dma_rx, &strategy) == ESP_OK &&
           gdma_config_transfer(s_dma_tx, &transfer) == ESP_OK &&
           gdma_config_transfer(s_dma_rx, &transfer) == ESP_OK &&
           gdma_register_rx_event_callbacks(s_dma_rx, &cbs, s_dma_done) == ESP_OK;
}

// Copy shadow rows [by, by+bh) into the FB by DMA. The shadow is written through
// the cache by flush_cb, and blit_begin has written its lines back; the bounce ISR
// reads the FB through the cache, so the rows just written are invalidated after.
static bool dma_copy_band(int32_t by, int32_t bh) {
    uint8_t* const dst = s_fb + (size_t)by * FB_STRIDE;
    const size_t bytes = (size_t)bh * FB_STRIDE;
    int n_to = 0;
    for (size_t at = 0; at < bytes; at += DMA_NODE_BYTES) {
        const size_t left = bytes - at;
        dma_node(s_dma_to, n_to++, dst + at, left < DMA_NODE_BYTES ? left : DMA_NODE_BYTES, false);
    }
    int n_from = 0;
    shadow_run cur = {0};
    for (int32_t y = by; y < by + bh; y++) {
        shadow_run runs[3];
        const int n = shadow_runs(0, BOARD_LCD_H_RES - 1, y, runs);
        for (int i = 0; i < n; i++) {
            if (cur.p + cur.bytes == runs[i].p && cur.bytes + runs[i].bytes <= DMA_NODE_BYTES) {
                cur.bytes += runs[i].bytes;
                continue;
            }
            if (cur.bytes)
                dma_node(s_dma_from, n_from++, cur.p, cur.bytes, true);
            cur = runs[i];
        }
    }
    dma_node(s_dma_from, n_from++, cur.p, cur.bytes, true);
    s_dma_from[n_from - 1].dw0.suc_eof = 1;

    xSemaphoreTake(s_dma_done, 0);
    if (gdma_start(s_dma_rx, (intptr_t)s_dma_to) != ESP_OK ||
        gdma_start(s_dma_tx, (intptr_t)s_dma_from) != ESP_OK ||
        xSemaphoreTake(s_dma_done, pdMS_TO_TICKS(50)) != pdTRUE) {
        gdma_stop(s_dma_tx);
        gdma_stop(s_dma_rx);
        gdma_reset(s_dma_tx);
        gdma_reset(s_dma_rx);
        return false;
    }
    esp_cache_msync(dst, bytes, ESP_CACHE_MSYNC_FLAG_DIR_M2C | ESP_CACHE_MSYNC_FLAG_INVALIDATE);
    return true;
}

// Before a blit's bands: the shadow's dirty cache lines go to PSRAM, where the DMA
// reads them. Nothing writes the shadow until the blit ends.
static void blit_begin(void) {
    if (s_dma)
        esp_cache_msync(s_shadow, SHADOW_BYTES, ESP_CACHE_MSYNC_FLAG_DIR_C2M);
}

// CPU copy of shadow rows [y, y+rows) to dst, full-width rows.
static void shadow_read_rows(int32_t y, int32_t rows, uint8_t* dst) {
    for (int32_t r = 0; r < rows; r++) {
        shadow_run runs[3];
        const int n = shadow_runs(0, BOARD_LCD_H_RES - 1, y + r, runs);
        for (int i = 0; i < n; i++) {
            memcpy(dst, runs[i].p, runs[i].bytes);
            dst += runs[i].bytes;
        }
    }
}

// CPU copy of shadow rows [by, by+bh) into the FB, for a board without a free GDMA
// pair or a transfer that failed: slower than the scan, so it can tear. Written back
// from the cache at once: a dirty line evicted later would overwrite what the GDMA
// path has since written there.
static void cpu_copy_band(int32_t by, int32_t bh) {
    uint8_t* const dst = s_fb + (size_t)by * FB_STRIDE;
    shadow_read_rows(by, bh, dst);
    esp_cache_msync(dst, (size_t)bh * FB_STRIDE,
                    ESP_CACHE_MSYNC_FLAG_DIR_C2M | ESP_CACHE_MSYNC_FLAG_UNALIGNED);
}

// Copy shadow rows [by, by+bh) into the FB: by DMA, else by the CPU. A failed transfer
// costs its 50ms timeout with the other threads held, so a DMA that keeps failing is
// given up for good.
#define DMA_FAILURES_MAX 3
static void copy_band(int32_t by, int32_t bh) {
    static int failures;
    if (s_dma) {
        if (dma_copy_band(by, bh)) {
            failures = 0;
            return;
        }
        if (++failures >= DMA_FAILURES_MAX) {
            s_dma = false;
            ESP_LOGE(TAG, "blit DMA failed %d times in a row; the CPU copies from now on",
                     failures);
        }
    }
    cpu_copy_band(by, bh);
}

// The first UI frame, while the refill still draws the splash from internal RAM:
// nothing reads the FB, so the whole shadow goes in at full speed with no beam to
// trail, then the refill switches at its next frame top. The whole frame rather than
// the dirty band: every FB row the UI does not cover would still hold the splash.
// Returns once the refill has switched (or a stalled panel let three waits pass), so
// the next present trails a beam that reads the FB.
static void splash_hand_over(void) {
    blit_begin();
    for (int32_t by = 0; by < BOARD_LCD_V_RES; by += UI_BAND_LINES) {
        const int32_t left = BOARD_LCD_V_RES - by;
        copy_band(by, left < UI_BAND_LINES ? left : UI_BAND_LINES);
    }
    s_splash_leave_wraps = s_frame_complete_n;
    s_splash_leave = true;
    for (int i = 0; i < 3 && s_splash; i++)
        xSemaphoreTake(s_vsync_sem, pdMS_TO_TICKS(50));
}

// Frees the splash once the refill has let go of it: two frame wraps after the switch
// was asked for, it has made a frame-top choice without it and finished any line it
// was drawing. Presenter task.
static void splash_free_when_released(void) {
    if (!s_splash_block || !s_splash_leave)
        return;
    if ((uint32_t)(s_frame_complete_n - s_splash_leave_wraps) < 2 || s_splash)
        return;
    heap_caps_free(s_splash_block);
    s_splash_block = NULL;
}

// Keeps the PSRAM bus for a blit that is short of time: the UI thread drawing and the
// HTTP lane decoding a thumbnail each slow the copy enough for the next frame's
// scan-out to overtake it. One task per core spins above those threads (priority 5) and
// below the touch sampler, lwIP and WiFi. Nothing is suspended, so a thread that owns a
// mutex the presenter wants (esp_cache_msync has one) inherits the presenter's priority
// and runs until it gives the mutex back.
#define BUS_HOLD_PRIO 6
#define BUS_HOLD_STACK_BYTES 2048
static volatile bool s_bus_held;
static TaskHandle_t s_bus_hold[portNUM_PROCESSORS];

static IRAM_ATTR void bus_hold_task(void* arg) {
    (void)arg;
    while (true) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        while (s_bus_held) {
        }
    }
}

static void bus_hold_start(void) {
    for (int core = 0; core < portNUM_PROCESSORS; core++) {
        if (xTaskCreatePinnedToCoreWithCaps(bus_hold_task, "bus_hold", BUS_HOLD_STACK_BYTES, NULL,
                                            BUS_HOLD_PRIO, &s_bus_hold[core], core,
                                            MALLOC_CAP_SPIRAM) != pdPASS) {
            s_bus_hold[core] = NULL;
            ESP_LOGW(TAG, "no bus hold on core %d; blits may run late", core);
        }
    }
}

static void bus_hold(void) {
    s_bus_held = true;
    for (int core = 0; core < portNUM_PROCESSORS; core++) {
        if (s_bus_hold[core])
            xTaskNotifyGive(s_bus_hold[core]);
    }
}

// Blit shadow rows [y1, y2] (full width) to the FB. See "Beam-trailing blit".
static void present_blit(int32_t y1, int32_t y2) {
    const int64_t vsync_us = last_vsync_us();
    int32_t late_y = -1;
    int64_t late_us = 0;
    bool held = false;
    int32_t row_us = s_blit_row_us;
    int64_t copied_us = 0;
    blit_begin();
    for (int32_t by = y1; by <= y2; by += UI_BAND_LINES) {
        int32_t bh = y2 - by + 1;
        if (bh > UI_BAND_LINES)
            bh = UI_BAND_LINES;
        // Trail the reader: this band's last line must already be read.
        // Only the first bands ever wait; the copy is slower than the scan.
        const int64_t start_after =
            scan_read_us(vsync_us, by + bh - 1, 0, READ_LEAD_MIN) + TRAIL_GUARD_US;
        // Sleep through most of a long wait (a band low on the screen waits
        // up to a frame); spin only the last stretch, for timing.
        const int64_t wait_us = start_after - esp_timer_get_time();
        if (wait_us > 2000) {
            vTaskDelay(pdMS_TO_TICKS((wait_us - 1000) / 1000));
        }
        // Other threads work on beside the copy for as long as it can spare the bus. A
        // copy running slower than expected is the first sign of traffic.
        if (!held && !blit_ends_in_time(vsync_us, by, y2, row_us)) {
            bus_hold();
            held = true;
        }
        while (esp_timer_get_time() < start_after) {
        }
        const int64_t copy_us = esp_timer_get_time();
        copy_band(by, bh);
        const int64_t band_us = esp_timer_get_time() - copy_us;
        copied_us += band_us;
        const int32_t so_far_us = (int32_t)(copied_us / (by + bh - y1));
        if (so_far_us > row_us)
            row_us = so_far_us;
        const int64_t over = esp_timer_get_time() - scan_read_us(vsync_us, by, 1, READ_LEAD_MAX);
        if (over > late_us) {
            late_us = over;
            late_y = by;
        }
    }
    s_bus_held = false;
    // A few rows say little: one burst would count for all of them.
    if (y2 - y1 >= 10 * UI_BAND_LINES)
        blit_row_cost((int32_t)(copied_us / (y2 - y1 + 1)));
    if (late_y >= 0) {
        s_late_presents++;
        ESP_LOGW(TAG,
                 "[present] late blit: band y=%ld finished %lldus after the next frame "
                 "read it, %ld-line blit",
                 (long)late_y, (long long)late_us, (long)(y2 - y1 + 1));
    }
}

// Presenter task: blits completed shadow frames to the FB, each as soon as it can
// trail the scan-out to the end without the next frame's read catching it.
static void present_task(void* arg) {
    (void)arg;
    int64_t first_ready_us = 0;
    int64_t first_held_ms = -1;
    while (true) {
        if (s_stopping) {
            xSemaphoreGive(s_present_parked);
            vTaskSuspend(NULL);
        }
        splash_free_when_released();
        portENTER_CRITICAL(&s_present_mux);
        bool have = s_frame_pending;
        portEXIT_CRITICAL(&s_present_mux);

        if (!have) {
            // No completed frame — wait for a vsync (or 50ms) then re-check.
            // Tolerates empty vsyncs.
            xSemaphoreTake(s_vsync_sem, pdMS_TO_TICKS(50));
            continue;
        }

        // The splash stays until WiFi's start, which reads flash with the cache
        // off, has returned (boot_present_gate.h): over the splash a cache-off
        // window is invisible, over the first UI frame it is not. Frames rendered
        // meanwhile merge into the pending one.
        if (!s_presented_once) {
            const int64_t now_us = esp_timer_get_time();
            if (first_ready_us == 0)
                first_ready_us = now_us;
            if (!boot_first_present_may_start(s_net_started, first_ready_us, now_us,
                                              BOOT_FIRST_PRESENT_MAX_HOLD_US)) {
                xSemaphoreTake(s_vsync_sem, pdMS_TO_TICKS(50));
                continue;
            }
            first_held_ms = (now_us - first_ready_us) / 1000;
        }

        // Take the shadow before any vsync wait, so the blit still starts at
        // frame top; this also holds off a half-staged next cycle.
        bool locked = xSemaphoreTake(s_shadow_lock, pdMS_TO_TICKS(SHADOW_LOCK_WAIT_MS)) == pdTRUE;
        if (!locked)
            s_tears++;

        // Too late in this frame to finish the blit ahead of the next one's read:
        // align it to the next frame top. The rows are stable: only a render holding
        // the shadow publishes more.
        portENTER_CRITICAL(&s_present_mux);
        const int32_t pend_y1 = s_pub_y1;
        const int32_t pend_y2 = s_pub_y2;
        portEXIT_CRITICAL(&s_present_mux);
        const int64_t vsync_us = last_vsync_us();
        if (!blit_ends_in_time(vsync_us, pend_y1, pend_y2, s_blit_row_us))
            wait_frame_after(vsync_us);

        // Consume the pending union (may have merged more since we peeked).
        int32_t y1, y2;
        portENTER_CRITICAL(&s_present_mux);
        y1 = s_pub_y1;
        y2 = s_pub_y2;
        s_frame_pending = false;
        portEXIT_CRITICAL(&s_present_mux);

        if (y1 < 0)
            y1 = 0;
        if (y2 > BOARD_LCD_V_RES - 1)
            y2 = BOARD_LCD_V_RES - 1;
        if (s_splash && !s_splash_leave) {
            const int64_t copy_us = esp_timer_get_time();
            splash_hand_over();
            s_presents++;
            s_presented_once = true;
            ESP_LOGI(TAG,
                     "first frame: in the FB and on the panel in %lldms; held %lldms "
                     "for WiFi's start (%s)",
                     (long long)((esp_timer_get_time() - copy_us) / 1000), (long long)first_held_ms,
                     s_net_started ? "returned" : "cap reached");
        } else if (y2 >= y1) {
            present_blit(y1, y2);
            s_presents++;
            s_presented_once = true;
        }
        // Only under the shadow lock: ending an update screen frees the band
        // while holding it.
        if (locked && s_quiet && s_quiet_bufs[0] && !s_stopping)
            quiet_publish_band();
        if (locked)
            xSemaphoreGive(s_shadow_lock);
    }
}

// esp_restart() halts the other CPU wherever it is, then disables the caches and
// resets the DMA engines. The panel's bounce ISR copies from the PSRAM FB and
// preloads the cache after every bounce buffer, and the presenter DMAs into the
// FB; a restart that lands mid-access can hang until the RTC watchdog resets
// the chip, which then boots as a watchdog reset (prestonbrown/helixscreen#1752).
// So both stop first: the presenter parks between blits, the LCD interrupts are
// masked, the controller stops pulling from the bounce DMA, and an ISR already
// running gets two frames to finish. The panel is stopped, not deleted:
// esp_lcd_panel_del gates the LCD clock and frees the GDMA channel before it
// frees the interrupt, and the shared-vector dispatcher then reads the gated
// status register as set and runs the ISR against the freed channel. The reset
// that follows clears the peripheral anyway. Runs inside esp_restart(), before
// the scheduler stops.
static void lvgl_glue_shutdown(void) {
    s_stopping = true;
    // Wakes a presenter waiting on a frame now rather than at its 50ms poll.
    xSemaphoreGive(s_vsync_sem);
    if (xSemaphoreTake(s_present_parked, pdMS_TO_TICKS(PRESENT_PARK_WAIT_MS)) != pdTRUE) {
        ESP_LOGW(TAG, "restart: presenter still blitting; panel left running");
        return;
    }
    PERIPH_RCC_ATOMIC() {
        lcd_ll_enable_interrupt(&LCD_CAM, LCD_LL_EVENT_RGB, false);
    }
    lcd_ll_stop(&LCD_CAM);
    lcd_ll_clear_interrupt_status(&LCD_CAM, UINT32_MAX);
    vTaskDelay(pdMS_TO_TICKS(PANEL_DRAIN_MS));
}

static void release_first_present(void) {
    s_net_started = true;
}

static uint32_t tick_cb(void) {
    return (uint32_t)(esp_timer_get_time() / 1000);
}

// The UI thread body. Runs on the pthread created in lvgl_glue_start. Owns the
// ENTIRE display + LVGL bring-up (panel, lv_init, buffers, touch) plus the app
// shell and render loop. board_display_init() allocates the 32KB internal RGB
// bounce DMA buffer here — it's the SECOND internal-DRAM allocation gate (the
// first is the pthread stack), so its pre-alloc heap is logged inside
// board_display_init. Keeping it all on one thread also keeps LVGL access
// sequential (LV_OS_NONE, no locking).
static void* ui_thread_main(void* arg) {
    (void)arg;

    s_ui_task = xTaskGetCurrentTaskHandle();

    // Panel first (RGB init + bounce buffers). Thread-agnostic hardware setup.
    s_panel = board_display_init();

    // The one scan-out FB, in PSRAM, 64-byte aligned like the driver's own (one
    // data-cache line). The boot splash is drawn into it first, before the asset
    // check, the storage mount, lv_init and the shell.
    s_fb = heap_caps_aligned_alloc(64, SHADOW_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!s_fb) {
        ESP_LOGE(TAG, "FATAL: no PSRAM framebuffer %uB (largest=%u)", (unsigned)SHADOW_BYTES,
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM));
        abort();
    }
    boot_splash_draw((uint16_t*)s_fb, BOARD_LCD_H_RES, BOARD_LCD_V_RES);
    // The refill draws the splash from internal RAM (s_splash), so the boot's flash
    // access with the cache off never shows on it.
    {
        const size_t bytes =
            boot_splash_rle_size((const uint16_t*)s_fb, BOARD_LCD_H_RES, BOARD_LCD_V_RES);
        if (bytes && bytes <= BOOT_SPLASH_RLE_MAX_BYTES)
            s_splash_block = heap_caps_malloc(bytes, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
        if (s_splash_block)
            s_splash = boot_splash_rle_encode((const uint16_t*)s_fb, BOARD_LCD_H_RES,
                                              BOARD_LCD_V_RES, s_splash_block, bytes);
        if (s_splash) {
            ESP_LOGI(TAG, "splash: %uB of internal RAM until the first frame", (unsigned)bytes);
        } else {
            heap_caps_free(s_splash_block);
            s_splash_block = NULL;
            ESP_LOGW(TAG,
                     "splash: %uB encoded, not held in internal RAM (free=%u); the panel reads "
                     "it from the FB and repeats lines while flash runs",
                     (unsigned)bytes, (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
        }
    }
    // Written back now: the first present writes the FB by DMA behind the cache, and
    // a dirty splash line evicted after that would land over the UI frame.
    esp_cache_msync(s_fb, SHADOW_BYTES, ESP_CACHE_MSYNC_FLAG_DIR_C2M);
    // NVS's start scans flash with the cache off: done before anything else wants it.
    app_boot_prepare_flash();
    for (int core = 0; core < portNUM_PROCESSORS; core++) {
        if (esp_ipc_call_blocking(core, record_ipc_task, &s_ipc_task[core]) != ESP_OK)
            ESP_LOGW(TAG, "no IPC task handle for core %d", core);
    }

    // vsync semaphore (drives the presenter). Register before any flush can run.
    // The ISR is IRAM-safe (LCD_RGB_ISR_IRAM_SAFE) and runs with the cache off,
    // so every callback lives in IRAM and logs nothing.
    s_vsync_sem = xSemaphoreCreateBinary();
    esp_lcd_rgb_panel_event_callbacks_t lcd_cbs = {.on_vsync = flush_on_vsync,
                                                   .on_frame_buf_complete = on_frame_buf_complete,
                                                   .on_bounce_empty = on_bounce_empty};
    ESP_ERROR_CHECK(esp_lcd_rgb_panel_register_event_callbacks(s_panel, &lcd_cbs, NULL));

    // Light the panel once the splash has gone out whole, two frame wraps after the
    // refill started drawing it. Before any setting is read, so any supply reset
    // lights it at the supply cap; the settings set the session's level later.
    const uint32_t wraps = s_frame_complete_n;
    for (int i = 0; i < 20 && (uint32_t)(s_frame_complete_n - wraps) < 2; i++)
        vTaskDelay(pdMS_TO_TICKS(10));
    board_display_backlight(app_boot_supply_ceiling_without_streak());
    board_display_reveal();

    lv_init();
    lv_tick_set_cb(tick_cb);
    lv_xml_init();

    // Full-frame PSRAM shadow. 64-byte aligned for PSRAM cache-line coherency
    // when esp_lcd reads it during the blit. Zeroed so no garbage can reach the
    // FB before the first full-screen render overwrites it.
    s_shadow = heap_caps_aligned_alloc(64, SHADOW_BYTES, MALLOC_CAP_SPIRAM);
    if (!s_shadow) {
        ESP_LOGE(TAG, "FATAL: no PSRAM shadow %uB (largest=%u)", (unsigned)SHADOW_BYTES,
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM));
        abort();
    }
    memset(s_shadow, 0, SHADOW_BYTES);
    s_shadow_lock = xSemaphoreCreateMutex();

    s_dma_done = xSemaphoreCreateBinary();
    s_dma = s_dma_done && dma_init();
    if (!s_dma)
        ESP_LOGW(TAG, "no GDMA pair for the blit; CPU blit");

    lv_display_t* disp = lv_display_create(BOARD_LCD_H_RES, BOARD_LCD_V_RES);
    lv_display_set_buffers(disp, s_draw_buf1, NULL, UI_DRAW_BUF_BYTES,
                           LV_DISPLAY_RENDER_MODE_PARTIAL);
    lv_display_set_flush_cb(disp, flush_cb);

    // Touch indev registration must run on the UI thread after lv_init. A
    // failed probe is non-fatal (no indev, display-only); report it to the app
    // layer here, which runs before s_ui_build() below, so app_boot_ui() can
    // enqueue the user-visible warning before it drains the warning queue.
    app_boot_set_touch_available(touch_input_init());
    app_boot_set_backlight(board_display_backlight_available() ? board_display_backlight : NULL);
    app_boot_set_first_present_release(release_first_present);

    // Scrolls move the shadow's pixels and render only what scrolled in.
    app_boot_set_retained_frame(s_shadow, FB_STRIDE, scroll_move_rows, scroll_claim_rows);

    // Presenter task — the only writer of the panel FB.
    bus_hold_start();
    s_present_parked = xSemaphoreCreateBinary();
    if (xTaskCreate(present_task, "present", PRESENT_STACK_BYTES, NULL, PRESENT_TASK_PRIO, NULL) !=
        pdPASS) {
        ESP_LOGE(TAG, "FATAL: no presenter task");
        abort();
    }
    if (!s_present_parked || esp_register_shutdown_handler(lvgl_glue_shutdown) != ESP_OK) {
        ESP_LOGW(TAG, "no restart handler; esp_restart() runs with the panel live");
    }

    ota_update_set_screen_hook(lvgl_glue_set_update_screen);
    s_ui_build();
    ota_health_confirm(false);
    serial_snapshot_start();
    ESP_LOGI(TAG, "ui: render loop");
    int64_t underrun_log_us = esp_timer_get_time();
    int32_t underrun_prev_drift = 0;
    while (true) {
        // Scan-out underrun tripwire: drift = glitched frames since boot (see
        // the comment above flush_on_vsync). Checked every 10s, logged ONLY
        // when the window saw new underruns, so a healthy panel stays silent
        // and a contention burst is attributable to whatever the log shows in
        // the same window.
        int64_t now_us = esp_timer_get_time();
        if (now_us - underrun_log_us >= 10 * 1000 * 1000) {
            underrun_log_us = now_us;
            uint32_t v = s_vsync_n;
            uint32_t f = s_frame_complete_n;
            // The wrap callback leads the vsync ISR within a frame, so drift can
            // transiently read -1; signed math keeps that from exploding.
            int32_t drift = (int32_t)(v - f);
            if (drift - underrun_prev_drift > 0) {
                ESP_LOGW(TAG, "[scanout] vsync=%lu frame_complete=%lu underruns=%ld (%+ld/10s)",
                         (unsigned long)v, (unsigned long)f, (long)drift,
                         (long)(drift - underrun_prev_drift));
            }
            underrun_prev_drift = drift;

            // Present-side cost of the shadow lock: frames shown, how often and
            // how long the UI thread waited for a blit, and unlocked timeouts.
            uint32_t waits = s_writer_waits, wait_ms = s_writer_wait_ms, tears = s_tears;
            uint32_t presents = s_presents;
            s_writer_waits = s_writer_wait_ms = s_tears = s_presents = 0;
            if (waits || tears) {
                ESP_LOGI(TAG, "[present] %lu frames, ui waited %lux / %lums, tears=%lu (10s)",
                         (unsigned long)presents, (unsigned long)waits, (unsigned long)wait_ms,
                         (unsigned long)tears);
            }
        }
        // Cycle-time tripwire: taps during a long lv_timer_handler wait in the
        // touch queue until it returns. Pairs with the flush_cb slow-refresh
        // log to split "render slow" from "handler slow".
        int64_t t0 = esp_timer_get_time();
        if (s_redraw_screen) {
            s_redraw_screen = false;
            lv_obj_invalidate(lv_screen_active());
        }
        uint32_t delay = lv_timer_handler();
        int64_t handler_ms = (esp_timer_get_time() - t0) / 1000;
        if (handler_ms >= CYCLE_LOG_MS) {
            ESP_LOGW(TAG, "slow ui cycle: lv_timer_handler %ldms", (long)handler_ms);
        }
        if (s_ui_tick) {
            s_ui_tick();
        }
        serial_snapshot_poll();
        ota_update_poll();
        vTaskDelay(pdMS_TO_TICKS(delay < 5 ? 5 : delay > 50 ? 50 : delay));
    }
    return NULL;
}

// Every row of the shadow in its own place, for a reader that walks it straight.
// UI thread, outside a refresh.
static void straighten_shadow(void) {
    const bool locked = xSemaphoreTake(s_shadow_lock, pdMS_TO_TICKS(SHADOW_LOCK_WAIT_MS)) == pdTRUE;
    ring_straighten();
    if (locked)
        xSemaphoreGive(s_shadow_lock);
    else
        s_redraw_screen = true;
}

void lvgl_glue_set_update_screen(bool up) {
    if (up == s_quiet)
        return;
    if (up) {
        // A band kept from the last update screen is reused.
        for (int i = 0; i < 2; i++) {
            if (!s_quiet_bufs[i] && heap_caps_get_free_size(MALLOC_CAP_INTERNAL) >=
                                        QUIET_BAND_BYTES + QUIET_INTERNAL_FLOOR)
                s_quiet_bufs[i] =
                    heap_caps_calloc(1, QUIET_BAND_BYTES, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
        }
        if (!s_quiet_bufs[0] || !s_quiet_bufs[1]) {
            ESP_LOGW(TAG,
                     "update screen: no internal RAM for the band (free=%u); it shows on the "
                     "normal path and flickers while flash is written",
                     (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
            heap_caps_free(s_quiet_bufs[0]);
            heap_caps_free(s_quiet_bufs[1]);
            s_quiet_bufs[0] = s_quiet_bufs[1] = NULL;
            return;
        }
        s_quiet_next = NULL;
        straighten_shadow();
        s_quiet = true;
        // The band shows once the presenter has converted a frame of it.
        lv_obj_invalidate(lv_screen_active());
        ESP_LOGI(TAG, "update screen: the panel reads internal RAM until it ends");
        return;
    }
    s_quiet = false;
    // Two frame wraps after this, the refill has made a frame-top choice with the
    // band off: on_frame_buf_complete runs just before each frame's first refill.
    const uint32_t wraps = s_frame_complete_n;
    for (int i = 0; i < 20 && (uint32_t)(s_frame_complete_n - wraps) < 2; i++)
        vTaskDelay(pdMS_TO_TICKS(10));
    // The presenter publishes only under the shadow lock, so holding it keeps a
    // conversion from writing a buffer being freed.
    const bool locked = xSemaphoreTake(s_shadow_lock, pdMS_TO_TICKS(SHADOW_LOCK_WAIT_MS)) == pdTRUE;
    s_quiet_next = NULL;
    if (s_quiet_shown || !locked) {
        // Kept rather than free memory the panel or presenter may still read.
        ESP_LOGW(TAG, "update screen: band still in use; kept (%uB)",
                 (unsigned)(2 * QUIET_BAND_BYTES));
    } else {
        heap_caps_free(s_quiet_bufs[0]);
        heap_caps_free(s_quiet_bufs[1]);
        s_quiet_bufs[0] = s_quiet_bufs[1] = NULL;
    }
    if (locked)
        xSemaphoreGive(s_shadow_lock);
    lv_obj_invalidate(lv_screen_active());
}

bool helix_on_ui_task(void) {
    return s_ui_task == NULL || xTaskGetCurrentTaskHandle() == s_ui_task;
}

size_t lvgl_glue_ui_stack_bytes(void) {
    return UI_THREAD_STACK_BYTES;
}

const uint8_t* lvgl_glue_frame(uint32_t* w, uint32_t* h, size_t* stride) {
    *w = BOARD_LCD_H_RES;
    *h = BOARD_LCD_V_RES;
    *stride = FB_STRIDE;
    straighten_shadow();
    return s_shadow;
}

void lvgl_glue_start(void (*ui_build)(void), void (*ui_tick)(void)) {
    s_ui_build = ui_build;
    s_ui_tick = ui_tick;

    // Create the UI pthread as the FIRST sizeable heap allocation of the boot —
    // before the thread body's board_display_init/lv_init and before the net
    // task app_main spawns next. esp_pthread_set_cfg applies to the next
    // pthread_create only. Detached: runs the render loop for the process
    // lifetime, never joined.
    esp_pthread_cfg_t cfg = esp_pthread_get_default_config();
    cfg.stack_size = UI_THREAD_STACK_BYTES;
    cfg.prio = 5;
    cfg.thread_name = "ui";
    esp_err_t cfg_err = esp_pthread_set_cfg(&cfg);
    if (cfg_err != ESP_OK) {
        ESP_LOGE(TAG, "esp_pthread_set_cfg failed: %s", esp_err_to_name(cfg_err));
    }

    // Allocation gate #1 (one-shot, every boot): the UI stack must fit in
    // `largest`, or pthread_create fails with ENOMEM (errno 12). The
    // matching gate #2 (RGB bounce DMA) logs inside board_display_init.
    ESP_LOGI(TAG, "heap before pthread: free=%u largest=%u need=%u",
             heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL), UI_THREAD_STACK_BYTES);

    pthread_t ui_thread;
    int rc = pthread_create(&ui_thread, NULL, ui_thread_main, NULL);
    if (rc != 0) {
        ESP_LOGE(TAG, "ui pthread_create failed: %d — no UI", rc);
        return;
    }
    pthread_detach(ui_thread);
}
