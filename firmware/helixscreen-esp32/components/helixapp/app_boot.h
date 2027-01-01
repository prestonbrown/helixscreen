// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// The real HelixScreen shell bring-up (Plan 4 Task 6). Replaces the Task-1
// hello-card. app_boot_ui() mirrors the desktop Application startup phases
// without SDL/CLI and leaves the navbar + resident panels live on the active
// screen; app_boot_tick() is pumped once per render-loop iteration to drain
// the Moonraker notification/timeout queues on the UI thread (the same work
// Application does in its main loop). Both run on the UI pthread created in
// app_main — the app core calls std::this_thread::get_id() (spdlog, main-thread
// detectors), which asserts on a raw FreeRTOS task, so a pthread context is
// mandatory (proven by the Plan 2 native-audit app slice).

#include "lvgl.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Record whether the touch controller came up, so app_boot_ui() can surface a
// warning when it did not. Called from the display bring-up in main/ before
// app_boot_ui() runs. The result is pushed down rather than helixapp querying
// main/touch_input.c directly: main depends on helixapp, not the reverse, and
// helixapp does not have main/ on its include path.
void app_boot_set_touch_available(bool available);

// The backlight ceiling for a boot that reads no settings (the asset-recovery screen): 40
// after a supply reset, 100 otherwise (supply_reset_guard.h). Any time, no state.
uint8_t app_boot_supply_ceiling_without_streak(void);

// The backlight ceiling, in percent, a supply-reset cap holds the panel to
// (supply_reset_guard.h).
uint8_t app_boot_supply_cap_percent(void);

// Hand down the board's backlight setter (0-100 percent), or NULL when the
// backlight did not come up. Dim, sleep and the brightness setting drive it
// through DisplayManager. Called before app_boot_ui().
void app_boot_set_backlight(void (*set_percent)(uint8_t percent));

// Hand the display's retained frame to the scroll blit (include/scroll_blit.h):
// `buf` is the full-screen frame flush_cb writes, `move_rows` scrolls the pixels of
// an area by some rows, and `claim_rows` makes rows [y1, y2] part of the refresh in
// progress, false when it cannot. A null `buf` turns the blit off.
void app_boot_set_retained_frame(uint8_t* buf, size_t stride,
                                 void (*move_rows)(const lv_area_t* area, int32_t dy),
                                 bool (*claim_rows)(int32_t y1, int32_t y2));

// Hand down the call that lets the first UI frame replace the splash
// (boot_present_gate.h). app_boot makes it once WiFi's start has returned, or at
// once in builds without the app's network. Called before app_boot_ui().
void app_boot_set_first_present_release(void (*release)(void));

// Start NVS. main/ calls it before the panel refill starts reading the
// framebuffer: NVS's start scans flash with the cache off, which the refill
// would show as repeated lines.
void app_boot_prepare_flash(void);

// Build the shell. Runs once on the UI thread before the render loop starts.
void app_boot_ui(void);

// Pump per render-loop iteration. Drains queued Moonraker notifications +
// request timeouts on the UI thread. No-op until app_boot_ui() has run.
void app_boot_tick(void);

// Print every notification since boot (the toasts the bell counts) to the
// console as "NOTE:" lines, newest first. UI thread only.
void app_boot_print_notifications(void);

#ifdef __cplusplus
}
#endif
