// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_nav_manager.h"
#include "ui_settings_sound.h"
#include "ui_sound_preview_overlay.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/scoped_env.h"
#include "../test_helpers/sound_manager_test_access.h"
#include "../test_helpers/unique_temp_dir.h"
#include "audio_settings_manager.h"
#include "core/static_panel_registry.h"
#include "core/update_queue.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "lib/lvgl/src/misc/lv_timer_private.h"
#include "sound_manager.h"

#include <array>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>

#include "../catch_amalgamated.hpp"

using namespace helix;
using helix::settings::get_sound_preview_overlay;

namespace {

/// The preview panel open on a user theme that has one known sound and one
/// the panel has no name for.
class SoundPreviewFixture : public LVGLUITestFixture {
  public:
    SoundPreviewFixture() {
        std::filesystem::create_directories(dir_.path() + "/sounds");
        std::ofstream(dir_.path() + "/sounds/lonely.json")
            << R"({"name":"lonely","sounds":{)"
               R"("print_complete":{"steps":[{"freq":440,"dur":10}]},)"
               R"("zap":{"steps":[{"freq":440,"dur":10}]}}})";
        for (auto& p : panels_) {
            p = lv_obj_create(lv_screen_active());
        }
        NavigationManager::instance().set_panels(panels_.data());
        helix::settings::apply_sound_theme("lonely", nullptr);
        REQUIRE(get_sound_preview_overlay().show(lv_screen_active()));
        settle();
    }

    ~SoundPreviewFixture() override {
        StaticPanelRegistry::instance().destroy_all();
        settle();
        helix::settings::apply_sound_theme("default", nullptr);
    }

    std::string config_path() const {
        return dir_.path();
    }

    void settle() {
        for (int i = 0; i < 5; ++i) {
            helix::ui::UpdateQueue::instance().drain();
            process_lvgl(50);
        }
    }

    lv_obj_t* find(const char* name) {
        lv_obj_t* obj = lv_obj_find_by_name(get_sound_preview_overlay().get_root(), name);
        REQUIRE(obj != nullptr);
        return obj;
    }

    static int subject(const char* name) {
        return lv_subject_get_int(lv_xml_get_subject(nullptr, name));
    }

    /// Run the preview's own timer for @p ms: the harness runs no periodic
    /// timer by itself.
    static bool run_preview_timer(int ms) {
        bool lit = false;
        for (int elapsed = 0; elapsed < ms; elapsed += 50) {
            lv_tick_inc(50);
            lv_timer_t* t = lv_timer_get_next(nullptr);
            while (t && lv_timer_get_user_data(t) != &get_sound_preview_overlay()) {
                t = lv_timer_get_next(t);
            }
            if (t && t->timer_cb) { // a canceled timer has none
                t->timer_cb(t);
            }
            lit = lit || subject("sound_preview_playing") >= 0;
        }
        return lit;
    }

  private:
    helix::test::ScopedTempDir dir_{"helix-sound-preview"};
    helix::ScopedEnv config_dir_{"HELIX_CONFIG_DIR", dir_.path().c_str()};
    std::array<lv_obj_t*, kUiPanelCount> panels_{};
};

class SilentBackend : public SoundBackend {
  public:
    void set_tone(float, float, float) override {}
    void silence() override {}
};

} // namespace

TEST_CASE_METHOD(SoundPreviewFixture, "A tapped Sound preview tile sounds with UI Sounds off",
                 "[sound_preview]") {
    std::ofstream(config_path() + "/sounds/tappy.json")
        << R"({"name":"tappy","sounds":{"button_tap":{"steps":[{"freq":440,"dur":5000}]},)"
           R"("print_complete":{"steps":[{"freq":440,"dur":5000}]}}})";
    auto& sm = SoundManager::instance();
    SoundManagerTestAccess::reset(sm);
    SoundManagerTestAccess::install_backend(sm, std::make_shared<SilentBackend>());
    SoundManagerTestAccess::finalize(sm);
    auto& audio = AudioSettingsManager::instance();
    audio.set_sounds_enabled(true);
    audio.set_ui_sounds_enabled(false);
    helix::settings::apply_sound_theme("tappy", nullptr);
    get_sound_preview_overlay().on_activate();

    // Tile 0 is print_complete, tile 1 button_tap.
    get_sound_preview_overlay().pick_tile(1);
    run_preview_timer(500);
    CHECK(subject("sound_preview_playing") == 1);

    // Closing on a sound that has replaced the preview lets it play on.
    const uint32_t alert = sm.audition("print_complete", SoundPriority::EVENT);
    std::this_thread::sleep_for(std::chrono::milliseconds(30));
    get_sound_preview_overlay().stop_preview();
    std::this_thread::sleep_for(std::chrono::milliseconds(30));
    CHECK(sm.is_sounding(alert));

    audio.set_ui_sounds_enabled(true);
    SoundManagerTestAccess::reset(sm);
}

TEST_CASE_METHOD(SoundPreviewFixture, "Sound preview shows only the groups the theme fills",
                 "[sound_preview]") {
    CHECK(lv_obj_get_child_count(find("sound_tiles_printing")) == 1);
    CHECK(lv_obj_get_child_count(find("sound_tiles_other")) == 1);
    CHECK_FALSE(lv_obj_is_hidden(find("sound_group_printing")));
    CHECK_FALSE(lv_obj_is_hidden(find("sound_group_other")));
    CHECK(lv_obj_is_hidden(find("sound_group_alerts")));
    CHECK(lv_obj_is_hidden(find("sound_group_touch")));
}

TEST_CASE_METHOD(SoundPreviewFixture, "Tapping a theme in Sound preview makes it current",
                 "[sound_preview]") {
    const auto themes = SoundManager::instance().get_available_themes();
    REQUIRE(themes.front() != "lonely");
    lv_obj_t* list =
        lv_obj_find_by_name(get_sound_preview_overlay().get_root(), "sound_theme_rows");
    if (!list) {
        list = find("sound_theme_chips");
    }

    lv_obj_send_event(lv_obj_get_child(list, 0), LV_EVENT_CLICKED, nullptr);

    CHECK(AudioSettingsManager::instance().get_sound_theme() == themes.front());
    CHECK(SoundManager::instance().get_current_theme() == themes.front());
    CHECK(subject("sound_preview_theme") == 0);

    // A theme file that does not load changes nothing.
    std::ofstream(config_path() + "/sounds/broken.json") << "{";
    CHECK_FALSE(helix::settings::apply_sound_theme("broken", nullptr));
    CHECK(AudioSettingsManager::instance().get_sound_theme() == themes.front());
    CHECK(SoundManager::instance().get_current_theme() == themes.front());
}

TEST_CASE_METHOD(SoundPreviewFixture, "Closing Sound preview ends Play all", "[sound_preview]") {
    get_sound_preview_overlay().play_all();
    REQUIRE(subject("sound_preview_playing_all") == 1);
    REQUIRE(subject("sound_preview_playing") == 0);
    // The timer moves on to the second tile while the panel is open.
    run_preview_timer(500);
    REQUIRE(subject("sound_preview_playing") == 1);
    get_sound_preview_overlay().play_all();

    NavigationManager::instance().go_back();
    helix::ui::UpdateQueue::instance().drain();
    const bool lit_after_close = run_preview_timer(1000);

    CHECK_FALSE(lit_after_close);

    CHECK(subject("sound_preview_playing_all") == 0);
    CHECK(subject("sound_preview_playing") == -1);
}
