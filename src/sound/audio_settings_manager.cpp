// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "audio_settings_manager.h"

#include "alsa_device_enum.h"
#include "config.h"
#include "core/data_root_resolver.h"
#include "core/static_subject_registry.h"
#include "device_display_name.h"
#include "helix_fs.h"
#include "lvgl.h"
#include "sound_manager.h"
#include "spdlog/spdlog.h"
#include "translation_loader.h"

#include <algorithm>
#include <cstdlib>
#include <iterator>
#include <utility>

using namespace helix;

using settings::Scope;
// Row order is AudioSettingsManager::Key.
static constexpr settings::PersistedSetting kAudioSettings[] = {
    {"settings_sounds_enabled", "/sounds_enabled", Scope::Global, true, 0, 0, 1, "sounds_enabled"},
    {"settings_ui_sounds_enabled", "/ui_sounds_enabled", Scope::Global, true, 1, 0, 1,
     "ui_sounds_enabled"},
    {"settings_volume", "/sounds/volume", Scope::Global, false, 80, 0, 100, "volume"},
    // CompletionAlertMode: 0=Off, 1=Notification, 2=Alert
    {"settings_completion_alert", "/completion_alert", Scope::Global, false, 2, 0, 2,
     "completion_alert"},
};

// Theme names that are not shipped, each with the shipped theme that stands in for it.
static constexpr std::pair<const char*, const char*> kReplacedThemes[] = {
    {"crocketts_theme", "midnight_toolpath"},
    {"miami_vice", "glass"},
};

AudioSettingsManager& AudioSettingsManager::instance() {
    static AudioSettingsManager instance;
    return instance;
}

settings::TableView AudioSettingsManager::persisted_table() {
    return {kAudioSettings, std::size(kAudioSettings)};
}

AudioSettingsManager::AudioSettingsManager() : settings_(kAudioSettings) {
    spdlog::trace("[AudioSettingsManager] Constructor");
}

void AudioSettingsManager::init_subjects() {
    if (subjects_initialized_) {
        spdlog::debug("[AudioSettingsManager] Subjects already initialized, skipping");
        return;
    }

    spdlog::debug("[AudioSettingsManager] Initializing subjects");

    settings_.init(subjects_);

    // Whether an ALSA backend with device selection is active, and whether the
    // backend plays music (0/1). Seeded to 0 here because SoundManager has not
    // picked its backend yet at subject-init time; refresh_backend_subjects()
    // sets the real values once it has.
    UI_MANAGED_SUBJECT_INT(audio_device_available_subject_, 0, "settings_audio_device_available",
                           subjects_);
    UI_MANAGED_SUBJECT_INT(music_available_subject_, 0, "settings_music_available", subjects_);
    // Filled by refresh_sound_lists() once SoundManager knows its themes and backend.
    UI_MANAGED_SUBJECT_STRING(sound_theme_options_subject_, sound_theme_options_buf_, "",
                              "settings_sound_theme_options", subjects_);
    UI_MANAGED_SUBJECT_INT(sound_theme_index_subject_, 0, "settings_sound_theme", subjects_);
    UI_MANAGED_SUBJECT_STRING(audio_device_options_subject_, audio_device_options_buf_, "",
                              "settings_audio_device_options", subjects_);
    UI_MANAGED_SUBJECT_INT(audio_device_index_subject_, 0, "settings_audio_device", subjects_);
    UI_MANAGED_SUBJECT_INT(audio_device_locked_subject_, 0, "settings_audio_device_locked",
                           subjects_);

    subjects_initialized_ = true;

    StaticSubjectRegistry::instance().register_deinit(
        "AudioSettingsManager", []() { AudioSettingsManager::instance().deinit_subjects(); });

    spdlog::debug("[AudioSettingsManager] Subjects initialized");
}

void AudioSettingsManager::reload_from_config() {
    if (subjects_initialized_) {
        settings_.reload();
    }
}

void AudioSettingsManager::deinit_subjects() {
    if (!subjects_initialized_) {
        return;
    }

    spdlog::trace("[AudioSettingsManager] Deinitializing subjects");
    subjects_.deinit_all();
    subjects_initialized_ = false;
    spdlog::trace("[AudioSettingsManager] Subjects deinitialized");
}

// GETTERS / SETTERS

float AudioSettingsManager::get_volume_scaled() const {
    float normalized = static_cast<float>(get_volume()) / 100.0f;
    return normalized * normalized; // Quadratic curve for perceptual loudness
}

int AudioSettingsManager::preview_volume(int volume) {
    volume = std::clamp(volume, 0, 100);
    // Debug, not info: a drag emits one of these per tick.
    spdlog::debug("[AudioSettingsManager] preview_volume({})", volume);

    lv_subject_set_int(settings_.subject(Key::Volume), volume);
    return volume;
}

std::string AudioSettingsManager::get_sound_theme() const {
    Config* config = Config::get_instance();
    std::string name = config->get<std::string>("/sound_theme", "default");

    // A saved choice of a theme that is not shipped moves to its replacement,
    // unless the user has a theme of their own under that name.
    for (const auto& [unshipped, replacement] : kReplacedThemes) {
        if (name == unshipped &&
            !helix::fs::exists(helix::writable_path("sounds/" + name + ".json"))) {
            spdlog::info("[AudioSettingsManager] Sound theme '{}' is now '{}'", name, replacement);
            config->set<std::string>("/sound_theme", replacement);
            config->save();
            return replacement;
        }
    }
    return name;
}

void AudioSettingsManager::set_sound_theme(const std::string& name) {
    spdlog::info("[AudioSettingsManager] set_sound_theme('{}')", name);

    Config* config = Config::get_instance();
    config->set<std::string>("/sound_theme", name);
    config->save();
}

std::string AudioSettingsManager::get_output_device() const {
    Config* config = Config::get_instance();
    return config->get<std::string>("/sound/output_device", "");
}

std::string AudioSettingsManager::get_pwm_channel() const {
    Config* config = Config::get_instance();
    return config->get<std::string>("/sound/pwm_channel", "");
}

void AudioSettingsManager::set_output_device(const std::string& pcm) {
    spdlog::info("[AudioSettingsManager] set_output_device('{}')", pcm);

    Config* config = Config::get_instance();
    config->set<std::string>("/sound/output_device", pcm);
    config->save();
}

std::string AudioSettingsManager::sound_theme_label(const std::string& name) {
    return name == "default" ? lv_tr("Default") : helix::prettify_name(name);
}

void AudioSettingsManager::on_language_changed() {
    if (subjects_initialized_ && *lv_subject_get_string(&sound_theme_options_subject_)) {
        refresh_sound_lists();
    }
}

void AudioSettingsManager::refresh_sound_lists() {
    if (!subjects_initialized_) {
        return;
    }
    const auto themes = SoundManager::instance().get_available_themes();
    const std::string current_theme = get_sound_theme();
    std::string options;
    int selected = 0;
    for (size_t i = 0; i < themes.size(); ++i) {
        options += (i ? "\n" : "") + sound_theme_label(themes[i]);
        if (themes[i] == current_theme) {
            selected = static_cast<int>(i);
        }
    }
    // An unchanged list is left alone: setting it re-fills every bound dropdown.
    if (options != lv_subject_get_string(&sound_theme_options_subject_)) {
        lv_subject_set_string(&sound_theme_options_subject_, options.c_str());
    }
    lv_subject_set_int(&sound_theme_index_subject_, selected);
    // A dropdown keeps a pick that did not apply until the index is pushed again.
    lv_subject_notify(&sound_theme_index_subject_);

    options.clear();
    selected = 0;
    if (SoundManager::instance().has_alsa_backend()) {
        const auto devices = helix::audio::list();
        const std::string current = helix::audio::resolve_alsa_device();
        for (size_t i = 0; i < devices.size(); ++i) {
            options += (i ? "\n" : "") + devices[i].label;
            if (devices[i].pcm == current) {
                selected = static_cast<int>(i);
            }
        }
    }
    if (options != lv_subject_get_string(&audio_device_options_subject_)) {
        lv_subject_set_string(&audio_device_options_subject_, options.c_str());
    }
    lv_subject_set_int(&audio_device_index_subject_, selected);
    const char* pinned = std::getenv("HELIX_ALSA_DEVICE");
    lv_subject_set_int(&audio_device_locked_subject_, pinned && pinned[0] != '\0' ? 1 : 0);
}

void AudioSettingsManager::refresh_backend_subjects() {
    if (!subjects_initialized_)
        return;
    auto& sm = SoundManager::instance();
    const int device = sm.has_alsa_backend() ? 1 : 0;
#ifdef HELIX_HAS_TRACKER
    const int music = sm.can_play_music() ? 1 : 0;
#else
    const int music = 0; // the tracker is the only music player, and it is not built
#endif
    spdlog::debug("[AudioSettingsManager] audio_device_available={} music_available={}", device,
                  music);
    lv_subject_set_int(&audio_device_available_subject_, device);
    lv_subject_set_int(&music_available_subject_, music);
}
