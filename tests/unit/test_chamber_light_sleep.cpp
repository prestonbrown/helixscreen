// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "led/chamber_light_sleep.h"

#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix::led;

namespace {

/// A printer with one light the follower reads and switches, and a timer the test fires.
struct FakeRig {
    bool enabled = true;
    int delay_sec = 300;
    bool busy = false;
    bool held = false;
    std::string light = "neopixel chamber_light";
    PowerState state = PowerState::On;
    LightLook look{true, 0.6, 0.5, 0.2, 0.1, {"led_effect glow"}};
    std::vector<bool> sent;          ///< power commands: false = off
    std::vector<LightLook> restored; ///< looks handed back on wake
    std::vector<uint32_t> scheduled; ///< delays asked for, ms
    int cancels = 0;

    ChamberLightSleepFollower follower{{
        [this] { return enabled; },
        [this] { return delay_sec; },
        [this] { return busy; },
        [this] { return held; },
        [this] { return light; },
        [this](const std::string&) { return state; },
        [this](const std::string&) { return look; },
        [this](const std::string&) {
            sent.push_back(false);
            state = PowerState::Off;
        },
        [this](const std::string&, const LightLook& l) {
            restored.push_back(l);
            state = PowerState::On;
        },
        [this](uint32_t ms) { scheduled.push_back(ms); },
        [this] { ++cancels; },
    }};

    void sleep() {
        follower.on_display_sleep(true);
    }
    void wake() {
        follower.on_display_sleep(false);
    }
};

} // namespace

TEST_CASE("chamber light sleep: waking drops a timer still pending", "[chamber_light_sleep]") {
    FakeRig rig;
    rig.sleep();
    rig.wake();
    CHECK(rig.cancels == 1);
    rig.follower.fire();
    CHECK(rig.sent.empty());
}

TEST_CASE("chamber light sleep: a second wake does not switch the light on again",
          "[chamber_light_sleep]") {
    FakeRig rig;
    rig.sleep();
    rig.follower.fire();
    rig.wake();
    rig.state = PowerState::Off; // the user switches it off by hand
    rig.wake();
    CHECK(rig.restored.size() == 1);
}

TEST_CASE("chamber light sleep: each sleep arms its own timer", "[chamber_light_sleep]") {
    FakeRig rig;
    rig.sleep();
    rig.follower.fire();
    rig.wake();
    rig.delay_sec = 60;
    rig.sleep();
    CHECK(rig.scheduled == std::vector<uint32_t>{300000, 60000});
    rig.follower.fire();
    CHECK(rig.sent.size() == 2);
}
