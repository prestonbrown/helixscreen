// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_volume_hud.h"

#include "../lvgl_ui_test_fixture.h"
#include "audio_settings_manager.h"
#include "config.h"
#include "display_settings_manager.h"
#include "volume_key_reader.h"
#include "volume_keys.h"

#include <lvgl.h>
#include <string>
#include <utility>
#include <vector>

#ifdef __linux__
#include <fcntl.h>
#include <linux/input.h>
#include <poll.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#include "../catch_amalgamated.hpp"

namespace {

using helix::AudioSettingsManager;
using helix::ui::VolumeHud;

int persisted_volume() {
    return helix::Config::get_instance()->get<int>("/sounds/volume", -1);
}

lv_obj_t* hud_on_top_layer() {
    return lv_obj_find_by_name(lv_layer_top(), "volume_hud");
}

struct VolumeHudFixture : public LVGLUITestFixture {
    VolumeHudFixture() {
        AudioSettingsManager::instance().init_subjects();
        saved_volume_ = AudioSettingsManager::instance().get_volume();
        saved_animations_ = helix::DisplaySettingsManager::instance().get_animations_enabled();
        AudioSettingsManager::instance().set_volume(50);
    }

    ~VolumeHudFixture() override {
        // Lets a pending idle timer and fade finish so the next case starts clean.
        process_lvgl(VolumeHud::kIdleMs + VolumeHud::kFadeMs + 100);
        helix::DisplaySettingsManager::instance().set_animations_enabled(saved_animations_);
        AudioSettingsManager::instance().set_volume(saved_volume_);
    }

    int saved_volume_ = 0;
    bool saved_animations_ = false;
};

} // namespace

TEST_CASE_METHOD(VolumeHudFixture,
                 "volume keys change the volume live and persist it once they settle",
                 "[volume_keys][ui]") {
    REQUIRE(persisted_volume() == 50);
    REQUIRE_FALSE(VolumeHud::instance().is_showing());

    VolumeHud::instance().step(1);
    CHECK(AudioSettingsManager::instance().get_volume() == 55);
    CHECK(persisted_volume() == 50);
    REQUIRE(VolumeHud::instance().is_showing());
    lv_obj_t* hud = hud_on_top_layer();
    REQUIRE(hud != nullptr);
    lv_obj_t* percent = lv_obj_find_by_name(hud, "volume_hud_percent");
    REQUIRE(percent != nullptr);
    CHECK(std::string(lv_label_get_text(percent)) == "55%");

    // A second press inside the idle window restarts it: the volume is still
    // unsaved a full kIdleMs after the first press.
    process_lvgl(1000);
    VolumeHud::instance().step(1);
    CHECK(std::string(lv_label_get_text(percent)) == "60%");
    process_lvgl(1000);
    CHECK(persisted_volume() == 50);
    CHECK(VolumeHud::instance().is_showing());

    process_lvgl(VolumeHud::kIdleMs - 1000 + 50);
    CHECK(persisted_volume() == 60);
    process_lvgl(VolumeHud::kFadeMs + 50);
    CHECK_FALSE(VolumeHud::instance().is_showing());
    CHECK(hud_on_top_layer() == nullptr);
}

TEST_CASE_METHOD(VolumeHudFixture, "a volume key pressed while the HUD fades brings it back",
                 "[volume_keys][ui]") {
    helix::DisplaySettingsManager::instance().set_animations_enabled(true);

    VolumeHud::instance().step(-1);
    process_lvgl(VolumeHud::kIdleMs + VolumeHud::kFadeMs / 2);
    REQUIRE(persisted_volume() == 45);
    REQUIRE(VolumeHud::instance().is_showing());

    VolumeHud::instance().step(-1);
    process_lvgl(VolumeHud::kFadeMs + 50);
    CHECK(VolumeHud::instance().is_showing());
    lv_obj_t* hud = hud_on_top_layer();
    REQUIRE(hud != nullptr);
    CHECK(lv_obj_get_style_opa(hud, LV_PART_MAIN) == LV_OPA_COVER);
}

TEST_CASE_METHOD(VolumeHudFixture,
                 "a volume key that wakes the display changes nothing until released",
                 "[volume_keys][ui]") {
    bool asleep = true;
    VolumeHud::instance().set_wake_check([&asleep] {
        const bool woke = asleep;
        asleep = false;
        return woke;
    });

    VolumeHud::instance().key_event(1, 1);
    process_lvgl(300);
    VolumeHud::instance().key_event(1, 2);
    CHECK(AudioSettingsManager::instance().get_volume() == 50);
    CHECK_FALSE(VolumeHud::instance().is_showing());

    VolumeHud::instance().key_event(1, 0);
    VolumeHud::instance().key_event(1, 1);
    CHECK(AudioSettingsManager::instance().get_volume() == 55);
    VolumeHud::instance().key_event(1, 2);
    CHECK(AudioSettingsManager::instance().get_volume() == 60);
    CHECK(VolumeHud::instance().is_showing());

    VolumeHud::instance().set_wake_check({});
}

TEST_CASE_METHOD(VolumeHudFixture, "a pending volume change is saved when the app shuts down",
                 "[volume_keys][ui]") {
    VolumeHud::instance().step(1);
    REQUIRE(persisted_volume() == 50);
    VolumeHud::instance().flush();
    CHECK(persisted_volume() == 55);
}

#ifdef __linux__

namespace {

void write_event(int fd, int type, int code, int value) {
    struct input_event ev = {};
    ev.type = static_cast<uint16_t>(type);
    ev.code = static_cast<uint16_t>(code);
    ev.value = value;
    REQUIRE(::write(fd, &ev, sizeof(ev)) == static_cast<ssize_t>(sizeof(ev)));
}

} // namespace

using KeyEvents = std::vector<std::pair<int, int>>;

/// Captures the reader's input device and wake fd as the ready callback hands them on.
struct ReadyCapture {
    lv_indev_t* indev = nullptr;
    int fd = -1;
    helix::input::VolumeKeyReader::ReadyFn fn() {
        return [this](lv_indev_t* i, int f) {
            indev = i;
            fd = f;
        };
    }
};

TEST_CASE_METHOD(LVGLTestFixture,
                 "the volume key reader opens a device that appears after it starts",
                 "[volume_keys]") {
    char dir_template[] = "/tmp/helix_volume_keys_XXXXXX";
    REQUIRE(::mkdtemp(dir_template) != nullptr);
    const std::string node = std::string(dir_template) + "/event7";
    REQUIRE(::mkfifo(node.c_str(), 0600) == 0);

    std::vector<std::string> present;
    KeyEvents keys;
    ReadyCapture ready;
    {
        helix::input::VolumeKeyReader reader(
            [&keys](int direction, int value) { keys.emplace_back(direction, value); },
            [&present] { return present; }, ready.fn());
        reader.start();
        REQUIRE(reader.device_count() == 0);
        // A wake source before any node exists, so one plugged in asleep is waited on.
        CHECK(ready.indev != nullptr);

        present = {node};
        reader.rescan();
        REQUIRE(reader.device_count() == 1);
        REQUIRE(ready.indev != nullptr);
        reader.rescan();
        CHECK(reader.device_count() == 1);

        const int writer = ::open(node.c_str(), O_WRONLY | O_NONBLOCK | O_CLOEXEC);
        REQUIRE(writer >= 0);
        write_event(writer, EV_KEY, KEY_VOLUMEDOWN, 1);
        lv_indev_read(ready.indev);
        CHECK(keys == KeyEvents{{-1, 1}});
        ::close(writer);
    }
    // The input device outlives the reader as one that reads nothing.
    lv_indev_read(ready.indev);
    CHECK(keys == KeyEvents{{-1, 1}});
    ::unlink(node.c_str());
    ::rmdir(dir_template);
}

#endif
