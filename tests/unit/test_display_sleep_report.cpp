// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_display_sleep_report.cpp
 * @brief Reporting display sleep and wake to firmware that acts on the screen state.
 *
 * Generic code asks helix::light_hold for the G-code and never names a firmware;
 * these tests reach a firmware only through a printer's objects list.
 */

#include "../lvgl_test_fixture.h"
#include "chamber_light_sleep_wiring.h"
#include "connection_state.h"
#include "core/update_queue.h"
#include "klippy_state.h"
#include "led/chamber_light_sleep.h"
#include "led/light_hold.h"
#include "printer_discovery.h"
#include "printer_network_state.h"
#include "printer_state.h"

#include <optional>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using helix::ConnectionState;
using helix::KlippyState;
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
    bool busy = false;
    bool held = false;
    bool light_off = false;
    bool ready = true;
    bool connected = true;
    std::vector<std::string> sent;
    SleepReporter reporter{{
        [this](bool sleeping) { return sleeping ? sleep_cmd : wake_cmd; },
        [this] { return busy; },
        [this] { return held; },
        [this] { return light_off; },
        [this] { return ready; },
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

TEST_CASE("display sleep report: a busy printer gets no sleep report and no wake",
          "[display_sleep_report]") {
    // SCREEN=0 mid-print switches QIDI's light off for the rest of the print.
    Harness h;
    h.sleep_cmd = "SLEEP";
    h.wake_cmd = "WAKE";
    h.busy = true;
    h.reporter.on_display_sleep(true);
    h.busy = false;
    h.reporter.on_display_sleep(false);
    CHECK(h.sent.empty());
}

TEST_CASE("display sleep report: a light already off stays off through sleep and wake",
          "[display_sleep_report]") {
    // The wake would switch on a light the user switched off.
    Harness h;
    h.sleep_cmd = "SLEEP";
    h.wake_cmd = "WAKE";
    h.light_off = true;
    h.reporter.on_display_sleep(true);
    h.reporter.on_display_sleep(false);
    CHECK(h.sent.empty());
}

TEST_CASE("display sleep report: a light switched on during sleep is still woken",
          "[display_sleep_report]") {
    Harness h;
    h.sleep_cmd = "SLEEP";
    h.wake_cmd = "WAKE";
    h.reporter.on_display_sleep(true);
    h.light_off = false; // the firmware switched it off, then someone switched it on
    h.reporter.on_display_sleep(false);
    CHECK(h.sent == std::vector<std::string>{"SLEEP", "WAKE"});
}

namespace {

/// A reporter fed by a real PrinterState's connection and Klipper subjects, as the
/// app wires it, recording what it sends.
struct LiveHarness {
    LVGLTestFixture lvgl;
    helix::PrinterState state;
    bool connected = true; ///< whether a send reaches the socket
    std::vector<std::string> sent;
    SleepReporter reporter{{
        [](bool sleeping) { return std::string(sleeping ? "SLEEP" : "WAKE"); },
        [] { return false; },
        [] { return false; },
        [] { return false; },
        [this] { return helix::printer_takes_gcode(state); },
        [this](const std::string& gcode) {
            if (!connected) {
                return false;
            }
            sent.push_back(gcode);
            return true;
        },
    }};
    std::optional<helix::SleepReportFeed> feed;

    LiveHarness() {
        state.init_subjects(false);
        set_socket(ConnectionState::CONNECTED);
        set_klippy(KlippyState::READY);
        feed.emplace(reporter, state, "alpha");
        settle();
    }
    ~LiveHarness() {
        settle();
    }

    void settle() {
        helix::ui::UpdateQueue::instance().drain_until_empty();
    }
    void set_socket(ConnectionState c) {
        state.network_state().set_printer_connection_state_internal(static_cast<int>(c), "");
        connected = c == ConnectionState::CONNECTED;
        settle();
    }
    void set_klippy(KlippyState k) {
        state.network_state().set_klippy_state_internal(k);
        settle();
    }
};

} // namespace

TEST_CASE("display sleep report: a sleep while Klipper is not ready gets no wake",
          "[display_sleep_report]") {
    // Klipper refuses G-code while shut down; a wake after the restart would switch
    // the light on with nothing to answer.
    LiveHarness h;
    h.set_klippy(KlippyState::SHUTDOWN);
    h.reporter.on_display_sleep(true);
    h.set_klippy(KlippyState::READY);
    h.reporter.on_display_sleep(false);
    CHECK(h.sent.empty());
}

TEST_CASE("display sleep report: a wake owed across a Klipper restart goes out when it is ready",
          "[display_sleep_report]") {
    LiveHarness h;
    h.reporter.on_display_sleep(true);
    h.set_klippy(KlippyState::STARTUP);
    h.reporter.on_display_sleep(false);
    REQUIRE(h.sent == std::vector<std::string>{"SLEEP"});

    h.set_klippy(KlippyState::READY);
    CHECK(h.sent == std::vector<std::string>{"SLEEP", "WAKE"});
}

TEST_CASE("display sleep report: a wake owed across a socket drop goes out on reconnect",
          "[display_sleep_report]") {
    // Moonraker restarts with Klipper ready throughout, so Klipper's state never
    // changes: only the reconnect can pay the wake.
    LiveHarness h;
    h.reporter.on_display_sleep(true);
    h.set_socket(ConnectionState::RECONNECTING);
    h.reporter.on_display_sleep(false);
    REQUIRE(h.sent == std::vector<std::string>{"SLEEP"});

    h.set_socket(ConnectionState::CONNECTED);
    CHECK(h.sent == std::vector<std::string>{"SLEEP", "WAKE"});
}

TEST_CASE("display sleep report: an owed wake waits while the display sleeps again",
          "[display_sleep_report]") {
    LiveHarness h;
    h.reporter.on_display_sleep(true);
    h.set_socket(ConnectionState::RECONNECTING);
    h.reporter.on_display_sleep(false);
    h.reporter.on_display_sleep(true); // the firmware still has the screen dark
    h.set_socket(ConnectionState::CONNECTED);
    REQUIRE(h.sent == std::vector<std::string>{"SLEEP"});
    h.reporter.on_display_sleep(false);
    CHECK(h.sent == std::vector<std::string>{"SLEEP", "WAKE"});
}

TEST_CASE("display sleep report: a wake owed to one printer is not sent to the next",
          "[display_sleep_report]") {
    LiveHarness h;
    h.reporter.on_display_sleep(true);
    h.set_socket(ConnectionState::RECONNECTING);
    h.reporter.on_display_sleep(false);
    REQUIRE(h.sent == std::vector<std::string>{"SLEEP"});

    // The next session is another printer's.
    h.feed.emplace(h.reporter, h.state, "beta");
    h.set_socket(ConnectionState::CONNECTED);
    CHECK(h.sent == std::vector<std::string>{"SLEEP"});
    h.reporter.on_display_sleep(true);
    h.reporter.on_display_sleep(false);
    CHECK(h.sent == std::vector<std::string>{"SLEEP", "SLEEP", "WAKE"});
}

TEST_CASE("display sleep report: a rebuilt session of the same printer still gets its wake",
          "[display_sleep_report]") {
    // Reconnecting the same printer from the picker rebuilds the session: its
    // subjects are torn down and made again under a live feed.
    LiveHarness h;
    h.reporter.on_display_sleep(true);
    h.set_socket(ConnectionState::RECONNECTING);
    h.reporter.on_display_sleep(false);
    REQUIRE(h.sent == std::vector<std::string>{"SLEEP"});

    h.state.deinit_subjects();
    h.state.init_subjects(false);
    h.set_socket(ConnectionState::CONNECTED);
    h.set_klippy(KlippyState::READY);
    REQUIRE(h.sent == std::vector<std::string>{"SLEEP"});

    // The rebuilt session's discovery binds a feed for the same printer.
    h.feed.emplace(h.reporter, h.state, "alpha");
    h.settle();
    CHECK(h.sent == std::vector<std::string>{"SLEEP", "WAKE"});
}

TEST_CASE("display sleep report: a wake waits for discovery to name the firmware",
          "[display_sleep_report]") {
    // Mid-rebuild the printer's objects are not known yet, so there is no wake G-code.
    Harness h;
    h.sleep_cmd = "SLEEP";
    h.wake_cmd = "WAKE";
    h.reporter.on_display_sleep(true);
    h.wake_cmd.clear();
    h.reporter.on_display_sleep(false);
    REQUIRE(h.sent == std::vector<std::string>{"SLEEP"});

    h.wake_cmd = "WAKE";
    h.reporter.on_printer_ready();
    CHECK(h.sent == std::vector<std::string>{"SLEEP", "WAKE"});
}

TEST_CASE(
    "display sleep report: Klipper's last state is not read as ready while the socket is down",
    "[display_sleep_report]") {
    LiveHarness h;
    REQUIRE(helix::printer_takes_gcode(h.state));
    h.set_socket(ConnectionState::RECONNECTING);
    CHECK_FALSE(helix::printer_takes_gcode(h.state));
}

namespace {

/// A QIDI caselight driven by the reporter's SMART_STATUS and the opt-in sleep follower
/// at once. The firmware half models smart_output_pin's ui:sleep handler on an idle
/// printer: in smart mode SCREEN=0 switches the light off and SCREEN=1 on; in manual
/// mode it does nothing. A command takes effect at the printer when sent, but the
/// power both halves read is what Klipper last reported, which changes only at
/// klipper_reports(), as LedController's does.
struct QidiRig {
    bool smart_mode = true;
    PowerState printer_light = PowerState::On; ///< the pin itself
    PowerState reported = PowerState::On;      ///< what the app last heard
    std::vector<std::string> writes;           ///< every command that switched the light
    bool timer_armed = false;

    void set_light(PowerState state, const char* who) {
        printer_light = state;
        writes.push_back(who);
    }
    void klipper_reports() {
        reported = printer_light;
    }
    void firmware(const std::string& gcode) {
        if (!smart_mode) {
            return;
        }
        if (gcode == "SMART_STATUS SCREEN=0") {
            set_light(PowerState::Off, "firmware off");
        } else if (gcode == "SMART_STATUS SCREEN=1") {
            set_light(PowerState::On, "firmware on");
        }
    }

    PrinterDiscovery hw = qidi_q2();
    SleepReporter reporter{{
        [this](bool sleeping) {
            return sleeping ? helix::light_hold::display_sleep_gcode(hw)
                            : helix::light_hold::display_wake_gcode(hw);
        },
        [] { return false; },
        [] { return false; },
        [this] { return reported == PowerState::Off; },
        [] { return true; },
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
        [this](const std::string&) { return reported; },
        [](const std::string&) { return LightLook{}; },
        [this](const std::string&) { set_light(PowerState::Off, "follower off"); },
        [this](const std::string&, const LightLook&) { set_light(PowerState::On, "follower on"); },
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
    rig.klipper_reports();
    rig.delay_passes();
    rig.display(false);
    rig.klipper_reports();
    CHECK(rig.printer_light == PowerState::On);
    CHECK(rig.writes == std::vector<std::string>{"firmware off", "firmware on"});
}

TEST_CASE("display sleep report: in manual mode the follower switches the light alone",
          "[display_sleep_report][chamber_light_sleep]") {
    QidiRig rig;
    rig.smart_mode = false;
    rig.display(true);
    rig.klipper_reports();
    rig.delay_passes();
    rig.klipper_reports();
    REQUIRE(rig.printer_light == PowerState::Off);
    rig.display(false);
    rig.klipper_reports();
    CHECK(rig.printer_light == PowerState::On);
    CHECK(rig.writes == std::vector<std::string>{"follower off", "follower on"});
}

TEST_CASE("display sleep report: a light switched on during sleep goes off once and ends on",
          "[display_sleep_report][chamber_light_sleep]") {
    QidiRig rig;
    rig.display(true);
    rig.klipper_reports();
    REQUIRE(rig.reported == PowerState::Off);
    rig.set_light(PowerState::On, "user on"); // from another client
    rig.klipper_reports();
    rig.delay_passes();
    rig.klipper_reports();
    rig.display(false);
    rig.klipper_reports();
    CHECK(rig.printer_light == PowerState::On);
    // Both halves switch it on at the wake: the follower still reads the off it
    // caused, since the firmware's switch-on has not been reported yet. Two requests
    // for on leave it on.
    CHECK(rig.writes == std::vector<std::string>{"firmware off", "user on", "follower off",
                                                 "firmware on", "follower on"});
}

TEST_CASE("display sleep report: a light the user switched off stays off with the follower on",
          "[display_sleep_report][chamber_light_sleep]") {
    QidiRig rig;
    rig.printer_light = PowerState::Off;
    rig.klipper_reports();
    rig.display(true);
    rig.delay_passes();
    rig.display(false);
    rig.klipper_reports();
    CHECK(rig.printer_light == PowerState::Off);
    CHECK(rig.writes.empty());
}
