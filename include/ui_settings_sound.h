// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file ui_settings_sound.h
 * @brief Sound settings overlay - master toggle, volume, UI sounds, theme, output device
 *
 * @pattern Overlay (lazy init)
 * @threading Main thread only
 *
 * @see AudioSettingsManager for persistence
 */

#pragma once

#include "core/static_panel_registry.h"
#include "overlay_base.h"

#include <string>

namespace helix::settings {

class SoundSettingsOverlay : public OverlayBase {
  public:
    const char* get_name() const override {
        return "Sound";
    }
    const char* xml_component() const override {
        return "settings_sound_overlay";
    }
    bool destroy_on_close() const override {
        return true;
    }

    void register_callbacks() override;
    void on_activate() override;

    //
    // Event Handlers (public for the callback table)
    //

    void handle_sounds_changed(bool enabled);
    void handle_volume_changed(int value);
    void handle_preview_sounds();
    void handle_test_tracker();
};

inline SoundSettingsOverlay& get_sound_settings_overlay() {
    return lazy_global<SoundSettingsOverlay>("SoundSettingsOverlay");
}

/// What picking sound theme @p index (of settings_sound_theme_options) does: stored,
/// switched to, and a test beep in it.
void apply_sound_theme_index(int index);
/// apply_sound_theme_index() for the theme named @p name; false, changing nothing,
/// when no theme has that name now or its file does not load.
/// @p then_play is the sound played in the new theme; nullptr plays none.
bool apply_sound_theme(const std::string& name, const char* then_play = "test_beep");
/// What picking output device @p index (of settings_audio_device_options) does; a
/// device that does not open leaves the published lists showing the one in use.
void apply_audio_device_index(int index);
/// apply_audio_device_index() for the device whose PCM name is @p pcm; false,
/// changing nothing, when no listed device has it now.
bool apply_audio_device(const std::string& pcm);

/// What turning Sounds on or off on the Sound page does: stored, and a test beep when on.
void apply_sounds_enabled(bool enabled);
/// What releasing the volume slider does: stored, and a test beep at the new level.
void commit_volume(int volume);

/// Moves the slider of the row_volume under @p root (Settings > Sound or the setup
/// wizard) to the stored volume; the readout binds settings_volume.
void select_volume_slider(lv_obj_t* root);

} // namespace helix::settings
