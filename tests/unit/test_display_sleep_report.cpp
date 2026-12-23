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
using helix::light_hold::SleepReporter;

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
