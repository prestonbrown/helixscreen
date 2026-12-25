// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../lvgl_test_fixture.h"
#include "../test_helpers/scoped_env.h"
#include "../test_helpers/unique_temp_dir.h"
#include "audio_settings_manager.h"
#include "config.h"
#include "device_display_name.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "json_utils.h"
#include "sound_manager.h"

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using namespace helix;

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
        expected += (expected.empty() ? "" : "\n") + prettify_name(theme);
    }
    CHECK(std::string(lv_subject_get_string(themes_subject)) == expected);
    const auto current = std::find(themes.begin(), themes.end(), audio.get_sound_theme());
    REQUIRE(current != themes.end());
    CHECK(lv_subject_get_int(theme_index) == static_cast<int>(current - themes.begin()));
    CHECK(locked_by_env == 1);
    CHECK(locked_without_env == 0);

    audio.deinit_subjects();
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "A saved replaced theme moves on, unless the user has a theme of that name",
                 "[audio_settings][sound]") {
    helix::test::ScopedTempDir dir("helix-sound-theme");
    helix::ScopedEnv config_dir("HELIX_CONFIG_DIR", dir.path().c_str());
    std::filesystem::create_directories(dir.path() + "/sounds");
    std::ofstream(dir.path() + "/sounds/miami_vice.json") << "{}";

    auto* config = Config::get_instance();
    config->init(dir.path() + "/settings.json");
    const auto saved_theme = [&dir] {
        std::ifstream file(dir.path() + "/settings.json");
        return helix::json_util::safe_string(nlohmann::json::parse(file, nullptr, false),
                                             "sound_theme");
    };
    auto& audio = AudioSettingsManager::instance();
    const std::string before = audio.get_sound_theme();

    config->set<std::string>("/sound_theme", "crocketts_theme");
    CHECK(audio.get_sound_theme() == "midnight_toolpath");
    CHECK(saved_theme() == "midnight_toolpath");

    config->set<std::string>("/sound_theme", "miami_vice");
    CHECK(audio.get_sound_theme() == "miami_vice");
    std::filesystem::remove(dir.path() + "/sounds/miami_vice.json");
    CHECK(audio.get_sound_theme() == "glass");

    config->set<std::string>("/sound_theme", before);
}
