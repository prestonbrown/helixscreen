// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// The lock screen through a wait after too many wrong PINs: the countdown, keys shown
// disabled and not taken, and the right PIN taken once the wait ends.

#include "ui_lock_screen.h"
#include "ui_update_queue.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/lock_manager_test_access.h"
#include "remote_screen_settings_manager.h"

#include <chrono>
#include <string>

#include "../catch_amalgamated.hpp"

namespace {

lv_obj_t* find_on_top_layer(const char* name) {
    return lv_obj_find_by_name(lv_layer_top(), name);
}

bool shows_wait(const char* left) {
    lv_obj_t* label = find_on_top_layer("lock_error_label");
    return label && std::string(lv_label_get_text(label)).find(left) != std::string::npos;
}

bool keys_disabled() {
    for (const char* key : {"lock_digit_1", "lock_digit_0", "lock_backspace", "lock_confirm"}) {
        lv_obj_t* obj = find_on_top_layer(key);
        if (!obj || !lv_obj_has_state(obj, LV_STATE_DISABLED)) {
            return false;
        }
    }
    return true;
}

} // namespace

TEST_CASE_METHOD(LVGLUITestFixture, "Lock screen counts down a wait and takes no PIN during it",
                 "[lock_screen][lock]") {
    LockManagerFakeClock clock;
    auto& mgr = helix::LockManager::instance();
    REQUIRE(mgr.set_pin("1234"));
    mgr.lock();
    for (int i = 0; i < 5; ++i) {
        mgr.attempt_pin("0000", helix::PinSource::Local);
    }
    REQUIRE(mgr.retry_wait_seconds(helix::PinSource::Local) == 30);

    auto& screen = helix::ui::LockScreenOverlay::instance();
    screen.hide();
    process_lvgl(20);
    screen.show();
    REQUIRE(screen.is_visible());
    CHECK(shows_wait("0:30"));
    CHECK(keys_disabled());

    clock.at += std::chrono::seconds(5);
    for (int d : {1, 2, 3, 4}) {
        screen.on_digit(d);
    }
    screen.on_confirm();
    CHECK(shows_wait("0:25")); // a key refreshes the wait and is not taken
    CHECK(mgr.is_locked());

    clock.at += std::chrono::seconds(25);
    screen.on_digit(1);
    CHECK_FALSE(lv_obj_has_state(find_on_top_layer("lock_digit_1"), LV_STATE_DISABLED));
    for (int d : {2, 3, 4}) {
        screen.on_digit(d);
    }
    screen.on_confirm();
    CHECK_FALSE(mgr.is_locked());
    process_lvgl(20);
    CHECK_FALSE(screen.is_visible());
    helix::ui::UpdateQueue::instance().drain();
}

TEST_CASE_METHOD(LVGLUITestFixture, "Lock screen takes a local PIN through a remote wait",
                 "[lock_screen][lock]") {
    LockManagerFakeClock clock;
    auto& mgr = helix::LockManager::instance();
    REQUIRE(mgr.set_pin("1234"));
    mgr.lock();
    for (int i = 0; i < 5; ++i) {
        mgr.attempt_pin("0000", helix::PinSource::Remote);
    }
    REQUIRE(mgr.retry_wait_seconds(helix::PinSource::Remote) == 30);
    bool remote = true;
    struct RemoteCheck {
        explicit RemoteCheck(bool* r) {
            helix::RemoteScreenSettingsManager::instance().set_remote_input_check(
                [r] { return *r; });
        }
        ~RemoteCheck() {
            helix::RemoteScreenSettingsManager::instance().set_remote_input_check(nullptr);
        }
    } check(&remote);
    const auto tap = [](const char* key) {
        lv_obj_send_event(find_on_top_layer(key), LV_EVENT_CLICKED, nullptr);
    };

    auto& screen = helix::ui::LockScreenOverlay::instance();
    screen.hide();
    process_lvgl(20);
    screen.show();
    REQUIRE(screen.is_visible());
    CHECK_FALSE(lv_obj_has_state(find_on_top_layer("lock_digit_1"), LV_STATE_DISABLED));

    tap("lock_digit_1"); // a browser's key: refused, with its wait
    CHECK(shows_wait("0:30"));

    remote = false;
    for (const char* key : {"lock_digit_1", "lock_digit_2", "lock_digit_3", "lock_digit_4"}) {
        tap(key);
    }
    tap("lock_confirm");
    CHECK_FALSE(mgr.is_locked());
    process_lvgl(20);
    helix::ui::UpdateQueue::instance().drain();
}
