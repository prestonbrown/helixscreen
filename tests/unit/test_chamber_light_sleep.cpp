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

TEST_CASE("chamber light sleep: sleeping arms one timer for the delay, and the delay switches off",
          "[chamber_light_sleep]") {
    FakeRig rig;
    rig.sleep();
    REQUIRE(rig.scheduled == std::vector<uint32_t>{300000});
    CHECK(rig.sent.empty());

    rig.follower.fire();
    CHECK(rig.sent == std::vector<bool>{false});
    CHECK(rig.follower.holding_light_off());

    rig.follower.fire(); // a stray second expiry does nothing
    CHECK(rig.sent.size() == 1);
}

TEST_CASE("chamber light sleep: no timer is armed while the setting is off or the display is awake",
          "[chamber_light_sleep]") {
    FakeRig rig;
    rig.enabled = false;
    rig.sleep();
    rig.wake();
    CHECK(rig.scheduled.empty());
    CHECK(rig.cancels == 0);

    rig.enabled = true;
    rig.follower.on_setting_changed();
    CHECK(rig.cancels == 0);
}

TEST_CASE("chamber light sleep: waking drops a timer still pending", "[chamber_light_sleep]") {
    FakeRig rig;
    rig.sleep();
    rig.wake();
    CHECK(rig.cancels == 1);
    rig.follower.fire();
    CHECK(rig.sent.empty());
}

TEST_CASE("chamber light sleep: turning the setting off while armed drops the timer",
          "[chamber_light_sleep]") {
    FakeRig rig;
    rig.sleep();
    rig.enabled = false;
    rig.follower.on_setting_changed();
    CHECK(rig.cancels == 1);
    rig.follower.fire();
    CHECK(rig.sent.empty());
}

TEST_CASE("chamber light sleep: waking brings back the look the light had, effects included",
          "[chamber_light_sleep]") {
    FakeRig rig;
    rig.sleep();
    rig.follower.fire();
    REQUIRE(rig.state == PowerState::Off);

    rig.wake();
    REQUIRE(rig.restored.size() == 1);
    CHECK(rig.restored[0].r == 0.6);
    CHECK(rig.restored[0].w == 0.1);
    CHECK(rig.restored[0].effects == std::vector<std::string>{"led_effect glow"});
    CHECK_FALSE(rig.follower.holding_light_off());
}

TEST_CASE("chamber light sleep: waking before the delay changes nothing", "[chamber_light_sleep]") {
    FakeRig rig;
    rig.sleep();
    rig.wake();
    CHECK(rig.sent.empty());
    CHECK(rig.restored.empty());
}

TEST_CASE("chamber light sleep: a busy printer keeps the light on", "[chamber_light_sleep]") {
    FakeRig rig;
    rig.sleep();
    rig.busy = true; // a print, or Klipper's idle_timeout in Printing
    rig.follower.fire();
    CHECK(rig.sent.empty());

    // The attempt is spent: the printer going quiet later does not switch the light off.
    rig.busy = false;
    rig.follower.fire();
    CHECK(rig.sent.empty());
}

TEST_CASE("chamber light sleep: a held light stays on through the sleep", "[chamber_light_sleep]") {
    FakeRig rig;
    rig.held = true; // after a stopped print, or in service mode
    rig.sleep();
    rig.follower.fire();
    CHECK(rig.sent.empty());
    CHECK_FALSE(rig.follower.holding_light_off());
}

TEST_CASE("chamber light sleep: a light already off or unknown is left alone",
          "[chamber_light_sleep]") {
    for (PowerState state : {PowerState::Off, PowerState::Unknown}) {
        FakeRig rig;
        rig.state = state;
        rig.sleep();
        rig.follower.fire();
        rig.wake();
        CHECK(rig.sent.empty());
        CHECK(rig.restored.empty());
    }
}

TEST_CASE("chamber light sleep: the setting off does nothing", "[chamber_light_sleep]") {
    FakeRig rig;
    rig.enabled = false;
    rig.sleep();
    rig.follower.fire();
    rig.wake();
    CHECK(rig.sent.empty());
}

TEST_CASE("chamber light sleep: a printer with no chamber light is left alone",
          "[chamber_light_sleep]") {
    FakeRig rig;
    rig.light.clear();
    rig.sleep();
    rig.follower.fire();
    CHECK(rig.sent.empty());
}

TEST_CASE("chamber light sleep: a light the user switched on during the sleep is not touched again",
          "[chamber_light_sleep]") {
    FakeRig rig;
    rig.sleep();
    rig.follower.fire();
    rig.state = PowerState::On; // switched from a phone
    rig.wake();
    CHECK(rig.restored.empty());
    CHECK_FALSE(rig.follower.holding_light_off());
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

TEST_CASE("chamber light sleep: the dropdown index maps to its delay and is held to range",
          "[chamber_light_sleep]") {
    CHECK(chamber_light_sleep_delay_sec(0) == 60);
    CHECK(chamber_light_sleep_delay_sec(kChamberLightSleepDefaultDelayIndex) == 300);
    CHECK(chamber_light_sleep_delay_sec(4) == 3600);
    CHECK(chamber_light_sleep_delay_sec(-3) == 60);
    CHECK(chamber_light_sleep_delay_sec(99) == 3600);
}
