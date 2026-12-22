// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#include "../../include/plr_offer.h"
#include "moonraker_client.h" // ConnectionState

#include "../catch_amalgamated.hpp"

using helix::ConnectionState;
using helix::plr_should_offer;
using helix::plr_should_rearm;
using helix::PlrOfferSignals;

TEST_CASE("plr_should_offer: any one blocking signal withholds the offer", "[plr][offer]") {
    struct Row {
        const char* name;
        bool available, idle, prompted, wizard, expected;
    };
    const Row rows[] = {
        {"all clear", true, true, false, false, true},
        {"no snapshot", false, true, false, false, false},
        {"not idle", true, false, false, false, false},
        {"already prompted", true, true, true, false, false},
        {"wizard open", true, true, false, true, false},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        PlrOfferSignals s;
        s.recovery_available = row.available;
        s.printer_idle = row.idle;
        s.already_prompted = row.prompted;
        s.wizard_active = row.wizard;
        CHECK(plr_should_offer(s) == row.expected);
    }
}

TEST_CASE("plr_should_rearm: only leaving CONNECTED re-arms", "[plr][offer][rearm]") {
    struct Row {
        ConnectionState from, to;
        bool expected;
    };
    const Row rows[] = {
        {ConnectionState::CONNECTED, ConnectionState::DISCONNECTED, true},
        {ConnectionState::CONNECTED, ConnectionState::RECONNECTING, true},
        {ConnectionState::DISCONNECTED, ConnectionState::CONNECTED, false},
        {ConnectionState::CONNECTED, ConnectionState::CONNECTED, false},
    };
    for (const auto& row : rows) {
        CAPTURE(static_cast<int>(row.from), static_cast<int>(row.to));
        CHECK(plr_should_rearm(static_cast<int>(row.from), static_cast<int>(row.to)) ==
              row.expected);
    }
}
