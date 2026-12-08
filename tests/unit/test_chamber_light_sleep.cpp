// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "led/chamber_light_sleep.h"

#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix::led;

namespace {

/// A printer with one light the follower can read and switch, and a clock the test moves.
struct FakeRig {
    bool enabled = true;
    int delay_sec = 300;
    bool job = false;
    std::string light = "led chamber_light";
    PowerState state = PowerState::On;
    std::vector<bool> sent;

    ChamberLightSleepFollower follower{{
        [this] { return enabled; },
        [this] { return delay_sec; },
        [this] { return job; },
        [this] { return light; },
        [this](const std::string&) { return state; },
        [this](const std::string&, bool on) {
            sent.push_back(on);
            state = on ? PowerState::On : PowerState::Off;
        },
    }};

    void sleep_at(uint32_t ms) {
        follower.on_display_sleep(true, ms);
    }
    void wake_at(uint32_t ms) {
        follower.on_display_sleep(false, ms);
    }
};

constexpr uint32_t kSec = 1000;

} // namespace

TEST_CASE("chamber light sleep: an idle printer's light goes off once the delay has passed",
          "[chamber_light_sleep]") {
    FakeRig rig;
    rig.sleep_at(10 * kSec);

    rig.follower.tick(10 * kSec + 299 * kSec);
    CHECK(rig.sent.empty());

    rig.follower.tick(10 * kSec + 300 * kSec);
    REQUIRE(rig.sent == std::vector<bool>{false});
    CHECK(rig.follower.holding_light_off());

    rig.follower.tick(10 * kSec + 600 * kSec);
    CHECK(rig.sent.size() == 1);
}

TEST_CASE("chamber light sleep: the delay is measured from the sleep, across a clock wrap",
          "[chamber_light_sleep]") {
    FakeRig rig;
    rig.delay_sec = 60;
    const uint32_t before_wrap = 0xFFFFFFFFu - 30 * kSec;
    rig.sleep_at(before_wrap);
    rig.follower.tick(before_wrap + 59 * kSec);
    CHECK(rig.sent.empty());
    rig.follower.tick(before_wrap + 60 * kSec);
    CHECK(rig.sent == std::vector<bool>{false});
}

TEST_CASE("chamber light sleep: waking puts back a light this switched off",
          "[chamber_light_sleep]") {
    FakeRig rig;
    rig.sleep_at(0);
    rig.follower.tick(300 * kSec);
    REQUIRE(rig.state == PowerState::Off);

    rig.wake_at(400 * kSec);
    CHECK(rig.sent == std::vector<bool>{false, true});
    CHECK(rig.state == PowerState::On);
    CHECK_FALSE(rig.follower.holding_light_off());
}

TEST_CASE("chamber light sleep: waking before the delay changes nothing", "[chamber_light_sleep]") {
    FakeRig rig;
    rig.sleep_at(0);
    rig.follower.tick(100 * kSec);
    rig.wake_at(120 * kSec);
    rig.follower.tick(1000 * kSec);
    CHECK(rig.sent.empty());
}

TEST_CASE("chamber light sleep: a job holding the machine keeps the light on",
          "[chamber_light_sleep]") {
    FakeRig rig;
    rig.sleep_at(0);
    rig.job = true;
    rig.follower.tick(300 * kSec);
    CHECK(rig.sent.empty());

    // The one attempt is spent: a print ending later does not switch the light off.
    rig.job = false;
    rig.follower.tick(900 * kSec);
    CHECK(rig.sent.empty());
}

TEST_CASE("chamber light sleep: a job that starts before the delay ends is rechecked at the end",
          "[chamber_light_sleep]") {
    FakeRig rig;
    rig.sleep_at(0);
    rig.follower.tick(100 * kSec);
    rig.job = true;
    rig.follower.tick(300 * kSec);
    CHECK(rig.sent.empty());
}

TEST_CASE("chamber light sleep: a light already off is left alone and stays off on wake",
          "[chamber_light_sleep]") {
    FakeRig rig;
    rig.state = PowerState::Off;
    rig.sleep_at(0);
    rig.follower.tick(300 * kSec);
    rig.wake_at(400 * kSec);
    CHECK(rig.sent.empty());
    CHECK(rig.state == PowerState::Off);
}

TEST_CASE("chamber light sleep: a light whose state is unknown is left alone",
          "[chamber_light_sleep]") {
    FakeRig rig;
    rig.state = PowerState::Unknown;
    rig.sleep_at(0);
    rig.follower.tick(300 * kSec);
    CHECK(rig.sent.empty());
}

TEST_CASE("chamber light sleep: the setting off does nothing", "[chamber_light_sleep]") {
    FakeRig rig;
    rig.enabled = false;
    rig.sleep_at(0);
    rig.follower.tick(3600 * kSec);
    rig.wake_at(3700 * kSec);
    CHECK(rig.sent.empty());
}

TEST_CASE("chamber light sleep: switching the setting off during the sleep stops the switch-off",
          "[chamber_light_sleep]") {
    FakeRig rig;
    rig.sleep_at(0);
    rig.enabled = false;
    rig.follower.tick(300 * kSec);
    CHECK(rig.sent.empty());
}

TEST_CASE("chamber light sleep: a printer with no chamber light is left alone",
          "[chamber_light_sleep]") {
    FakeRig rig;
    rig.light.clear();
    rig.sleep_at(0);
    rig.follower.tick(300 * kSec);
    CHECK(rig.sent.empty());
}

TEST_CASE("chamber light sleep: a light the user switched on during the sleep is not touched again",
          "[chamber_light_sleep]") {
    FakeRig rig;
    rig.sleep_at(0);
    rig.follower.tick(300 * kSec);
    REQUIRE(rig.sent == std::vector<bool>{false});

    rig.state = PowerState::On; // switched from a phone
    rig.wake_at(500 * kSec);
    CHECK(rig.sent == std::vector<bool>{false});
    CHECK_FALSE(rig.follower.holding_light_off());
}

TEST_CASE("chamber light sleep: a second wake does not switch the light on again",
          "[chamber_light_sleep]") {
    FakeRig rig;
    rig.sleep_at(0);
    rig.follower.tick(300 * kSec);
    rig.wake_at(400 * kSec);
    rig.state = PowerState::Off; // the user switches it off by hand
    rig.wake_at(500 * kSec);
    CHECK(rig.sent == std::vector<bool>{false, true});
}

TEST_CASE("chamber light sleep: each sleep gets its own delay", "[chamber_light_sleep]") {
    FakeRig rig;
    rig.sleep_at(0);
    rig.follower.tick(300 * kSec);
    rig.wake_at(400 * kSec);
    rig.sent.clear();

    rig.sleep_at(1000 * kSec);
    rig.follower.tick(1299 * kSec);
    CHECK(rig.sent.empty());
    rig.follower.tick(1300 * kSec);
    CHECK(rig.sent == std::vector<bool>{false});
}

TEST_CASE("chamber light sleep: the dropdown index maps to its delay and is held to range",
          "[chamber_light_sleep]") {
    CHECK(chamber_light_sleep_delay_sec(0) == 60);
    CHECK(chamber_light_sleep_delay_sec(kChamberLightSleepDefaultDelayIndex) == 300);
    CHECK(chamber_light_sleep_delay_sec(4) == 3600);
    CHECK(chamber_light_sleep_delay_sec(-3) == 60);
    CHECK(chamber_light_sleep_delay_sec(99) == 3600);
}
