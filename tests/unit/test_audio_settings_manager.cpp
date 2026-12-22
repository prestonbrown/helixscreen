// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../lvgl_test_fixture.h"
#include "audio_settings_manager.h"
#include "config.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "sound_manager.h"

#include <algorithm>
#include <cstdlib>
#include <optional>
#include <string>
#include <utility>

#include "../catch_amalgamated.hpp"

using namespace helix;

TEST_CASE_METHOD(LVGLTestFixture,
                 "AudioSettingsManager setters clamp and reach the getter and subject",
                 "[audio_settings][sound][settings]") {
    Config::get_instance();
    auto& audio = AudioSettingsManager::instance();
    audio.init_subjects();

    for (bool on : {true, false, true}) {
        audio.set_sounds_enabled(on);
        CHECK(audio.get_sounds_enabled() == on);
        CHECK(lv_subject_get_int(audio.subject_sounds_enabled()) == (on ? 1 : 0));
        audio.set_ui_sounds_enabled(!on);
        CHECK(audio.get_ui_sounds_enabled() == !on);
    }
    for (auto [set, kept] : {std::pair{42, 42}, std::pair{-10, 0}, std::pair{200, 100}}) {
        CAPTURE(set);
        audio.set_volume(set);
        CHECK(audio.get_volume() == kept);
        CHECK(lv_subject_get_int(audio.subject_volume()) == kept);
    }
    for (auto mode : {CompletionAlertMode::OFF, CompletionAlertMode::ALERT,
                      CompletionAlertMode::NOTIFICATION}) {
        audio.set_completion_alert_mode(mode);
        CHECK(audio.get_completion_alert_mode() == mode);
    }
    CHECK(lv_subject_get_int(audio.subject_completion_alert()) == 1);
    audio.set_output_device("plughw:CARD=vc4hdmi1,DEV=0");
    CHECK(audio.get_output_device() == "plughw:CARD=vc4hdmi1,DEV=0");
    audio.set_output_device(""); // reset for other tests
    CHECK(audio.get_output_device().empty());

    audio.deinit_subjects();
}

// The volume slider previews on every drag tick and persists once on release.
TEST_CASE_METHOD(LVGLTestFixture, "AudioSettingsManager preview_volume does not persist",
                 "[audio_settings]") {
    Config* config = Config::get_instance();
    config->set<int>("/sounds/volume", 40);
    auto& audio = AudioSettingsManager::instance();
    audio.deinit_subjects();
    audio.init_subjects();

    CHECK(audio.preview_volume(-20) == 0);
    CHECK(audio.preview_volume(300) == 100);
    CHECK(audio.preview_volume(85) == 85);
    CHECK(audio.get_volume() == 85);
    CHECK(config->get<int>("/sounds/volume", -1) == 40);
    audio.set_volume(50);
    CHECK(config->get<int>("/sounds/volume", -1) == 50);
}

// The Sound page's Sound Theme and Output Device rows bind these subjects by name.
TEST_CASE_METHOD(LVGLTestFixture, "AudioSettingsManager publishes the lists the Sound rows bind",
                 "[audio_settings]") {
    auto& audio = AudioSettingsManager::instance();
    audio.init_subjects();
    lv_subject_t* themes_subject = lv_xml_get_subject(nullptr, "settings_sound_theme_options");
    lv_subject_t* theme_index = lv_xml_get_subject(nullptr, "settings_sound_theme");
    lv_subject_t* devices = lv_xml_get_subject(nullptr, "settings_audio_device_options");
    lv_subject_t* device_index = lv_xml_get_subject(nullptr, "settings_audio_device");
    lv_subject_t* locked = lv_xml_get_subject(nullptr, "settings_audio_device_locked");
    REQUIRE(themes_subject != nullptr);
    REQUIRE(theme_index != nullptr);
    REQUIRE(devices != nullptr);
    REQUIRE(device_index != nullptr);
    REQUIRE(locked != nullptr);

    const char* env = std::getenv("HELIX_ALSA_DEVICE");
    const std::optional<std::string> saved_env =
        env ? std::optional<std::string>(env) : std::nullopt;
    setenv("HELIX_ALSA_DEVICE", "hw:1,0", 1);
    audio.refresh_sound_lists();
    const int locked_by_env = lv_subject_get_int(locked);
    unsetenv("HELIX_ALSA_DEVICE");
    audio.refresh_sound_lists();
    const int locked_without_env = lv_subject_get_int(locked);
    if (saved_env) {
        setenv("HELIX_ALSA_DEVICE", saved_env->c_str(), 1);
    }

    const auto themes = SoundManager::instance().get_available_themes();
    REQUIRE_FALSE(themes.empty());
    std::string expected;
    for (const auto& theme : themes) {
        expected += (expected.empty() ? "" : "\n") + theme;
    }
    CHECK(std::string(lv_subject_get_string(themes_subject)) == expected);
    const auto current = std::find(themes.begin(), themes.end(), audio.get_sound_theme());
    REQUIRE(current != themes.end());
    CHECK(lv_subject_get_int(theme_index) == static_cast<int>(current - themes.begin()));
    CHECK(locked_by_env == 1);
    CHECK(locked_without_env == 0);

    audio.deinit_subjects();
}
