// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_display_message.cpp
 * @brief Tests for Klipper display message (M117 / display_status.message) (Issue #124)
 *
 * Klipper's display_status.message carries the LCD message set by M117 gcode
 * commands and macros. HelixScreen parses this into a string subject for UI display.
 */

#include "../test_helpers/fresh_printer_state.h"
#include "../test_helpers/printer_state_test_access.h"
#include "../ui_test_utils.h"
#include "app_globals.h"
#include "i_moonraker_client.h"
#include "printer_print_state.h"
#include "printer_state.h"

#include <optional>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using namespace helix;
using namespace helix::ui;
using json = nlohmann::json;

namespace {
std::string shown_message(PrinterState& state) {
    return lv_subject_get_string(state.print_state().get_display_message_subject());
}
int message_visible(PrinterState& state) {
    return lv_subject_get_int(state.print_state().get_display_message_visible_subject());
}

} // namespace

TEST_CASE_METHOD(FreshPrinterState, "Display message: cleared when a job ends",
                 "[print][display_message]") {
    // Standby straight from an active job (Klipper restart, SDCARD_RESET_FILE,
    // firmware cancel) passes through no terminal state.
    const auto [active, end] = GENERATE(table<const char*, const char*>({{"printing", "complete"},
                                                                         {"printing", "cancelled"},
                                                                         {"printing", "error"},
                                                                         {"printing", "standby"},
                                                                         {"paused", "standby"}}));
    CAPTURE(active, end);
    state.update_from_status({{"print_stats", {{"state", active}}}});
    state.update_from_status({{"display_status", {{"message", "Layer 47/120"}}}});
    REQUIRE(shown_message(state) == "Layer 47/120");

    state.update_from_status({{"print_stats", {{"state", end}}}});

    CHECK(shown_message(state).empty());
    CHECK(message_visible(state) == 0);
}

TEST_CASE_METHOD(FreshPrinterState, "print_active tracks PrintJobState across a full job lifecycle",
                 "[print][display_message]") {
    struct Step {
        const char* moonraker_state;
        int expected_active;
    };
    const Step steps[] = {
        {"standby", 0},  {"printing", 1}, {"paused", 1},    {"printing", 1},
        {"complete", 0}, {"standby", 0},  {"cancelled", 0}, {"error", 0},
    };

    for (const auto& s : steps) {
        json status = {{"print_stats", {{"state", s.moonraker_state}}}};
        state.update_from_status(status);
        helix::ui::UpdateQueue::instance().drain();

        INFO("moonraker state: " << s.moonraker_state);
        REQUIRE(lv_subject_get_int(state.print_state().get_print_active_subject()) ==
                s.expected_active);
    }

    // Delta persistence: Moonraker sends deltas, so most frames carry no
    // print_stats at all. print_active must RETAIN its value across those —
    // recomputing it to 0 would hide the print card mid-print.
    json printing = {{"print_stats", {{"state", "printing"}}}};
    state.update_from_status(printing);
    helix::ui::UpdateQueue::instance().drain();
    REQUIRE(lv_subject_get_int(state.print_state().get_print_active_subject()) == 1);

    // A frame with no print_stats key whatsoever.
    state.update_from_status({{"virtual_sdcard", {{"progress", 0.5}}}});
    helix::ui::UpdateQueue::instance().drain();
    REQUIRE(lv_subject_get_int(state.print_state().get_print_active_subject()) == 1);

    // And an empty frame.
    state.update_from_status(json::object());
    helix::ui::UpdateQueue::instance().drain();
    REQUIRE(lv_subject_get_int(state.print_state().get_print_active_subject()) == 1);
}
