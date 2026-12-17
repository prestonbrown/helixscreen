// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_light_hold.cpp
 * @brief The chamber light hold: the firmware provider table, the lifecycle rule, and
 *        the controller that switches the light on, holds it and lets it go.
 */

#include "klippy_state.h"
#include "led/light_hold.h"
#include "printer_discovery.h"

#include <algorithm>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using namespace helix::light_hold;
using helix::KlippyState;
using helix::PrinterDiscovery;
using helix::led::PowerState;
using nlohmann::json;

namespace {

PrinterDiscovery printer_with_objects(const json& objects) {
    PrinterDiscovery hw;
    hw.parse_objects(objects);
    return hw;
}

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

// ---------------------------------------------------------------------------
// Provider table
// ---------------------------------------------------------------------------

TEST_CASE("light hold: a printer with led_idle_manager gets its suspend and resume commands",
          "[light_hold]") {
    auto hw = printer_with_objects(
        json::array({"toolhead", "print_stats", "output_pin LED", "led_idle_manager"}));
    CHECK(hold_gcode(hw) == "LED_IDLE_MANAGER_OFF");
    CHECK(release_gcode(hw) == "LED_IDLE_MANAGER_ON");
    CHECK_FALSE(provider_name(hw).empty());
}

TEST_CASE("light hold: a printer without an idle light timer gets no commands", "[light_hold]") {
    auto hw = printer_with_objects(json::array({"toolhead", "print_stats", "output_pin LED"}));
    CHECK(hold_gcode(hw).empty());
    CHECK(release_gcode(hw).empty());
    CHECK(provider_name(hw).empty());
}

// ---------------------------------------------------------------------------
// Lifecycle rule
// ---------------------------------------------------------------------------

TEST_CASE("light hold: a job that stops holds; a start or resume releases", "[light_hold]") {
    struct Row {
        PrintState prev;
        PrintState now;
        Trigger want;
    };
    const Row rows[] = {
        {PrintState::Printing, PrintState::Paused, Trigger::Hold},
        {PrintState::Printing, PrintState::Error, Trigger::Hold},
        {PrintState::Printing, PrintState::Cancelled, Trigger::Hold},
        {PrintState::Paused, PrintState::Cancelled, Trigger::Hold},
        {PrintState::Preparing, PrintState::Cancelled, Trigger::Hold},
        // A finished print is not a failure.
        {PrintState::Printing, PrintState::Complete, Trigger::None},
        // A terminal state that no job led into is an old one read again (a reconnect).
        {PrintState::Idle, PrintState::Cancelled, Trigger::None},
        {PrintState::Idle, PrintState::Error, Trigger::None},
        {PrintState::Complete, PrintState::Error, Trigger::None},
        {PrintState::Idle, PrintState::Preparing, Trigger::Release},
        {PrintState::Cancelled, PrintState::Printing, Trigger::Release},
        {PrintState::Paused, PrintState::Printing, Trigger::Release},
        {PrintState::Printing, PrintState::Printing, Trigger::None},
        {PrintState::Error, PrintState::Idle, Trigger::None},
    };
    for (const auto& r : rows) {
        CAPTURE(static_cast<int>(r.prev), static_cast<int>(r.now));
        CHECK(lifecycle_trigger(r.prev, r.now) == r.want);
    }
}

// ---------------------------------------------------------------------------
// Controller
// ---------------------------------------------------------------------------

TEST_CASE("light hold: a failed print switches the light on and suspends the firmware timer",
          "[light_hold]") {
    FakeRig rig;
    rig.fail_print();
    CHECK(rig.ctrl.held());
    CHECK(rig.gcode == std::vector<std::string>{"LED_IDLE_MANAGER_OFF"});
    CHECK(rig.on_sent == std::vector<std::string>{"output_pin LED"});
}

TEST_CASE("light hold: a light already on is held without another switch-on", "[light_hold]") {
    FakeRig rig;
    rig.state = PowerState::On;
    rig.ctrl.on_lifecycle(PrintState::Printing, PrintState::Paused);
    CHECK(rig.ctrl.held());
    CHECK(rig.on_sent.empty());
}

TEST_CASE("light hold: with the setting off a failed print leaves the light alone",
          "[light_hold]") {
    FakeRig rig;
    rig.enabled = false;
    rig.fail_print();
    CHECK_FALSE(rig.ctrl.held());
    CHECK(rig.gcode.empty());
    CHECK(rig.on_sent.empty());
}

TEST_CASE("light hold: a printer without an idle timer is held with the light alone",
          "[light_hold]") {
    FakeRig rig;
    rig.hold.clear();
    rig.release_cmd.clear();
    rig.fail_print();
    REQUIRE(rig.ctrl.held());
    CHECK(rig.on_sent.size() == 1);
    rig.ctrl.on_lifecycle(PrintState::Idle, PrintState::Preparing);
    CHECK_FALSE(rig.ctrl.held());
    CHECK(rig.gcode.empty());
}

TEST_CASE("light hold: a printer without a chamber light holds nothing", "[light_hold]") {
    FakeRig rig;
    rig.light.clear();
    rig.fail_print();
    CHECK_FALSE(rig.ctrl.held());
    CHECK(rig.gcode.empty());
}

TEST_CASE("light hold: a print start drops the hold; printing gives the firmware timer back",
          "[light_hold]") {
    FakeRig rig;
    rig.fail_print();
    rig.light_reads(PowerState::On);
    REQUIRE(rig.ctrl.held());

    // Preparing is not yet printing: the resume command would still switch the light on.
    rig.ctrl.on_lifecycle(PrintState::Error, PrintState::Preparing);
    CHECK_FALSE(rig.ctrl.held());
    CHECK(rig.gcode == std::vector<std::string>{"LED_IDLE_MANAGER_OFF"});

    rig.ctrl.on_lifecycle(PrintState::Preparing, PrintState::Printing);
    CHECK(rig.gcode == std::vector<std::string>{"LED_IDLE_MANAGER_OFF", "LED_IDLE_MANAGER_ON"});
}

TEST_CASE("light hold: an aborted start leaves a user-off light's suspend in place",
          "[light_hold]") {
    FakeRig rig;
    rig.fail_print();
    rig.light_reads(PowerState::On);
    rig.light_reads(PowerState::Off);
    rig.ctrl.on_lifecycle(PrintState::Idle, PrintState::Preparing);
    rig.ctrl.on_lifecycle(PrintState::Preparing, PrintState::Cancelled);
    // The canceled start holds again; the resume command never went out.
    CHECK(std::count(rig.gcode.begin(), rig.gcode.end(), "LED_IDLE_MANAGER_ON") == 0);
}

TEST_CASE("light hold: the light reading off before it ever read on is the switch-on in flight",
          "[light_hold]") {
    FakeRig rig;
    rig.fail_print();
    rig.light_reads(PowerState::Off);
    CHECK(rig.ctrl.held());
}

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

TEST_CASE("light hold: a service hold ignores the setting", "[light_hold]") {
    FakeRig rig;
    rig.enabled = false;
    rig.ctrl.hold(Reason::Service);
    REQUIRE(rig.ctrl.held());
    rig.ctrl.on_setting_changed();
    CHECK(rig.ctrl.held());
    rig.ctrl.release(Reason::Service);
    CHECK_FALSE(rig.ctrl.held());
    CHECK(rig.gcode == std::vector<std::string>{"LED_IDLE_MANAGER_OFF", "LED_IDLE_MANAGER_ON"});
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

TEST_CASE("light hold: Klipper shutting down with no job leaves the light alone", "[light_hold]") {
    FakeRig rig;
    rig.ctrl.on_klippy_state(KlippyState::ERROR);
    CHECK_FALSE(rig.ctrl.held());
    rig.ctrl.on_klippy_state(KlippyState::READY);
    CHECK(rig.gcode.empty());
}

TEST_CASE("light hold: with the setting on, every print gives the firmware timer back",
          "[light_hold]") {
    // A fresh session knows nothing of a suspend an earlier one left (Moonraker or this
    // app restarted after the user switched the light off).
    FakeRig rig;
    rig.ctrl.on_lifecycle(PrintState::Preparing, PrintState::Printing);
    CHECK(rig.gcode == std::vector<std::string>{"LED_IDLE_MANAGER_ON"});

    SECTION("but not with the setting off") {
        FakeRig off;
        off.enabled = false;
        off.ctrl.on_lifecycle(PrintState::Preparing, PrintState::Printing);
        CHECK(off.gcode.empty());
    }
}

TEST_CASE("light hold: Klipper ready again keeps a suspend pending", "[light_hold]") {
    // READY also follows a Moonraker restart, where the firmware still holds the suspend.
    FakeRig rig;
    rig.enabled = false;
    rig.ctrl.hold(Reason::Service);
    rig.light_reads(PowerState::On);
    rig.light_reads(PowerState::Off);
    REQUIRE_FALSE(rig.ctrl.held());
    rig.ctrl.on_klippy_state(KlippyState::READY);
    rig.ctrl.on_lifecycle(PrintState::Preparing, PrintState::Printing);
    CHECK(rig.gcode == std::vector<std::string>{"LED_IDLE_MANAGER_OFF", "LED_IDLE_MANAGER_ON"});
}

TEST_CASE("light hold: turning the setting off mid-service-mode keeps the light held",
          "[light_hold]") {
    FakeRig rig;
    rig.ctrl.on_lifecycle(PrintState::Printing, PrintState::Cancelled);
    rig.ctrl.hold(Reason::Service);
    rig.enabled = false;
    rig.ctrl.on_setting_changed();
    CHECK(rig.ctrl.held());
    CHECK(rig.gcode == std::vector<std::string>{"LED_IDLE_MANAGER_OFF"});

    rig.ctrl.release(Reason::Service);
    CHECK_FALSE(rig.ctrl.held());
    CHECK(rig.gcode == std::vector<std::string>{"LED_IDLE_MANAGER_OFF", "LED_IDLE_MANAGER_ON"});
}

TEST_CASE("light hold: leaving service mode keeps an earlier failure hold", "[light_hold]") {
    FakeRig rig;
    rig.ctrl.on_lifecycle(PrintState::Printing, PrintState::Cancelled);
    rig.ctrl.hold(Reason::Service);
    rig.ctrl.release(Reason::Service);
    CHECK(rig.ctrl.held());
    CHECK(rig.gcode == std::vector<std::string>{"LED_IDLE_MANAGER_OFF"});
    CHECK(rig.on_sent.size() == 1);
}

TEST_CASE("light hold: a session ending mid-hold gives the firmware timer back", "[light_hold]") {
    FakeRig rig;
    rig.fail_print();
    rig.ctrl.before_disconnect();
    CHECK(rig.gcode == std::vector<std::string>{"LED_IDLE_MANAGER_OFF", "LED_IDLE_MANAGER_ON"});
    CHECK(rig.on_sent.size() == 1); // the light is left as it is

    rig.ctrl.before_disconnect();
    CHECK(rig.gcode.size() == 2);
}

TEST_CASE("light hold: the timer's suspend and give-back are reported as they are sent",
          "[light_hold][idle_timer]") {
    FakeRig rig;
    rig.fail_print();
    CHECK(rig.suspends == std::vector<bool>{true});

    rig.ctrl.before_disconnect();
    CHECK(rig.suspends == std::vector<bool>{true, false});
}

TEST_CASE("light hold: a printer with no timer commands reports no suspend",
          "[light_hold][idle_timer]") {
    FakeRig rig;
    rig.hold.clear();
    rig.fail_print();
    CHECK(rig.suspends.empty());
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
