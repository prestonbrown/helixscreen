// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_volume_hud.h"

#include "ui_utils.h"

#include "audio_settings_manager.h"
#include "display_settings_manager.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "sound_manager.h"
#include "volume_keys.h"

#include <spdlog/spdlog.h>

namespace helix::ui {

VolumeHud& VolumeHud::instance() {
    static VolumeHud hud;
    return hud;
}

void VolumeHud::ensure_created() {
    if (hud_) {
        return;
    }
    hud_ = static_cast<lv_obj_t*>(lv_xml_create(lv_layer_top(), "volume_hud", nullptr));
    if (!hud_) {
        spdlog::error("[VolumeHud] Failed to create volume_hud component");
    }
}

void VolumeHud::step(int direction) {
    if (direction == 0) {
        return;
    }
    auto& audio = AudioSettingsManager::instance();
    const int before = audio.get_volume();
    if (!idle_timer_) {
        saved_level_ = before;
    }
    const int after = audio.preview_volume(volume_keys::stepped_volume(before, direction));
    spdlog::debug("[VolumeHud] Volume key {}: {} -> {}", direction > 0 ? "up" : "down", before,
                  after);

    // A key read outside LVGL's input never reaches its activity clock; adjusting
    // the volume is using the screen.
    lv_display_trigger_activity(nullptr);

    // The tap is the feedback: it plays at the level just set, so a press at the
    // bottom of the range is silent, the way a muted speaker is.
    SoundManager::instance().play("button_tap");

    ensure_created();
    if (hud_) {
        // A press during the fade brings the HUD straight back.
        lv_anim_delete(hud_, nullptr);
        lv_obj_set_style_opa(hud_, LV_OPA_COVER, 0); // DECLARATIVE_OK: ends the fade animation
        lv_obj_move_to_index(hud_, -1);
    }

    if (idle_timer_) {
        lv_timer_reset(idle_timer_.get());
        return;
    }
    lv_timer_t* timer =
        lv_timer_create([](lv_timer_t*) { VolumeHud::instance().on_idle(); }, kIdleMs, nullptr);
    lv_timer_set_repeat_count(timer, 1);
    idle_timer_.reset(timer);
}

void VolumeHud::key_event(int direction, int value) {
    if (direction == 0) {
        return;
    }
    const helix::WakeTouchLatch::Sample sample =
        wake_latch_.filter({value != 0, 0, 0}, lv_tick_get(),
                           [this](int32_t, int32_t) { return wakes_display_ && wakes_display_(); });
    if (sample.pressed) {
        step(direction);
    }
}

void VolumeHud::set_wake_check(std::function<bool()> wakes_display) {
    wakes_display_ = std::move(wakes_display);
}

void VolumeHud::persist() {
    auto& audio = AudioSettingsManager::instance();
    const int level = audio.get_volume();
    if (level == saved_level_) {
        spdlog::debug("[VolumeHud] Volume back at the saved {}%; nothing to save", level);
        return;
    }
    audio.set_volume(level);
    saved_level_ = level;
    spdlog::info("[VolumeHud] Volume set to {}%", level);
}

void VolumeHud::flush() {
    if (!idle_timer_) {
        return;
    }
    idle_timer_.reset();
    persist();
    hide_now();
}

void VolumeHud::on_idle() {
    // A one-shot timer deletes itself after this callback returns.
    idle_timer_.release();

    persist();

    if (!hud_ || !DisplaySettingsManager::instance().get_animations_enabled()) {
        hide_now();
        return;
    }
    lv_anim_t fade;
    lv_anim_init(&fade);
    lv_anim_set_var(&fade, static_cast<lv_obj_t*>(hud_));
    lv_anim_set_values(&fade, LV_OPA_COVER, LV_OPA_TRANSP);
    lv_anim_set_duration(&fade, kFadeMs);
    lv_anim_set_path_cb(&fade, lv_anim_path_ease_in);
    lv_anim_set_exec_cb(&fade, [](void* obj, int32_t value) {
        lv_obj_set_style_opa(static_cast<lv_obj_t*>(obj), static_cast<lv_opa_t>(value), 0);
    });
    lv_anim_set_completed_cb(&fade, [](lv_anim_t*) { VolumeHud::instance().hide_now(); });
    lv_anim_start(&fade);
}

bool VolumeHud::is_showing() const {
    return static_cast<lv_obj_t*>(hud_) != nullptr;
}

void VolumeHud::hide_now() {
    lv_obj_t* hud = hud_;
    hud_.reset();
    if (hud) {
        safe_delete_deferred_raw(hud);
    }
}

} // namespace helix::ui
