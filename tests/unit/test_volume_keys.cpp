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

using helix::volume_keys::direction_for_key;
using helix::volume_keys::stepped_volume;

TEST_CASE("only the volume keys carry a step direction", "[volume_keys]") {
    struct Case {
        int type, code, want;
    };
    const Case cases[] = {
        {1, 115, 1},  // KEY_VOLUMEUP
        {1, 114, -1}, // KEY_VOLUMEDOWN
        {1, 116, 0},  // KEY_POWER
        {1, 30, 0},   // KEY_A
        {0, 115, 0},  // EV_SYN carrying a volume code
        {4, 115, 0},  // EV_MSC carrying a volume code
    };
    for (const auto& c : cases) {
        INFO("type " << c.type << " code " << c.code);
        CHECK(direction_for_key(c.type, c.code) == c.want);
    }
}

TEST_CASE("a volume step lands on the 5% grid inside 0..100", "[volume_keys]") {
    struct Case {
        int current, direction, want;
    };
    const Case cases[] = {
        {50, 1, 55},   {50, -1, 45}, {82, 1, 85},   {82, -1, 80}, {95, 1, 100},
        {100, 1, 100}, {5, -1, 0},   {0, -1, 0},    {3, -1, 0},   {98, 1, 100},
        {40, 0, 40},   {-7, 1, 5},   {130, -1, 95},
    };
    for (const auto& c : cases) {
        INFO("current " << c.current << " direction " << c.direction);
        CHECK(stepped_volume(c.current, c.direction) == c.want);
    }
}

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

TEST_CASE_METHOD(VolumeHudFixture, "the volume HUD lets touches through to the screen",
                 "[volume_keys][ui]") {
    VolumeHud::instance().step(1);
    lv_obj_t* hud = hud_on_top_layer();
    REQUIRE(hud != nullptr);
    lv_obj_update_layout(hud);
    lv_area_t area;
    lv_obj_get_coords(hud, &area);
    REQUIRE(lv_area_get_width(&area) > 0);

    // Every widget of the HUD, sampled across its middle row.
    for (int32_t x = area.x1 + 1; x < area.x2; x += 4) {
        lv_point_t point = {x, (area.y1 + area.y2) / 2};
        INFO("x " << x);
        CHECK(lv_indev_search_obj(lv_layer_top(), &point) == nullptr);
    }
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

TEST_CASE_METHOD(VolumeHudFixture, "presses that end where they began save nothing",
                 "[volume_keys][ui]") {
    AudioSettingsManager::instance().set_volume(100);
    // A stand-in for the file: a write would put 100 back.
    helix::Config::get_instance()->set<int>("/sounds/volume", 90);

    VolumeHud::instance().step(1);
    REQUIRE(AudioSettingsManager::instance().get_volume() == 100);
    process_lvgl(VolumeHud::kIdleMs + VolumeHud::kFadeMs + 100);
    CHECK(persisted_volume() == 90);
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

bool fd_readable(int fd) {
    struct pollfd p = {fd, POLLIN, 0};
    return ::poll(&p, 1, 0) == 1 && (p.revents & POLLIN);
}

TEST_CASE_METHOD(LVGLTestFixture, "the volume key reader hands on every volume key event it reads",
                 "[volume_keys]") {
    int fds[2];
    REQUIRE(::pipe2(fds, O_NONBLOCK | O_CLOEXEC) == 0);

    KeyEvents keys;
    ReadyCapture ready;
    helix::input::VolumeKeyReader reader(
        [&keys](int direction, int value) { keys.emplace_back(direction, value); }, {}, ready.fn());
    REQUIRE(reader.add_fd(fds[0], "pipe"));
    REQUIRE(ready.indev != nullptr);
    CHECK_FALSE(fd_readable(ready.fd));

    write_event(fds[1], EV_KEY, KEY_VOLUMEUP, 1);
    write_event(fds[1], EV_SYN, SYN_REPORT, 0);
    write_event(fds[1], EV_KEY, KEY_VOLUMEUP, 2);
    write_event(fds[1], EV_KEY, KEY_VOLUMEUP, 0);
    write_event(fds[1], EV_KEY, KEY_VOLUMEDOWN, 1);
    write_event(fds[1], EV_KEY, KEY_POWER, 1);
    // The wake fd says so while the display sleeps and nothing polls the node.
    CHECK(fd_readable(ready.fd));
    lv_indev_read(ready.indev);
    CHECK(keys == KeyEvents{{1, 1}, {1, 2}, {1, 0}, {-1, 1}});
    CHECK_FALSE(fd_readable(ready.fd));

    // The writer going away is a device unplugged: it is dropped at once, and
    // stops holding the wake fd readable.
    ::close(fds[1]);
    lv_indev_read(ready.indev);
    CHECK(reader.device_count() == 0);
    CHECK_FALSE(fd_readable(ready.fd));
}

TEST_CASE_METHOD(LVGLTestFixture, "the volume key reader's device is told apart from keyboards",
                 "[volume_keys]") {
    int fds[2];
    REQUIRE(::pipe2(fds, O_NONBLOCK | O_CLOEXEC) == 0);
    ReadyCapture ready;
    helix::input::VolumeKeyReader reader([](int, int) {}, {}, ready.fn());
    REQUIRE(reader.add_fd(fds[0], "pipe"));
    ::close(fds[1]);
    REQUIRE(lv_indev_get_type(ready.indev) == LV_INDEV_TYPE_KEYPAD);
    CHECK(helix::input::VolumeKeyReader::is_volume_keys(ready.indev));

    lv_indev_t* keyboard = lv_indev_create();
    lv_indev_set_type(keyboard, LV_INDEV_TYPE_KEYPAD);
    lv_indev_set_read_cb(keyboard, [](lv_indev_t*, lv_indev_data_t*) {});
    CHECK_FALSE(helix::input::VolumeKeyReader::is_volume_keys(keyboard));
    CHECK_FALSE(helix::input::VolumeKeyReader::is_volume_keys(nullptr));
    lv_indev_enable(keyboard, false);
}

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
