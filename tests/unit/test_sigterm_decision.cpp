// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_sigterm_decision.cpp
 * @brief What one SIGTERM delivery does (prestonbrown/helixscreen#2011).
 */

#include "cleanup_hold.h"
#include "sigterm_decision.h"

#include <memory>

#include "../catch_amalgamated.hpp"

using helix::kSigtermRepeatWindowMs;
using helix::sigterm_action;
using helix::SigtermAction;

TEST_CASE("sigterm: one delivery's action", "[sigterm][cold_pull]") {
    struct Row {
        const char* name;
        bool heater_held;
        bool repeated;
        uint32_t since_ms;
        SigtermAction action;
    };
    const Row rows[] = {
        {"no heater held", false, false, 0, SigtermAction::FastExit},
        {"a held heater", true, false, 0, SigtermAction::GracefulQuit},
        {"duplicate of one stop", true, true, 0, SigtermAction::Ignore},
        {"end of the window", true, true, kSigtermRepeatWindowMs - 1, SigtermAction::Ignore},
        // Teardown may already have dropped the hold while the off is still leaving.
        {"duplicate, hold dropped", false, true, 5, SigtermAction::Ignore},
        {"a later repeat", true, true, kSigtermRepeatWindowMs, SigtermAction::FastExit},
        {"a later repeat, hold dropped", false, true, kSigtermRepeatWindowMs + 1,
         SigtermAction::FastExit},
    };
    for (const Row& r : rows) {
        INFO(r.name);
        CHECK(sigterm_action(r.heater_held, r.repeated, r.since_ms) == r.action);
    }

    // A duplicate in the same millisecond is still a duplicate, at any clock value.
    for (uint32_t now_ms : {1000u, 1001u, 0xFFFFFFFEu}) {
        CAPTURE(now_ms);
        const uint32_t stamp = helix::sigterm_stamp(now_ms);
        CHECK(stamp != 0);
        CHECK(sigterm_action(true, true, helix::ms_since_sigterm_stamp(now_ms, stamp)) ==
              SigtermAction::Ignore);
    }
}

TEST_CASE("heater hold: held until every holder releases or dies", "[sigterm][heater_hold]") {
    using helix::CleanupHold;
    REQUIRE_FALSE(CleanupHold::any_held_signal_safe());
    CleanupHold first;
    auto second = std::make_unique<CleanupHold>();
    first.set(true);
    first.set(true); // a repeat is not a second hold
    second->set(true);
    first.set(false);
    first.set(false); // nor is a repeat release
    CHECK(CleanupHold::any_held_signal_safe());
    second.reset();
    CHECK_FALSE(CleanupHold::any_held_signal_safe());
}
