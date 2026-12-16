// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_display_sleep_report.cpp
 * @brief Reporting display sleep and wake to firmware that acts on the screen state.
 *
 * Generic code asks helix::light_hold for the G-code and never names a firmware;
 * these tests reach a firmware only through a printer's objects list.
 */

#include "led/chamber_light_sleep.h"
#include "led/light_hold.h"
#include "printer_discovery.h"

#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using helix::PrinterDiscovery;
using helix::led::ChamberLightSleepFollower;
using helix::led::LightLook;
using helix::led::PowerState;
using helix::light_hold::SleepReporter;
using nlohmann::json;

namespace {

PrinterDiscovery printer_with_objects(std::initializer_list<const char*> extra) {
    json objects = json::array({"gcode_move", "toolhead", "print_stats"});
    for (const char* o : extra) {
        objects.push_back(o);
    }
    PrinterDiscovery hw;
    hw.parse_objects(objects);
    return hw;
}

/// The part of a QIDI Q2's objects list (firmware 01.01.02.01) that carries its
/// screen-state hook: the macro and the one smart pin, the caselight.
PrinterDiscovery qidi_q2() {
    return printer_with_objects({"gcode_macro SMART_STATUS", "output_pin caselight",
                                 "smart_output_pin caselight", "save_variables"});
}

/// A reporter whose firmware answers with @p sleep / @p wake, recording what it sends.
struct Harness {
    std::string sleep_cmd;
    std::string wake_cmd;
    bool connected = true;
    bool held = false;
    std::vector<std::string> sent;
    SleepReporter reporter{{
        [this](bool sleeping) { return sleeping ? sleep_cmd : wake_cmd; },
        [this] { return held; },
        [this](const std::string& gcode) {
            if (!connected) {
                return false;
            }
            sent.push_back(gcode);
            return true;
        },
    }};
};

} // namespace

TEST_CASE("display sleep report: a QIDI printer reports the screen through SMART_STATUS",
          "[display_sleep_report]") {
    PrinterDiscovery hw = qidi_q2();
    CHECK(helix::light_hold::display_sleep_gcode(hw) == "SMART_STATUS SCREEN=0");
    CHECK(helix::light_hold::display_wake_gcode(hw) == "SMART_STATUS SCREEN=1");
    CHECK_FALSE(helix::light_hold::provider_name(hw).empty());
}

TEST_CASE("display sleep report: a QIDI printer has no idle light timer to suspend",
          "[display_sleep_report]") {
    PrinterDiscovery hw = qidi_q2();
    CHECK(helix::light_hold::hold_gcode(hw).empty());
    CHECK(helix::light_hold::release_gcode(hw).empty());
}

TEST_CASE("display sleep report: a plain printer reports nothing", "[display_sleep_report]") {
    PrinterDiscovery hw = printer_with_objects({"gcode_macro START_PRINT", "output_pin caselight"});
    CHECK(helix::light_hold::display_sleep_gcode(hw).empty());
    CHECK(helix::light_hold::display_wake_gcode(hw).empty());
    CHECK(helix::light_hold::provider_name(hw).empty());
}

TEST_CASE("display sleep report: an idle-timer firmware reports no screen state",
          "[display_sleep_report]") {
    PrinterDiscovery hw = printer_with_objects({"led_idle_manager"});
    REQUIRE_FALSE(helix::light_hold::hold_gcode(hw).empty());
    CHECK(helix::light_hold::display_sleep_gcode(hw).empty());
    CHECK(helix::light_hold::display_wake_gcode(hw).empty());
}

TEST_CASE("display sleep report: a SMART_STATUS macro alone is not QIDI's",
          "[display_sleep_report]") {
    // Without QIDI's smart_output_pin module nothing listens for the event the macro
    // raises, and a user macro of that name could do anything with SCREEN=0.
    PrinterDiscovery hw = printer_with_objects({"gcode_macro SMART_STATUS"});
    CHECK(helix::light_hold::display_sleep_gcode(hw).empty());
    CHECK(helix::light_hold::display_wake_gcode(hw).empty());
}

TEST_CASE("display sleep report: smart_output_pin without the macro reports nothing",
          "[display_sleep_report]") {
    PrinterDiscovery hw = printer_with_objects({"smart_output_pin caselight"});
    CHECK(helix::light_hold::display_sleep_gcode(hw).empty());
}

TEST_CASE("display sleep report: sleep then wake sends both", "[display_sleep_report]") {
    Harness h;
    h.sleep_cmd = "SLEEP";
    h.wake_cmd = "WAKE";
    h.reporter.on_display_sleep(true);
    h.reporter.on_display_sleep(false);
    CHECK(h.sent == std::vector<std::string>{"SLEEP", "WAKE"});
}

TEST_CASE("display sleep report: a wake with no reported sleep sends nothing",
          "[display_sleep_report]") {
    // The wake command switches the light on, so a wake from dim, or the first wake
    // after startup, must not reach the firmware.
    Harness h;
    h.sleep_cmd = "SLEEP";
    h.wake_cmd = "WAKE";
    h.reporter.on_display_sleep(false);
    CHECK(h.sent.empty());
}

TEST_CASE("display sleep report: each sleep is answered by one wake", "[display_sleep_report]") {
    Harness h;
    h.sleep_cmd = "SLEEP";
    h.wake_cmd = "WAKE";
    h.reporter.on_display_sleep(true);
    h.reporter.on_display_sleep(false);
    h.reporter.on_display_sleep(false);
    CHECK(h.sent == std::vector<std::string>{"SLEEP", "WAKE"});
}

TEST_CASE("display sleep report: a sleep that never reached the printer gets no wake",
          "[display_sleep_report]") {
    Harness h;
    h.sleep_cmd = "SLEEP";
    h.wake_cmd = "WAKE";
    h.connected = false;
    h.reporter.on_display_sleep(true);
    h.connected = true;
    h.reporter.on_display_sleep(false);
    CHECK(h.sent.empty());
}

TEST_CASE("display sleep report: a printer with no hook sends nothing", "[display_sleep_report]") {
    Harness h;
    h.reporter.on_display_sleep(true);
    h.reporter.on_display_sleep(false);
    CHECK(h.sent.empty());
}

TEST_CASE("display sleep report: a held light gets no sleep report and no wake",
          "[display_sleep_report]") {
    Harness h;
    h.sleep_cmd = "SLEEP";
    h.wake_cmd = "WAKE";
    h.held = true;
    h.reporter.on_display_sleep(true);
    h.held = false;
    h.reporter.on_display_sleep(false);
    CHECK(h.sent.empty());

    // The next sleep without a hold is reported as usual.
    h.reporter.on_display_sleep(true);
    CHECK(h.sent == std::vector<std::string>{"SLEEP"});
}

namespace {

/// A QIDI caselight driven by the reporter's SMART_STATUS and the opt-in sleep
/// follower at once. The firmware half models smart_output_pin's ui:sleep handler on
/// an idle printer: in smart mode SCREEN=0 switches the light off and SCREEN=1 on;
/// in manual mode it does nothing.
struct QidiRig {
    bool smart_mode = true;
    PowerState light = PowerState::On;
    std::vector<std::string> writes; ///< every command that switched the light, by source
    bool timer_armed = false;

    void firmware(const std::string& gcode) {
        if (!smart_mode) {
            return;
        }
        if (gcode == "SMART_STATUS SCREEN=0") {
            light = PowerState::Off;
            writes.push_back("firmware off");
        } else if (gcode == "SMART_STATUS SCREEN=1") {
            light = PowerState::On;
            writes.push_back("firmware on");
        }
    }

    PrinterDiscovery hw = qidi_q2();
    SleepReporter reporter{{
        [this](bool sleeping) {
            return sleeping ? helix::light_hold::display_sleep_gcode(hw)
                            : helix::light_hold::display_wake_gcode(hw);
        },
        [] { return false; },
        [this](const std::string& gcode) {
            firmware(gcode);
            return true;
        },
    }};
    ChamberLightSleepFollower follower{{
        [] { return true; },
        [] { return 300; },
        [] { return false; },
        [] { return false; },
        [] { return std::string("output_pin caselight"); },
        [this](const std::string&) { return light; },
        [](const std::string&) { return LightLook{}; },
        [this](const std::string&) {
            light = PowerState::Off;
            writes.push_back("follower off");
        },
        [this](const std::string&, const LightLook&) {
            light = PowerState::On;
            writes.push_back("follower on");
        },
        [this](uint32_t) { timer_armed = true; },
        [this] { timer_armed = false; },
    }};

    /// The display's sleep callback, in the order the app registers them.
    void display(bool sleeping) {
        reporter.on_display_sleep(sleeping);
        follower.on_display_sleep(sleeping);
    }
    void delay_passes() {
        REQUIRE(timer_armed);
        timer_armed = false;
        follower.fire();
    }
};

} // namespace

TEST_CASE("display sleep report: in smart mode the firmware switches the light and the "
          "follower stands aside",
          "[display_sleep_report][chamber_light_sleep]") {
    QidiRig rig;
    rig.display(true);
    CHECK(rig.light == PowerState::Off);
    rig.delay_passes();
    CHECK(rig.light == PowerState::Off);
    rig.display(false);
    CHECK(rig.light == PowerState::On);
    CHECK(rig.writes == std::vector<std::string>{"firmware off", "firmware on"});
}

TEST_CASE("display sleep report: in manual mode the follower switches the light alone",
          "[display_sleep_report][chamber_light_sleep]") {
    QidiRig rig;
    rig.smart_mode = false;
    rig.display(true);
    CHECK(rig.light == PowerState::On);
    rig.delay_passes();
    CHECK(rig.light == PowerState::Off);
    rig.display(false);
    CHECK(rig.light == PowerState::On);
    CHECK(rig.writes == std::vector<std::string>{"follower off", "follower on"});
}

TEST_CASE("display sleep report: a light switched on during sleep goes off once and comes "
          "back on once",
          "[display_sleep_report][chamber_light_sleep]") {
    QidiRig rig;
    rig.display(true);
    REQUIRE(rig.light == PowerState::Off);
    rig.light = PowerState::On; // someone switches it on from another client
    rig.delay_passes();
    CHECK(rig.light == PowerState::Off);
    rig.display(false);
    CHECK(rig.light == PowerState::On);
    CHECK(rig.writes == std::vector<std::string>{"firmware off", "follower off", "firmware on"});
}
