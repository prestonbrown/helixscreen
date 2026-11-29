// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
//
// A settings save programs a fresh littlefs block, and erasing that block first turns
// the flash cache off for about 30 ms. The RGB panel's bounce buffers refill from the
// PSRAM framebuffer through that cache, so each erase while the screen shows rolls the
// picture for a frame. Erased while the display sleeps, a free block reads all 0xFF and
// the save skips its erase (components/esp_littlefs, littlefs_esp_part_erase).

#include "cfg_erase_ahead.h"

#include "core/timer_guard.h"
#include "display_manager.h"
#include "esp_littlefs.h"

#include <spdlog/spdlog.h>

#include <lvgl.h>

namespace {

constexpr char kCfgLabel[] = "cfg";
// One erase per tick, so a touch that wakes the panel waits behind at most one erase.
constexpr uint32_t kEraseTickMs = 100;

lv_timer_t* s_timer = nullptr;
bool s_gc_done = false;

void stop() {
    helix::ui::lv_timer_cancel_safe(s_timer);
    s_timer = nullptr;
}

void tick(lv_timer_t*) {
    // Compaction first: it may free blocks, and the erases it costs belong here too.
    if (!s_gc_done) {
        s_gc_done = true;
        if (esp_littlefs_gc(kCfgLabel) != ESP_OK) {
            spdlog::warn("[cfg] metadata compaction while asleep failed");
        }
        return;
    }
    size_t remaining = 0;
    const esp_err_t err = esp_littlefs_erase_ahead(kCfgLabel, 1, &remaining);
    if (err != ESP_OK) {
        spdlog::warn("[cfg] erase-ahead stopped: {}", static_cast<int>(err));
        stop();
        return;
    }
    if (remaining == 0) {
        spdlog::info("[cfg] every free settings block is erased");
        stop();
        return;
    }
}

} // namespace

namespace helix::esp {

void start_cfg_erase_ahead(DisplayManager& display) {
    display.register_sleep_callback([](bool sleeping) {
        stop();
        if (sleeping) {
            s_gc_done = false;
            s_timer = lv_timer_create(tick, kEraseTickMs, nullptr);
        }
    });
}

} // namespace helix::esp
