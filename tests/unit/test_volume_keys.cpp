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
#include <vector>

#ifdef __linux__
#include <fcntl.h>
#include <linux/input.h>
#include <unistd.h>
#endif

#include "../catch_amalgamated.hpp"

using helix::volume_keys::direction_for_event;
using helix::volume_keys::stepped_volume;

TEST_CASE("volume key events step on press and auto-repeat only", "[volume_keys]") {
    struct Case {
        int type, code, value, want;
    };
    const Case cases[] = {
        {1, 115, 1, 1},  // KEY_VOLUMEUP pressed
        {1, 115, 2, 1},  // held: kernel auto-repeat
        {1, 115, 0, 0},  // released
        {1, 114, 1, -1}, // KEY_VOLUMEDOWN pressed
        {1, 114, 2, -1}, // held
        {1, 114, 0, 0},  // released
        {1, 116, 1, 0},  // KEY_POWER
        {1, 30, 1, 0},   // KEY_A
        {0, 115, 1, 0},  // EV_SYN carrying a volume code
        {4, 115, 1, 0},  // EV_MSC carrying a volume code
    };
    for (const auto& c : cases) {
        INFO("type " << c.type << " code " << c.code << " value " << c.value);
        CHECK(direction_for_event(c.type, c.code, c.value) == c.want);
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

TEST_CASE_METHOD(LVGLTestFixture, "the volume key reader steps for each press and repeat it reads",
                 "[volume_keys]") {
    int fds[2];
    REQUIRE(::pipe2(fds, O_NONBLOCK | O_CLOEXEC) == 0);

    std::vector<int> steps;
    {
        helix::input::VolumeKeyReader reader(
            [&steps](int direction) { steps.push_back(direction); });
        reader.add_fd(fds[0]);

        write_event(fds[1], EV_KEY, KEY_VOLUMEUP, 1);
        write_event(fds[1], EV_SYN, SYN_REPORT, 0);
        write_event(fds[1], EV_KEY, KEY_VOLUMEUP, 2);
        write_event(fds[1], EV_KEY, KEY_VOLUMEUP, 0);
        write_event(fds[1], EV_KEY, KEY_VOLUMEDOWN, 1);
        write_event(fds[1], EV_KEY, KEY_POWER, 1);
        reader.poll();
        CHECK(steps == std::vector<int>{1, 1, -1});

        // The writer going away is a device unplugged: the reader drops it.
        ::close(fds[1]);
        reader.poll();
        CHECK(reader.device_count() == 0);
    }
}

#endif
