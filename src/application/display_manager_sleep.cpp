// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
/**
 * @file display_manager_sleep.cpp
 * @brief DisplayManager's idle half: the instance, the sleep forwarders, the backlight
 *        and the sleep-aware pointer wrapper
 *
 * Every build compiles this file, the ESP32 firmware included, so dim, sleep and
 * touch-to-wake run the same DisplaySleepController everywhere. display_manager.cpp holds
 * the display backends and init(), which the firmware replaces with
 * DisplayManager::adopt_board_display().
 *
 * @threading Main thread only
 */

#include "ui_key_nav.h"
#include "ui_tap_audit.h"

#include "config.h"
#include "display_manager.h"
#include "display_settings_manager.h"
#include "display_wake_request.h"

#include <spdlog/spdlog.h>

#include <algorithm>

#ifdef HELIX_DISPLAY_SDL
#include <SDL.h>
#else
#include <time.h>
#endif

using namespace helix;

// Static instance pointer for global access (e.g., from print_completion)
static DisplayManager* s_instance = nullptr;

DisplayManager* DisplayManager::instance() {
    return s_instance;
}

void DisplayManager::set_active_instance(DisplayManager* dm) {
    s_instance = dm;
    if (dm) {
        helix::set_display_wake_handler([] {
            if (DisplayManager* active = instance()) {
                active->wake_display();
            }
        });
    } else {
        helix::set_display_wake_handler(nullptr);
    }
}

uint32_t DisplayManager::get_ticks() {
#ifdef HELIX_DISPLAY_SDL
    return SDL_GetTicks();
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<uint32_t>(ts.tv_sec * 1000 + ts.tv_nsec / 1000000);
#endif
}

void DisplayManager::restore_flush_cb(lv_display_flush_cb_t flush_cb) {
    if (!m_display || !flush_cb) {
        return;
    }
    lv_display_set_flush_cb(m_display, flush_cb);
    if (m_backend) {
        m_backend->request_full_upload();
    }
}

// Display sleep forwarders

void DisplayManager::check_display_sleep() {
    // Called right after the loop applies notifications, outside any batch.
    m_sleep.finish_owed_wake_frame();
    m_sleep.tick();
}

void DisplayManager::wake_display() {
    m_sleep.wake();
}

void DisplayManager::ensure_display_on() {
    m_sleep.ensure_on();
}

void DisplayManager::set_dim_timeout(int seconds) {
    m_sleep.set_dim_timeout(seconds);
}

void DisplayManager::restore_display_on_shutdown() {
    m_sleep.restore_on_shutdown();
}

void DisplayManager::hold_flush_for_power_off() {
    m_sleep.hold_flush_for_power_off();
}

void DisplayManager::set_backlight_brightness(int percent) {
    percent = std::clamp(percent, 0, 100);
    if (m_backlight) {
        m_backlight->set_brightness(percent);
    }
}

bool DisplayManager::has_backlight_control() const {
    return m_backlight && m_backlight->is_available();
}

bool DisplayManager::has_dimming_control() const {
    return m_backlight && m_backlight->supports_dimming();
}

// Wake-touch press cancel

void DisplayManager::cancel_pointer_presses() {
    // A pointer whose read callback is not wrapped (SDL's mouse, which Android's touch also
    // arrives through) has already handed the wake touch to LVGL. lv_indev_reset() drops
    // that press's target, long-press clock and scroll, and lv_indev_wait_release() keeps
    // LVGL from re-pressing, scrolling or clicking anything until the finger lifts.
    // A wrapped pointer reports the wake touch as released, so only the reset applies.
    lv_indev_t* indev = lv_indev_get_next(nullptr);
    while (indev) {
        if (lv_indev_get_type(indev) == LV_INDEV_TYPE_POINTER) {
            if (lv_indev_get_state(indev) == LV_INDEV_STATE_PRESSED) {
                lv_indev_wait_release(indev);
            }
            lv_indev_reset(indev, nullptr);
        }
        indev = lv_indev_get_next(indev);
    }
}

// Sleep-Aware Input Wrapper

void DisplayManager::sleep_aware_read_cb(lv_indev_t* indev, lv_indev_data_t* data) {
    auto* dm = DisplayManager::instance();
    if (!dm) {
        return;
    }

    // Call original callback first (may be evdev, libinput, or calibrated wrapper)
    if (dm->m_original_pointer_read_cb) {
        dm->m_original_pointer_read_cb(indev, data);
    }

    // A press while asleep, dimmed or under a screensaver wakes the display, and LVGL sees
    // that touch as released until the finger lifts.
    const bool was_swallowing = dm->m_wake_latch.swallowing();
    const helix::WakeTouchLatch::Sample out = dm->m_wake_latch.filter(
        {data->state == LV_INDEV_STATE_PRESSED, data->point.x, data->point.y}, lv_tick_get(),
        [dm](int32_t x, int32_t y) { return dm->m_sleep.note_press(x, y); });
    data->state = out.pressed ? LV_INDEV_STATE_PRESSED : LV_INDEV_STATE_RELEASED;
    data->point.x = out.x;
    data->point.y = out.y;
    if (was_swallowing && !dm->m_wake_latch.swallowing()) {
        spdlog::info("[DisplayManager] Wake touch released; input resumes");
    }
    if (!was_swallowing && dm->m_wake_latch.swallowing()) {
        // A wake touch is still a touch: the key focus ring hides as for any other.
        helix::ui::KeyNavigator::instance().pointer_input();
    }

    // After the wake handling, so a suppressed press can never cost a wake request.
    dm->m_scroll_guard.filter(data->state, data->point, lv_tick_get());
    helix::tap_audit::on_pointer_sample(indev, data->state == LV_INDEV_STATE_PRESSED, data->point);
}

void DisplayManager::install_sleep_aware_input_wrapper() {
    if (!m_pointer) {
        return;
    }

    // Save original read callback
    m_original_pointer_read_cb = lv_indev_get_read_cb(m_pointer);
    if (!m_original_pointer_read_cb) {
        spdlog::warn("[DisplayManager] No read callback on pointer device, sleep-aware wrapper not "
                     "installed");
        return;
    }

    // Install our wrapper
    lv_indev_set_read_cb(m_pointer, sleep_aware_read_cb);
    spdlog::debug("[DisplayManager] Sleep-aware input wrapper installed");
}

DisplaySleepConfig DisplayManager::read_idle_config(helix::Config& cfg) {
    DisplaySleepConfig sleep_config;
    sleep_config.dim_timeout_sec =
        cfg.get<int>("/display/dim_sec", DisplaySettingsManager::kDefaultDimSec);
    sleep_config.dim_brightness_percent =
        std::clamp(cfg.get<int>("/display/dim_brightness", 30), 1, 100);
    spdlog::debug("[DisplayManager] Display dim: {}s timeout, {}% brightness",
                  sleep_config.dim_timeout_sec, sleep_config.dim_brightness_percent);

    // Whether to power off the backlight during display sleep.
    // Default true (most platforms). Set to false on platforms where backlight
    // power-off prevents wake-on-touch (e.g. AD5X). When false, the software
    // overlay makes the screen appear off while the backlight stays powered.
    sleep_config.sleep_backlight_off = cfg.get<bool>("/display/sleep_backlight_off", true);
    if (!sleep_config.sleep_backlight_off) {
        spdlog::info("[DisplayManager] Backlight will stay on during sleep (config override)");
    }
    // The idle tick runs on the live LVGL loop here; helix::select_sleep_fade decides per
    // board and animation setting whether sleep and wake actually fade.
    sleep_config.fade_enabled = true;
    return sleep_config;
}
