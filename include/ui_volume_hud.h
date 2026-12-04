// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "ui_widget_ref.h"

#include "core/timer_guard.h"
#include "wake_touch_latch.h"

#include <cstdint>
#include <functional>
#include <lvgl.h>

namespace helix::ui {

/**
 * @brief Hardware volume keys: steps the master volume and shows the volume HUD
 *
 * The key sources (the evdev reader on Linux framebuffer builds, the SDL shortcuts
 * on desktop) call key_event(); `ctl demo volume-up` calls step(). The volume changes
 * live through AudioSettingsManager::preview_volume() and the tap plays at the new
 * level; settings.json is written once, kIdleMs after the last press, when the HUD
 * fades out. The HUD (volume_hud.xml) is built on lv_layer_top for each showing,
 * so it picks up the current theme, and takes no input.
 *
 * Main thread only.
 */
class VolumeHud {
  public:
    static VolumeHud& instance();

    VolumeHud(const VolumeHud&) = delete;
    VolumeHud& operator=(const VolumeHud&) = delete;

    /// How long the HUD stays after the last press before the volume persists
    /// and the HUD fades.
    static constexpr uint32_t kIdleMs = 1500;
    static constexpr uint32_t kFadeMs = 250;

    /// One press: @p direction +1 steps the volume up, -1 down, 0 does nothing.
    void step(int direction);

    /**
     * @brief One volume key event: @p value 1 press, 2 auto-repeat, 0 release
     *
     * A press or repeat steps, unless the press wakes the display: like a wake
     * touch, that key is swallowed until it is released (helix::WakeTouchLatch),
     * so a press on a dark screen shows the screen and changes nothing.
     */
    void key_event(int direction, int value);

    /// Asked on a key press: true means the press woke the display. Unset, the
    /// display is taken as awake.
    void set_wake_check(std::function<bool()> wakes_display);

    /// Saves a level a press changed whose idle timer has not run yet (shutdown).
    void flush();

    /// Whether the HUD is on screen (including while it fades).
    [[nodiscard]] bool is_showing() const;

  private:
    VolumeHud() = default;

    void ensure_created();
    void on_idle();
    void hide_now();

    void persist();

    WidgetRef hud_;
    LvglTimerGuard idle_timer_;
    std::function<bool()> wakes_display_;
    helix::WakeTouchLatch wake_latch_;
    /// The saved level when the current run of presses began.
    int saved_level_ = 0;
};

} // namespace helix::ui
