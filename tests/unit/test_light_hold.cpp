// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_light_hold.cpp
 * @brief The chamber light hold: the firmware provider table, the lifecycle rule, and
 *        the controller that switches the light on, holds it and lets it go.
 */

#include "klippy_state.h"
#include "led/light_hold.h"

#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using namespace helix::light_hold;
using helix::KlippyState;
using helix::led::PowerState;
using nlohmann::json;

namespace {

/// A printer with one chamber light, an idle-timer firmware, and the setting on.
struct FakeRig {
    bool enabled = true;
    bool job_active = false;
    std::string light = "output_pin LED";
    PowerState state = PowerState::Off;
    std::string hold = "LED_IDLE_MANAGER_OFF";
    std::string release_cmd = "LED_IDLE_MANAGER_ON";
    std::vector<std::string> gcode;   ///< every G-code sent, in order
    std::vector<std::string> on_sent; ///< lights switched on
    bool user_disabled = false;       ///< the idle timer's picker is on Never
    std::vector<bool> suspends;       ///< each suspend (true) and give-back (false), in order

    LightHoldController ctrl{{
        [this] { return enabled; },
        [this] { return job_active; },
        [this] { return light; },
        [this](const std::string&) { return state; },
        [this](const std::string& id) { on_sent.push_back(id); },
        [this](const std::string& g) { gcode.push_back(g); },
        [this] { return hold; },
        [this] { return release_cmd; },
        [this](bool suspended) { suspends.push_back(suspended); },
        [this] { return user_disabled; },
    }};

    /// The light's status catches up with a command, as a Moonraker frame would.
    void light_reads(PowerState s) {
        state = s;
        ctrl.on_light_state();
    }

    void fail_print() {
        ctrl.on_lifecycle(PrintState::Printing, PrintState::Error);
    }
};

} // namespace

TEST_CASE("light hold: the user switching the held light off ends the hold without relighting it",
          "[light_hold]") {
    FakeRig rig;
    rig.fail_print();
    rig.light_reads(PowerState::On);
    rig.light_reads(PowerState::Off);
    CHECK_FALSE(rig.ctrl.held());
    // The resume command would switch the light straight back on.
    CHECK(rig.gcode == std::vector<std::string>{"LED_IDLE_MANAGER_OFF"});

    SECTION("the firmware timer comes back once the light is on again") {
        rig.light_reads(PowerState::On);
        CHECK(rig.gcode == std::vector<std::string>{"LED_IDLE_MANAGER_OFF", "LED_IDLE_MANAGER_ON"});
        rig.light_reads(PowerState::Off);
        rig.light_reads(PowerState::On);
        CHECK(rig.gcode.size() == 2);
    }
    SECTION("or once the next print is printing") {
        rig.ctrl.on_lifecycle(PrintState::Preparing, PrintState::Printing);
        CHECK(rig.gcode == std::vector<std::string>{"LED_IDLE_MANAGER_OFF", "LED_IDLE_MANAGER_ON"});
    }
}

TEST_CASE("light hold: turning the setting off ends a failure hold", "[light_hold]") {
    FakeRig rig;
    rig.fail_print();
    rig.light_reads(PowerState::On);
    rig.enabled = false;
    rig.ctrl.on_setting_changed();
    CHECK_FALSE(rig.ctrl.held());
    CHECK(rig.gcode.back() == "LED_IDLE_MANAGER_ON");
}

TEST_CASE("light hold: Klipper shutting down mid-job holds; ready again re-asserts the hold",
          "[light_hold]") {
    FakeRig rig;
    rig.job_active = true;
    rig.ctrl.on_klippy_state(KlippyState::SHUTDOWN);
    REQUIRE(rig.ctrl.held());
    rig.light_reads(PowerState::On);

    // A firmware restart clears the light and the firmware's session state.
    rig.job_active = false;
    rig.state = PowerState::Off;
    rig.ctrl.on_klippy_state(KlippyState::READY);
    rig.ctrl.on_light_state();
    CHECK(rig.ctrl.held());
    CHECK(rig.gcode == std::vector<std::string>{"LED_IDLE_MANAGER_OFF", "LED_IDLE_MANAGER_OFF"});
    CHECK(rig.on_sent.size() == 2);
}

TEST_CASE("light hold: a session ending mid-hold gives the firmware timer back",
          "[light_hold][idle_timer]") {
    FakeRig rig;
    rig.fail_print();
    CHECK(rig.suspends == std::vector<bool>{true});
    rig.ctrl.before_disconnect();
    CHECK(rig.gcode == std::vector<std::string>{"LED_IDLE_MANAGER_OFF", "LED_IDLE_MANAGER_ON"});
    CHECK(rig.suspends == std::vector<bool>{true, false});
    CHECK(rig.on_sent.size() == 1); // the light is left as it is

    rig.ctrl.before_disconnect();
    CHECK(rig.gcode.size() == 2);
}

TEST_CASE("light hold: giving the timer back leaves a timer the user turned off alone",
          "[light_hold][idle_timer]") {
    FakeRig rig;
    rig.user_disabled = true;
    rig.fail_print();
    rig.ctrl.on_lifecycle(PrintState::Error, PrintState::Printing);
    CHECK(rig.gcode == std::vector<std::string>{"LED_IDLE_MANAGER_OFF"});
    CHECK(rig.suspends == std::vector<bool>{true, false});

    FakeRig held;
    held.user_disabled = true;
    held.fail_print();
    held.ctrl.before_disconnect();
    CHECK(held.gcode == std::vector<std::string>{"LED_IDLE_MANAGER_OFF"});
}
