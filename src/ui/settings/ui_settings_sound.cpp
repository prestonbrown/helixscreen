// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_settings_sound.h"

#include "ui_callback_helpers.h"
#include "ui_sound_preview_overlay.h"
#include "ui_toast_manager.h"

#include "alsa_device_enum.h"
#include "audio_settings_manager.h"
#include "sound_manager.h"
#include "ui/ui_widget_helpers.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <cstdlib>
#include <string>

namespace helix::settings {

using helix::ui::event_checked;
using helix::ui::event_selected;
using helix::ui::find_required;

namespace {

int event_slider_value(lv_event_t* e) {
    return lv_slider_get_value(lv_event_get_current_target_obj(e));
}

} // namespace

void SoundSettingsOverlay::register_callbacks() {
    register_xml_callbacks({
        {"on_sounds_changed",
         [](lv_event_t* e) {
             get_sound_settings_overlay().handle_sounds_changed(event_checked(e));
         }},
        {"on_volume_changed",
         [](lv_event_t* e) {
             get_sound_settings_overlay().handle_volume_changed(event_slider_value(e));
         }},
        {"on_volume_commit", [](lv_event_t* e) { commit_volume(event_slider_value(e)); }},
        {"on_ui_sounds_changed",
         [](lv_event_t* e) {
             AudioSettingsManager::instance().set_ui_sounds_enabled(event_checked(e));
         }},
        {"on_sound_theme_changed",
         [](lv_event_t* e) { apply_sound_theme_index(event_selected(e)); }},
        {"on_audio_device_changed",
         [](lv_event_t* e) { apply_audio_device_index(event_selected(e)); }},
        {"on_preview_sounds",
         [](lv_event_t*) { get_sound_settings_overlay().handle_preview_sounds(); }},
        {"on_test_tracker",
         [](lv_event_t*) { get_sound_settings_overlay().handle_test_tracker(); }},
    });
}

void SoundSettingsOverlay::on_activate() {
    OverlayBase::on_activate();

    select_volume_slider(overlay_root_);
    // Themes and output devices can change while the app runs.
    AudioSettingsManager::instance().refresh_sound_lists();
}

// INIT METHODS

// The slider takes its static XML value at construction, so the persisted
// volume is pushed on every open.
void select_volume_slider(lv_obj_t* root) {
    lv_obj_t* row = find_required(root, "row_volume", "SoundSettings");
    if (lv_obj_t* slider = row ? find_required(row, "slider", "SoundSettings") : nullptr) {
        lv_slider_set_value(slider, AudioSettingsManager::instance().get_volume(), LV_ANIM_OFF);
    }
}

// EVENT HANDLERS

namespace {

void open_output_device(const helix::audio::AudioOutputDevice& device) {
    const std::string& pcm = device.pcm;
    spdlog::info("[SoundSettings] Output device changed: {} ({})", device.label, pcm);
    if (!SoundManager::instance().set_output_device(pcm)) {
        // Device failed (or fell back): the published list shows what is actually open.
        spdlog::warn("[SoundSettings] Output device '{}' did not apply", pcm);
    }
    AudioSettingsManager::instance().refresh_sound_lists();
}

bool switch_sound_theme(const std::string& theme_name, const char* then_play) {
    if (!SoundManager::instance().set_theme(theme_name)) {
        ToastManager::instance().show(ToastSeverity::ERROR,
                                      lv_tr("Could not load this sound theme"));
        return false;
    }
    AudioSettingsManager::instance().set_sound_theme(theme_name);
    if (then_play) {
        SoundManager::instance().play(then_play);
    }
    return true;
}

} // namespace

void apply_audio_device_index(int index) {
    auto devices = helix::audio::list();
    if (index < 0 || index >= static_cast<int>(devices.size())) {
        spdlog::warn("[SoundSettings] Output device index {} out of range ({})", index,
                     devices.size());
        return;
    }
    open_output_device(devices[static_cast<size_t>(index)]);
}

bool apply_audio_device(const std::string& pcm) {
    for (const auto& device : helix::audio::list()) {
        if (device.pcm == pcm) {
            open_output_device(device);
            return true;
        }
    }
    spdlog::warn("[SoundSettings] Output device '{}' is no longer listed", pcm);
    return false;
}

void apply_sounds_enabled(bool enabled) {
    AudioSettingsManager::instance().set_sounds_enabled(enabled);
    if (enabled) {
        SoundManager::instance().play_test_beep();
    }
}

void commit_volume(int volume) {
    AudioSettingsManager::instance().set_volume(volume);
    SoundManager::instance().play_test_beep();
}

void SoundSettingsOverlay::handle_sounds_changed(bool enabled) {
    apply_sounds_enabled(enabled);
}

void SoundSettingsOverlay::handle_volume_changed(int value) {
    // Per drag tick: the subject only, which the readout binds. The commit
    // callback persists.
    AudioSettingsManager::instance().preview_volume(value);
}

void apply_sound_theme_index(int index) {
    auto themes = SoundManager::instance().get_available_themes();
    if (index >= 0 && index < static_cast<int>(themes.size())) {
        const auto& theme_name = themes[index];
        spdlog::info("[SoundSettings] Sound theme changed: {} (index {})", theme_name, index);
        switch_sound_theme(theme_name, "test_beep");
    } else {
        spdlog::warn("[SoundSettings] Sound theme index {} out of range ({})", index,
                     themes.size());
    }
    AudioSettingsManager::instance().refresh_sound_lists();
}

bool apply_sound_theme(const std::string& name, const char* then_play) {
    const auto themes = SoundManager::instance().get_available_themes();
    if (std::find(themes.begin(), themes.end(), name) == themes.end()) {
        spdlog::warn("[SoundSettings] Sound theme '{}' is no longer available", name);
        return false;
    }
    spdlog::info("[SoundSettings] Sound theme changed: {}", name);
    const bool switched = switch_sound_theme(name, then_play);
    AudioSettingsManager::instance().refresh_sound_lists();
    return switched;
}

void SoundSettingsOverlay::handle_preview_sounds() {
    get_sound_preview_overlay().show(parent_screen_);
}

void SoundSettingsOverlay::handle_test_tracker() {
#ifdef HELIX_HAS_TRACKER
    auto& sm = SoundManager::instance();
    if (sm.is_tracker_playing()) {
        spdlog::info("[{}] Stopping tracker playback", get_name());
        sm.stop_tracker();
    } else {
        spdlog::info("[{}] Starting tracker playback: midnight_toolpath.mod", get_name());
        sm.play_file("assets/sounds/midnight_toolpath.mod");
    }
#else
    spdlog::warn("[{}] Tracker playback not available (HELIX_HAS_TRACKER not defined)", get_name());
#endif
}

} // namespace helix::settings
