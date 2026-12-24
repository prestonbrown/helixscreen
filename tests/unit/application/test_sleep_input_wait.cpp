// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// The sleeping main loop waits on input and queued work instead of polling
// (prestonbrown/helixscreen#2037).

#include "core/update_queue.h"
#include "input_wake_source_list.h"
#include "lvgl_test_fixture.h"
#include "main_loop_wake.h"
#include "sleep_input_wait.h"

#include <atomic>
#include <fcntl.h>
#include <poll.h>
#include <thread>
#include <unistd.h>

#include "../../catch_amalgamated.hpp"

using helix::InputWakeSource;
using helix::SleepInputWait;

namespace {

/// A pipe standing in for an evdev node: readable once something is written.
struct FakeEvdev {
    int fds[2] = {-1, -1};
    lv_indev_t* indev = nullptr;
    int reads = 0;
    char last = 'r'; ///< 'p' while pressed
    lv_point_t point{50, 50};

    FakeEvdev() {
        helix::main_loop_wake::drain();
        REQUIRE(pipe(fds) == 0);
        fcntl(fds[0], F_SETFL, O_NONBLOCK);
        indev = lv_indev_create();
        lv_indev_set_type(indev, LV_INDEV_TYPE_POINTER);
        lv_indev_set_user_data(indev, this);
        lv_indev_set_read_cb(indev, [](lv_indev_t* i, lv_indev_data_t* data) {
            auto* self = static_cast<FakeEvdev*>(lv_indev_get_user_data(i));
            ++self->reads;
            // A press ends the read and asks for another, as the evdev driver does.
            while (!data->continue_reading && read(self->fds[0], &self->last, 1) > 0) {
                data->continue_reading = self->last == 'p';
            }
            data->state = self->last == 'p' ? LV_INDEV_STATE_PRESSED : LV_INDEV_STATE_RELEASED;
            data->point = self->point;
        });
    }
    ~FakeEvdev() {
        if (indev) {
            lv_indev_delete(indev);
        }
        close(fds[0]);
        close(fds[1]);
    }
    FakeEvdev(const FakeEvdev&) = delete;
    FakeEvdev& operator=(const FakeEvdev&) = delete;

    void touch(char event = 'r') {
        REQUIRE(write(fds[1], &event, 1) == 1);
    }
    bool timer_paused() const {
        return lv_timer_get_paused(lv_indev_get_read_timer(indev));
    }
    InputWakeSource source() const {
        return {indev, fds[0]};
    }
};

} // namespace

TEST_CASE_METHOD(LVGLTestFixture, "asleep, input and queued work each end a wait",
                 "[sleep][sleep_input_wait]") {
    FakeEvdev touch;
    SleepInputWait wait;
    wait.begin({touch.source()});
    REQUIRE(wait.active());
    CHECK(touch.timer_paused());

    CHECK_FALSE(wait.wait(0));
    CHECK(touch.reads == 0);

    touch.touch();
    CHECK(wait.wait(1000));
    CHECK(touch.reads == 1);

    helix::main_loop_wake::notify(); // queued work ends a wait too
    CHECK(wait.wait(1000));
    CHECK_FALSE(wait.wait(0));

    wait.end();
    CHECK_FALSE(touch.timer_paused());
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "awake, touches are read once per gap and a lift by the read timer",
                 "[sleep][sleep_input_wait]") {
    FakeEvdev touch;
    SleepInputWait wait;
    wait.watch_awake({touch.source()}, 16);
    touch.touch('p');
    CHECK(wait.wait(1000));
    touch.touch('r');
    CHECK_FALSE(wait.wait(0)); // the gap has not passed
    CHECK_FALSE(touch.timer_paused());
    lv_tick_inc(16);
    CHECK(wait.wait(1000));
    CHECK(lv_indev_get_state(touch.indev) == LV_INDEV_STATE_PRESSED);
    static int lifts;
    lifts = 0;
    lv_indev_add_event_cb(touch.indev, [](lv_event_t*) { ++lifts; }, LV_EVENT_RELEASED, nullptr);
    touch.touch('p'); // a bounce where the finger was
    lv_indev_read(touch.indev);
    CHECK(lifts == 0);
    touch.touch('r');
    lv_tick_inc(16);
    CHECK(wait.wait(1000));
    touch.point = {200, 200};
    touch.touch('p'); // another finger's tap, before the timer reported the lift
    touch.touch('r');
    lv_indev_read(touch.indev);
    CHECK(lifts == 2); // the held lift, then the tap's own
    const auto arrive = [&](int32_t y, char event, uint32_t after_ms) {
        lv_tick_inc(after_ms);
        touch.point.y = y;
        touch.touch(event);
        wait.wait(1000);
    };
    for (int32_t y : {240, 280, 320, 360}) {
        arrive(y, 'p', 16);
    }
    arrive(360, 'r', 16);
    arrive(410, 'p', 20); // the same finger bouncing, 50 px on along a 2,500 px/s flick
    CHECK(lifts == 2);
    arrive(410, 'r', 16);
    touch.point.x = 300;
    arrive(410, 'p', 20); // off the path: another finger
    CHECK(lifts == 3);
    touch.touch('r');
    lv_indev_read(touch.indev); // as the timer does
    CHECK(lv_indev_get_state(touch.indev) == LV_INDEV_STATE_RELEASED);
    wait.wait(0);
    CHECK(touch.timer_paused());
}

TEST_CASE_METHOD(LVGLTestFixture, "a wake source whose fd closed is dropped, not polled again",
                 "[sleep][sleep_input_wait]") {
    FakeEvdev dev;
    const int fd = dup(dev.fds[0]);
    REQUIRE(fd >= 0);

    SleepInputWait wait;
    wait.begin({{dev.indev, fd}});
    REQUIRE(dev.timer_paused());
    close(fd);

    // POLLNVAL answers at once; a source kept after it would make every wait return at once.
    wait.wait(0);
    CHECK_FALSE(dev.timer_paused());
    CHECK_FALSE(wait.wait(0));
    CHECK(dev.reads == 0);
    wait.end();
}

TEST_CASE_METHOD(LVGLTestFixture, "a disabled input device is not waited on while asleep",
                 "[sleep][sleep_input_wait]") {
    FakeEvdev dev;
    SleepInputWait wait;
    wait.begin({dev.source()});
    REQUIRE(dev.timer_paused());

    // A disabled device is never read, so its pending input would answer every wait
    // at once and spin the sleeping loop.
    lv_indev_enable(dev.indev, false);
    dev.touch();
    wait.wait(0);
    CHECK_FALSE(wait.wait(0));
    CHECK(dev.reads == 0);
    CHECK_FALSE(dev.timer_paused());
    lv_indev_enable(dev.indev, true);
    wait.end();
}

namespace {

/// Closes the fd a device was made from, as LVGL's evdev driver does on delete.
void close_fd_on_delete(lv_event_t* event) {
    close(static_cast<int>(reinterpret_cast<intptr_t>(lv_event_get_user_data(event))));
}

/// An input device over an fd it owns from then on.
lv_indev_t* indev_from_fd(int fd) {
    lv_indev_t* indev = lv_indev_create();
    lv_indev_add_event_cb(indev, close_fd_on_delete, LV_EVENT_DELETE,
                          reinterpret_cast<void*>(static_cast<intptr_t>(fd)));
    return indev;
}

/// Takes the fd, as the contract says, and makes no device of it.
lv_indev_t* refuse_fd(int fd) {
    close(fd);
    return nullptr;
}

} // namespace

TEST_CASE_METHOD(LVGLTestFixture,
                 "a device a backend opens for its fd is a wake source until LVGL deletes it",
                 "[sleep][sleep_input_wait]") {
    helix::InputWakeSourceList list;
    lv_indev_t* indev = list.open_device("/dev/null", indev_from_fd);
    REQUIRE(indev != nullptr);
    REQUIRE(list.sources().size() == 1);
    CHECK(list.sources()[0].indev == indev);
    const int fd = list.sources()[0].fd;
    CHECK(fd >= 0);
    // Opened for this process alone: nothing it starts inherits the device.
    CHECK((fcntl(fd, F_GETFD) & FD_CLOEXEC) != 0);

    // A node that cannot be opened tracks nothing.
    CHECK(list.open_device("/no-such-input-node", indev_from_fd) == nullptr);
    CHECK(list.sources().size() == 1);

    // A maker that refuses the fd leaves the list as it was.
    CHECK(list.open_device("/dev/null", refuse_fd) == nullptr);
    CHECK(list.sources().size() == 1);

    // The maker owned the fd: it closes it with the device, and only that entry goes. A
    // device created after may reuse the freed address; it is not a source.
    lv_indev_t* other = lv_indev_create();
    list.add(other, 7);
    lv_indev_delete(indev);
    lv_indev_create();
    REQUIRE(list.sources().size() == 1);
    CHECK(list.sources()[0].indev == other);
    CHECK(fcntl(fd, F_GETFD) == -1);
}

namespace {
std::atomic<int> g_enqueue_hook_calls{0};
void count_enqueue() {
    ++g_enqueue_hook_calls;
}
} // namespace

TEST_CASE_METHOD(LVGLTestFixture, "work queued from another thread calls the enqueue hook",
                 "[sleep][sleep_input_wait][update_queue]") {
    auto& queue = helix::ui::UpdateQueue::instance();
    g_enqueue_hook_calls = 0;
    queue.set_enqueue_hook(&count_enqueue);
    std::thread([] { helix::ui::queue_update("test::from_bg", [] {}); }).join();
    CHECK(g_enqueue_hook_calls == 1);

    queue.set_enqueue_hook(nullptr);
    std::thread([] { helix::ui::queue_update("test::from_bg_unhooked", [] {}); }).join();
    CHECK(g_enqueue_hook_calls == 1);
    queue.drain();
}
