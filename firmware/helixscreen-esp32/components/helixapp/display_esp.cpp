// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
//
// The firmware's DisplayManager: the board bring-up in main/ creates the LVGL display
// and the GT911 pointer, and this adopts them with the LEDC backlight, so dim, sleep and
// touch-to-wake run the shared DisplaySleepController (display_manager_sleep.cpp). The
// desktop's display_manager.cpp, with its SDL/DRM/fbdev backends and init(), is not
// compiled here.

#include "display_esp.h"

#include "ui_lock_reason.h"

#include "app_boot.h"
#include "cfg_erase_ahead.h"
#include "config.h"
#include "display_manager.h"
#include "helix_psram_attr.h"
#include "image_cache_env.h"
#include "ledc_backlight.h"

#include <spdlog/spdlog.h>

#include <memory>
#include <new>

namespace {

helix::BoardBacklightFn s_board_backlight = nullptr;

// Built in place on first use and never destroyed: the firmware has no shutdown.
alignas(DisplayManager) HELIX_PSRAM_BSS uint8_t s_display_storage[sizeof(DisplayManager)];

lv_indev_t* first_pointer() {
    for (lv_indev_t* indev = lv_indev_get_next(nullptr); indev; indev = lv_indev_get_next(indev)) {
        if (lv_indev_get_type(indev) == LV_INDEV_TYPE_POINTER) {
            return indev;
        }
    }
    return nullptr;
}

} // namespace

extern "C" void app_boot_set_backlight(void (*set_percent)(uint8_t percent)) {
    s_board_backlight = set_percent;
}

// The K-Touch has no screen server, so no remote viewer holds the display awake.
DisplayManager::DisplayManager()
    : m_sleep(helix::DisplaySleepHost{m_backend,
                                      m_backlight,
                                      m_display,
                                      m_shutting_down,
                                      [] { cancel_pointer_presses(); },
                                      [this](lv_display_flush_cb_t cb) { restore_flush_cb(cb); },
                                      {},
                                      m_settle_for_wake_frame}) {}

DisplayManager::~DisplayManager() = default;

void DisplayManager::adopt_board_display(lv_display_t* display, lv_indev_t* pointer,
                                         std::unique_ptr<BacklightBackend> backlight) {
    m_display = display;
    m_pointer = pointer;
    m_backlight = std::move(backlight);
    spdlog::info("[DisplayManager] Board display adopted: backlight {} (available: {}), "
                 "touch {}",
                 m_backlight->name(), m_backlight->is_available(), m_pointer ? "yes" : "no");

    // No panel blank or power-off on this board: sleep is the software overlay with the
    // backlight at 0.
    m_sleep.configure(read_idle_config(*helix::Config::get_instance()));
    install_sleep_aware_input_wrapper();
    helix::ui::explain_locked_taps(m_pointer);
    m_initialized = true;
    set_active_instance(this);
}

namespace helix::esp {

void start_display_manager(int max_brightness_pct) {
    auto* dm = new (s_display_storage) DisplayManager();
    dm->adopt_board_display(lv_display_get_default(), first_pointer(),
                            std::make_unique<LedcBacklight>(s_board_backlight, max_brightness_pct));
    if (!dm->pointer_input()) {
        spdlog::warn("[DisplayManager] No touch input: dim and sleep stay off, since nothing "
                     "could wake the panel");
    }
    helix::esp::start_cfg_erase_ahead(*dm);
}

void tick_display_sleep() {
    // A display-only panel (the touch probe failed) stays lit: nothing can wake it.
    DisplayManager* dm = DisplayManager::instance();
    if (dm && dm->pointer_input()) {
        dm->check_display_sleep();
    }
}

} // namespace helix::esp
