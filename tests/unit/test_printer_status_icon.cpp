// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
//
// PrinterStatusIcon::compute_state: connection and klippy state to the navbar icon.

#include "ui_printer_status_icon.h"

#include "moonraker_client.h" // ConnectionState
#include "printer_state.h"    // KlippyState

#include "../catch_amalgamated.hpp"

using namespace helix;

TEST_CASE("PrinterStatusIcon::compute_state maps connection and klippy state to an icon",
          "[status_icon][suppress]") {
    using C = ConnectionState;
    using K = KlippyState;
    using I = PrinterIconState;
    struct Row {
        C connection;
        K klippy;
        bool ever_connected;
        bool expected_restart;
        I icon;
    };
    const Row rows[] = {
        {C::CONNECTED, K::READY, true, false, I::READY},
        {C::CONNECTED, K::STARTUP, true, false, I::WARNING},
        {C::CONNECTED, K::SHUTDOWN, true, false, I::ERROR},
        {C::CONNECTED, K::ERROR, true, false, I::ERROR},
        // An expected restart softens only the transient SHUTDOWN.
        {C::CONNECTED, K::SHUTDOWN, true, true, I::WARNING},
        {C::CONNECTED, K::ERROR, true, true, I::ERROR},
        {C::CONNECTED, K::READY, true, true, I::READY},
        {C::FAILED, K::READY, true, false, I::ERROR},
        {C::DISCONNECTED, K::READY, true, false, I::WARNING},
        {C::DISCONNECTED, K::READY, false, false, I::DISCONNECTED},
    };
    for (const auto& row : rows) {
        CAPTURE(static_cast<int>(row.connection), static_cast<int>(row.klippy), row.ever_connected,
                row.expected_restart);
        CHECK(PrinterStatusIcon::compute_state(static_cast<int>(row.connection),
                                               static_cast<int>(row.klippy), row.ever_connected,
                                               row.expected_restart) == row.icon);
    }
}
