// SPDX-License-Identifier: GPL-3.0-or-later
/**
 * @file test_sound_music_backends.cpp
 * @brief Music plays only on backends that can carry it
 */

#ifdef HELIX_HAS_TRACKER

#include "../lvgl_test_fixture.h"
#include "../test_helpers/sound_manager_test_access.h"
#include "audio_settings_manager.h"
#include "config.h"
#include "sound_backend.h"
#include "sound_manager.h"

#include <memory>

#include "../catch_amalgamated.hpp"

using namespace helix;

namespace {

constexpr const char* kSong = "assets/sounds/midnight_toolpath.mod";

/// A silent stand-in with a chosen voice count: 1 is a buzzer (PWM, M300),
/// 4 is the AD5X's chord engine.
class SilentBackend : public SoundBackend {
  public:
    explicit SilentBackend(int voices) : voices_(voices) {}
    void set_tone(float, float, float) override {}
    void silence() override {}
    int voice_count() const override {
        return voices_;
    }

  private:
    int voices_;
};

class MusicBackendFixture : public LVGLTestFixture {
  public:
    MusicBackendFixture() {
        Config::get_instance();
        AudioSettingsManager::instance().init_subjects();
        AudioSettingsManager::instance().set_sounds_enabled(true);
        SoundManager::instance().shutdown();
    }
    ~MusicBackendFixture() override {
        SoundManager::instance().shutdown();
        AudioSettingsManager::instance().set_sounds_enabled(false);
        AudioSettingsManager::instance().deinit_subjects();
    }

    void install(int voices) {
        auto& sm = SoundManager::instance();
        SoundManagerTestAccess::install_backend(sm, std::make_shared<SilentBackend>(voices));
        SoundManagerTestAccess::finalize(sm);
    }
};

} // namespace

TEST_CASE_METHOD(MusicBackendFixture, "music plays only on a multi-voice backend",
                 "[sound][tracker]") {
    auto& sm = SoundManager::instance();
    for (const int voices : {1, 4}) {
        CAPTURE(voices);
        sm.shutdown();
        install(voices);
        CHECK(sm.can_play_music() == (voices > 1));
        sm.play_file(kSong);
        CHECK(sm.is_tracker_playing() == (voices > 1)); // the song loads: 1 voice is gated
    }
}

TEST_CASE_METHOD(MusicBackendFixture, "a preview ignores the UI Sounds switch only", "[sound]") {
    install(1);
    auto& sm = SoundManager::instance();
    REQUIRE(sm.set_theme("default"));
    CHECK_FALSE(sm.set_theme("no_such_theme"));
    CHECK(sm.get_current_theme() == "default");

    auto& audio = AudioSettingsManager::instance();
    audio.set_ui_sounds_enabled(false);
    CHECK(sm.audition("button_tap") != 0);
    audio.set_sounds_enabled(false);
    CHECK(sm.audition("button_tap") == 0);
    audio.set_ui_sounds_enabled(true);
}

#endif // HELIX_HAS_TRACKER
