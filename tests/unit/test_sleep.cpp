// SPDX-License-Identifier: GPL-3.0-or-later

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
#include "test_helpers/display_manager_test_access.h"

#include <optional>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

// Reporting display sleep and wake to firmware that acts on the screen state.
//
// Generic code asks helix::light_hold for the G-code and never names a firmware;
// these tests reach a firmware only through a printer's objects list.

using helix::ConnectionState;
using helix::KlippyState;
using helix::PrinterDiscovery;
using helix::light_hold::SleepReporter;
using nlohmann::json;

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

using namespace helix::led;

namespace {

/// A printer with one light the follower reads and switches, and a timer the test fires.
struct FakeRig {
    bool enabled = true;
    int delay_sec = 300;
    bool busy = false, heating = false, held = false, ready = true;
    std::string light = "neopixel chamber_light";
    PowerState state = PowerState::On;
    LightLook look{true, 0.6, 0.5, 0.2, 0.1, {"led_effect glow"}};
    std::vector<bool> sent;          ///< power commands: false = off
    std::vector<LightLook> restored; ///< looks handed back on wake
    std::vector<uint32_t> scheduled; ///< delays asked for, ms

    ChamberLightSleepFollower follower{{
        [this] { return enabled; },
        [this] { return delay_sec; },
        [this] { return busy; },
        [this] { return heating; },
        [this] { return held; },
        [this] { return light; },
        [this](const std::string&) { return state; },
        [this] { return ready; },
        [this](const std::string&) { return look; },
        [this](const std::string&) {
            sent.push_back(false);
            state = PowerState::Off;
        },
        [this](const std::string&, const LightLook& l, bool) {
            restored.push_back(l);
            state = PowerState::On;
        },
        [](const std::string&, const LightLook&) {},
        [this](uint32_t ms) { scheduled.push_back(ms); },
        [] {},
    }};
};

} // namespace

TEST_CASE("chamber light sleep: the full delay runs again once the printer is idle",
          "[chamber_light_sleep]") {
    bool FakeRig::*blocker = GENERATE(&FakeRig::busy, &FakeRig::heating, &FakeRig::held);
    FakeRig rig;
    rig.delay_sec = 120;
    rig.follower.on_screen_in_use(false);
    rig.follower.fire();
    rig.follower.on_screen_in_use(true);
    rig.follower.fire(); // the return dropped the wait
    rig.follower.on_screen_in_use(false);
    rig.follower.fire();
    rig.*blocker = true;
    rig.follower.fire(); // the delay is up
    rig.*blocker = false;
    rig.follower.fire(); // idle: the delay starts here
    rig.follower.fire();
    CHECK(rig.sent.empty());
    rig.follower.fire();
    CHECK(rig.sent.size() == 1);
}

TEST_CASE("chamber light sleep: an owed light waits for a printer that takes commands",
          "[chamber_light_sleep]") {
    FakeRig rig;
    rig.state = PowerState::Off;
    rig.ready = false;
    rig.follower.owe(rig.light, rig.look);
    CHECK(rig.restored.empty());
    rig.ready = true;
    rig.follower.on_printer_update();
    CHECK(rig.restored.size() == 1);
}

#if HELIX_ENABLE_SCREENSAVER
TEST_CASE_METHOD(LVGLTestFixture, "chamber light sleep: screensaver to sleep switches off once",
                 "[chamber_light_sleep]") {
    FakeRig rig;
    rig.delay_sec = 60;
    DisplayManager mgr;
    mgr.set_dim_timeout(1);
    mgr.register_screen_in_use_callback(
        [&rig](bool in_use) { rig.follower.on_screen_in_use(in_use); });
    lv_tick_inc(1200);
    mgr.check_display_sleep(); // the screensaver starts
    rig.follower.fire();
    DisplayManagerTestAccess::enter_sleep(mgr, 2);
    mgr.check_display_sleep();
    CHECK(rig.scheduled.size() == 1); // sleep does not start the delay again
    mgr.wake_display();
    CHECK(rig.restored.size() == 1);
}
#endif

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

} // namespace

TEST_CASE("display sleep report: the printer's objects decide the screen-state G-code",
          "[display_sleep_report]") {
    struct Row {
        const char* name;
        PrinterDiscovery hw;
        const char* sleep;
        const char* wake;
    };
    const Row rows[] = {
        {"QIDI Q2", qidi_q2(), "SMART_STATUS SCREEN=0", "SMART_STATUS SCREEN=1"},
        {"plain printer", printer_with_objects({"gcode_macro START_PRINT", "output_pin caselight"}),
         "", ""},
        {"idle light timer", printer_with_objects({"led_idle_manager"}), "", ""},
        // Without QIDI's smart_output_pin module nothing listens for the macro's event, and a
        // user macro of that name could do anything with SCREEN=0.
        {"macro alone", printer_with_objects({"gcode_macro SMART_STATUS"}), "", ""},
        {"pin module alone", printer_with_objects({"smart_output_pin caselight"}), "", ""},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        CHECK(helix::light_hold::display_sleep_gcode(row.hw) == row.sleep);
        CHECK(helix::light_hold::display_wake_gcode(row.hw) == row.wake);
    }

    CHECK_FALSE(helix::light_hold::provider_name(rows[0].hw).empty());
    CHECK(helix::light_hold::provider_name(rows[1].hw).empty());
    // QIDI has no idle light timer to suspend; an idle-timer firmware does.
    CHECK(helix::light_hold::hold_gcode(rows[0].hw).empty());
    CHECK(helix::light_hold::release_gcode(rows[0].hw).empty());
    CHECK_FALSE(helix::light_hold::hold_gcode(rows[2].hw).empty());
}
