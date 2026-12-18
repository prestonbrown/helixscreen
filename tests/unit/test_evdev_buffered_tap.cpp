// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_evdev_buffered_tap.cpp
 * @brief lv_evdev hands LVGL every press and release, however much is queued
 *
 * The driver reads every event buffered since its last read. A tap whose press and
 * release are both queued by then (a remote screen writing a tap into the touch
 * device, or any tap shorter than the read period) must still reach LVGL as a press
 * followed by a release, while a drag's moves still collapse into one read.
 *
 * The events go through a pipe standing in for the device node, read by the real
 * driver (compiled for the tests as lv_evdev_under_test.o) inside lv_indev_read().
 */

// TEST_MIRROR_OK: exercises patches/lvgl-evdev-protocol-a.patch, whose driver lives in
// lib/lvgl and is linked in as lv_evdev_under_test.o, not in include/ or src/.

#ifdef __linux__

#include "../lvgl_test_fixture.h"

#include <cerrno>
#include <fcntl.h>
#include <linux/input.h>
#include <sys/ioctl.h>
#include <unistd.h>
#include <vector>

#include "../catch_amalgamated.hpp"

// The library build compiles lv_evdev out, so its header declares nothing here.
extern "C" lv_indev_t* lv_evdev_create_fd(lv_indev_type_t indev_type, int fd);

namespace {

struct Sample {
    bool pressed;
    lv_point_t point;
};

std::vector<Sample> g_samples;
lv_indev_read_cb_t g_driver_read = nullptr;

void recording_read(lv_indev_t* indev, lv_indev_data_t* data) {
    g_driver_read(indev, data);
    g_samples.push_back({data->state == LV_INDEV_STATE_PRESSED, data->point});
}

constexpr lv_point_t kTap{200, 150};

class EvdevPipeFixture : public LVGLTestFixture {
  public:
    EvdevPipeFixture() {
        int fds[2] = {-1, -1};
        REQUIRE(pipe2(fds, O_CLOEXEC) == 0);
        read_fd = fds[0];
        write_fd = fds[1];
        // The driver owns the read end from here: deleting the indev closes it.
        indev = lv_evdev_create_fd(LV_INDEV_TYPE_POINTER, read_fd);
        REQUIRE(indev != nullptr);
        g_driver_read = lv_indev_get_read_cb(indev);
        lv_indev_set_read_cb(indev, recording_read);
        // Only the reads a test asks for run.
        lv_timer_pause(lv_indev_get_read_timer(indev));

        button = lv_button_create(test_screen());
        lv_obj_set_pos(button, 100, 100);
        lv_obj_set_size(button, 200, 120);
        lv_obj_add_event_cb(
            button, [](lv_event_t* e) { ++*static_cast<int*>(lv_event_get_user_data(e)); },
            LV_EVENT_CLICKED, &clicks);
        lv_obj_update_layout(test_screen());
        g_samples.clear();
    }

    ~EvdevPipeFixture() override {
        lv_indev_delete(indev);
        close(write_fd);
        g_samples.clear();
        g_driver_read = nullptr;
    }

    void emit(uint16_t type, uint16_t code, int32_t value) {
        input_event ev{};
        ev.type = type;
        ev.code = code;
        ev.value = value;
        REQUIRE(write(write_fd, &ev, sizeof(ev)) == static_cast<ssize_t>(sizeof(ev)));
    }

    /// The frames a multitouch panel (or fb-http) writes for a finger landing.
    void press_frame(lv_point_t p, int32_t tracking_id = 1) {
        emit(EV_ABS, ABS_MT_SLOT, 0);
        emit(EV_ABS, ABS_MT_TRACKING_ID, tracking_id);
        emit(EV_ABS, ABS_MT_POSITION_X, p.x);
        emit(EV_ABS, ABS_MT_POSITION_Y, p.y);
        emit(EV_KEY, BTN_TOUCH, 1);
        emit(EV_SYN, SYN_REPORT, 0);
    }

    void move_frame(lv_point_t p) {
        emit(EV_ABS, ABS_MT_POSITION_X, p.x);
        emit(EV_ABS, ABS_MT_POSITION_Y, p.y);
        emit(EV_SYN, SYN_REPORT, 0);
    }

    void release_frame() {
        emit(EV_ABS, ABS_MT_TRACKING_ID, -1);
        emit(EV_KEY, BTN_TOUCH, 0);
        emit(EV_SYN, SYN_REPORT, 0);
    }

    int bytes_queued() const {
        int n = -1;
        ioctl(read_fd, FIONREAD, &n);
        return n;
    }

    int read_fd = -1;
    int write_fd = -1;
    lv_indev_t* indev = nullptr;
    lv_obj_t* button = nullptr;
    int clicks = 0;
};

} // namespace

TEST_CASE_METHOD(EvdevPipeFixture,
                 "A tap whose press and release are queued together reaches LVGL as a click",
                 "[evdev][indev][2226]") {
    press_frame(kTap);
    release_frame();

    lv_indev_read(indev);

    REQUIRE(g_samples.size() >= 2);
    CHECK(g_samples.front().pressed);
    CHECK(g_samples.front().point.x == kTap.x);
    CHECK(g_samples.front().point.y == kTap.y);
    CHECK_FALSE(g_samples.back().pressed);
    CHECK(clicks == 1);
    CHECK(bytes_queued() == 0);

    // Nothing was left behind for a later read to replay.
    g_samples.clear();
    lv_indev_read(indev);
    REQUIRE(g_samples.size() == 1);
    CHECK_FALSE(g_samples.front().pressed);
    CHECK(clicks == 1);
}

TEST_CASE_METHOD(EvdevPipeFixture,
                 "A finger that bounces as it lifts reads as one release, not a second click",
                 "[evdev][indev][2226]") {
    press_frame(kTap);
    release_frame();
    press_frame(kTap, 2);
    release_frame();

    lv_indev_read(indev);

    REQUIRE_FALSE(g_samples.empty());
    CHECK_FALSE(g_samples.back().pressed);
    CHECK(clicks == 1);
    CHECK(bytes_queued() == 0);
}

TEST_CASE_METHOD(EvdevPipeFixture, "A queued drag's moves still collapse into one read",
                 "[evdev][indev][2226]") {
    press_frame(kTap);
    for (int step = 1; step <= 4; ++step) {
        move_frame({kTap.x + 10 * step, kTap.y + 5 * step});
    }

    lv_indev_read(indev);

    // One read ends at the press, the next takes every move at once.
    REQUIRE(g_samples.size() == 2);
    CHECK(g_samples[0].pressed);
    CHECK(g_samples[0].point.x == kTap.x);
    CHECK(g_samples[1].pressed);
    CHECK(g_samples[1].point.x == kTap.x + 40);
    CHECK(g_samples[1].point.y == kTap.y + 20);
    CHECK(bytes_queued() == 0);

    release_frame();
    g_samples.clear();
    lv_indev_read(indev);
    REQUIRE_FALSE(g_samples.empty());
    CHECK_FALSE(g_samples.back().pressed);
}

#endif // __linux__
