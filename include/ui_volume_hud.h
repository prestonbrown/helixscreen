// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "ui_widget_ref.h"

#include "core/timer_guard.h"

#include <cstdint>
#include <lvgl.h>

namespace helix::ui {

/**
 * @brief Hardware volume keys: steps the master volume and shows the volume HUD
 *
 * Every volume-key source (the evdev reader on Linux framebuffer builds, the SDL
 * shortcuts on desktop, `ctl demo volume-up`) calls step(). The volume changes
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

    /// Whether the HUD is on screen (including while it fades).
    [[nodiscard]] bool is_showing() const;

  private:
    VolumeHud() = default;

    void ensure_created();
    void on_idle();
    void hide_now();

    WidgetRef hud_;
    LvglTimerGuard idle_timer_;
};

} // namespace helix::ui
