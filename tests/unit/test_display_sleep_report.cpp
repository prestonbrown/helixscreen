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

TEST_CASE("display sleep report: what a sleep and a wake send", "[display_sleep_report]") {
    // The wake command switches the light on, so it answers only a sleep that was sent.
    // SCREEN=0 mid-print switches QIDI's light off for the rest of the print.
    struct Row {
        const char* name;
        const char* events; ///< s = display sleeps, w = display wakes
        bool hook;
        bool held;      ///< lifted after the first event
        bool busy;      ///< lifted after the first event
        bool connected; ///< restored after the first event
        bool light_off; ///< the user switched it off
        std::vector<std::string> sent;
    };
    const Row rows[] = {
        {"sleep then wake", "sw", true, false, false, true, false, {"SLEEP", "WAKE"}},
        {"wake with no sleep", "w", true, false, false, true, false, {}},
        {"one wake per sleep", "sww", true, false, false, true, false, {"SLEEP", "WAKE"}},
        {"sleep never reached the printer", "sw", true, false, false, false, false, {}},
        {"no hook", "sw", false, false, false, true, false, {}},
        {"held light, then a free one", "sws", true, true, false, true, false, {"SLEEP"}},
        {"busy printer", "sw", true, false, true, true, false, {}},
        {"light already off", "sw", true, false, false, true, true, {}},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        Harness h;
        if (row.hook) {
            h.sleep_cmd = "SLEEP";
            h.wake_cmd = "WAKE";
        }
        h.held = row.held;
        h.busy = row.busy;
        h.connected = row.connected;
        h.light_off = row.light_off;
        for (const char* e = row.events; *e; ++e) {
            h.reporter.on_display_sleep(*e == 's');
            h.held = false;
            h.busy = false;
            h.connected = true;
        }
        CHECK(h.sent == row.sent);
    }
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

TEST_CASE("display sleep report: an owed wake goes out when the printer can take it",
          "[display_sleep_report]") {
    // Moonraker restarts with Klipper ready throughout, so after a socket drop only the
    // reconnect can pay the wake.
    for (const bool socket_drop : {false, true}) {
        CAPTURE(socket_drop);
        LiveHarness h;
        h.reporter.on_display_sleep(true);
        if (socket_drop) {
            h.set_socket(ConnectionState::RECONNECTING);
        } else {
            h.set_klippy(KlippyState::STARTUP);
        }
        h.reporter.on_display_sleep(false);
        REQUIRE(h.sent == std::vector<std::string>{"SLEEP"});

        if (socket_drop) {
            h.set_socket(ConnectionState::CONNECTED);
        } else {
            h.set_klippy(KlippyState::READY);
        }
        CHECK(h.sent == std::vector<std::string>{"SLEEP", "WAKE"});
    }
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
