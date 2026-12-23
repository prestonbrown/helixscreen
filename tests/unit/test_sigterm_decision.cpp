// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_sigterm_decision.cpp
 * @brief What one SIGTERM delivery does (prestonbrown/helixscreen#2011).
 */

#include "cleanup_hold.h"

#include <memory>

#include "../catch_amalgamated.hpp"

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
