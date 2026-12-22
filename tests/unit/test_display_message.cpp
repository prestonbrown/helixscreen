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
#include "print_start_phase.h"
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
json ended_frame(const char* end_state, const char* message) {
    return {{"print_stats", {{"state", end_state}, {"filename", "cover_ASA_7h44m.gcode"}}},
            {"display_status", {{"progress", 0.0}, {"message", message}}}};
}

enum class Subscription { DiscoveryReplay, Refresh };

/// Delivers @p status the way a dispatched printer.objects.subscribe response
/// reaches PrinterState: as a notification carrying the provenance markers.
void apply_subscription(PrinterState& state, const json& status, Subscription kind) {
    json notification = {{"method", "notify_status_update"},
                         {"params", json::array({status, 0.0})},
                         {kWholeObjectsMarker, true}};
    if (kind == Subscription::DiscoveryReplay) {
        notification[kCachedSnapshotMarker] = true;
    }
    auto frame = parse_status_notification(notification);
    REQUIRE(frame);
    state.update_from_status(*frame->status, frame->eventtime, frame->from_cached_snapshot,
                             std::nullopt, frame->whole_objects);
}
} // namespace

TEST_CASE_METHOD(FreshPrinterState,
                 "Display message: display_status.message drives the text and its visibility",
                 "[print][display_message]") {
    CHECK(shown_message(state).empty());
    CHECK(message_visible(state) == 0);

    struct Row {
        const char* name;
        json message;
        const char* shown;
    };
    const Row rows[] = {
        {"a string", "Heating bed...", "Heating bed..."},
        {"null clears", nullptr, ""},
        {"another string", "Layer 5/100", "Layer 5/100"},
        {"an empty string clears", "", ""},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        state.update_from_status({{"display_status", {{"message", row.message}}}});
        CHECK(shown_message(state) == row.shown);
        CHECK(message_visible(state) == (*row.shown ? 1 : 0));
    }
}

TEST_CASE_METHOD(FreshPrinterState,
                 "Display message: stays visible through every print preparation phase",
                 "[print][display_message]") {
    // Macro authors send most M117s here; the phase label is a separate row.
    state.print_state().set_print_start_state(PrintStartPhase::HEATING_BED, "Heating Bed...", 30);
    helix::ui::UpdateQueue::instance().drain();
    state.update_from_status({{"display_status", {{"message", "Heating..."}}}});
    CHECK(shown_message(state) == "Heating...");
    CHECK(message_visible(state) == 1);

    state.print_state().set_print_start_state(PrintStartPhase::COMPLETE, "Done", 100);
    helix::ui::UpdateQueue::instance().drain();
    CHECK(message_visible(state) == 1);

    state.print_state().reset_print_start_state();
    helix::ui::UpdateQueue::instance().drain();
    CHECK(message_visible(state) == 1);
}

TEST_CASE_METHOD(FreshPrinterState, "Display message: survives the transition into PRINTING",
                 "[print][display_message]") {
    // PRINT_START's M117 arrives before the state flips to "printing". Moonraker
    // sends deltas, so a clear on that edge loses it for the whole print.
    json m117 = {{"display_status", {{"message", "Heating bed to 60"}}}};
    state.update_from_status(m117);
    REQUIRE(std::string(lv_subject_get_string(state.print_state().get_display_message_subject())) ==
            "Heating bed to 60");

    // Separate notification, no display_status key at all (a true delta).
    json printing = {{"print_stats", {{"state", "printing"}}}};
    state.update_from_status(printing);

    REQUIRE(std::string(lv_subject_get_string(state.print_state().get_display_message_subject())) ==
            "Heating bed to 60");
    REQUIRE(lv_subject_get_int(state.print_state().get_display_message_visible_subject()) == 1);
}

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

TEST_CASE_METHOD(FreshPrinterState, "Display message: an END_PRINT M117 survives the print end",
                 "[print][display_message]") {
    state.update_from_status({{"print_stats", {{"state", "printing"}}}});
    state.update_from_status({{"print_stats", {{"state", "complete"}}}});
    REQUIRE(shown_message(state).empty());

    state.update_from_status({{"display_status", {{"message", "Print complete - remove part"}}}});
    REQUIRE(shown_message(state) == "Print complete - remove part");

    // The clear is edge triggered: neither a repeated terminal state nor the later
    // settle to standby wipes the farewell.
    for (const char* later : {"complete", "standby"}) {
        CAPTURE(later);
        state.update_from_status({{"print_stats", {{"state", later}}}});
        CHECK(shown_message(state) == "Print complete - remove part");
        CHECK(message_visible(state) == 1);
    }
}

TEST_CASE_METHOD(FreshPrinterState,
                 "Display message: a subscription response for an ended job does not show its "
                 "leftover M117",
                 "[print][display_message]") {
    const auto [end_state, kind] =
        GENERATE(table<const char*, Subscription>({{"cancelled", Subscription::DiscoveryReplay},
                                                   {"complete", Subscription::DiscoveryReplay},
                                                   {"error", Subscription::DiscoveryReplay},
                                                   {"cancelled", Subscription::Refresh}}));
    CAPTURE(end_state, static_cast<int>(kind));

    // Klipper still holds PRINT_START's M117 after the job ended.
    apply_subscription(state, ended_frame(end_state, "Print starting..."), kind);
    CHECK(shown_message(state).empty());
    CHECK(message_visible(state) == 0);

    // A plugin subscribing an extra object re-sends every app object in full.
    json refresh = ended_frame(end_state, "Print starting...");
    refresh["temperature_sensor plugin_x"] = {{"temperature", 24.0}};
    apply_subscription(state, refresh, Subscription::Refresh);
    CHECK(shown_message(state).empty());

    // A message the printer sets afterwards is live and shows.
    state.update_from_status({{"display_status", {{"message", "Bed cooled"}}}});
    CHECK(shown_message(state) == "Bed cooled");
    CHECK(message_visible(state) == 1);
}

TEST_CASE_METHOD(FreshPrinterState,
                 "Display message: a reconnect replay keeps the message shown live",
                 "[print][display_message]") {
    state.update_from_status({{"print_stats", {{"state", "printing"}}}});
    state.update_from_status({{"print_stats", {{"state", "cancelled"}}}});
    state.update_from_status({{"display_status", {{"message", "Print cancelled"}}}});
    REQUIRE(shown_message(state) == "Print cancelled");

    // The second was captured before the live message landed.
    for (const char* replayed : {"Print cancelled", "Print starting..."}) {
        CAPTURE(replayed);
        apply_subscription(state, ended_frame("cancelled", replayed),
                           Subscription::DiscoveryReplay);
        CHECK(shown_message(state) == "Print cancelled");
        CHECK(message_visible(state) == 1);
    }
}

TEST_CASE_METHOD(FreshPrinterState,
                 "Display message: the subscription rule is limited to ended jobs",
                 "[print][display_message]") {
    struct Row {
        const char* name;
        const char* before; // live state ahead of the frame, or null
        const char* state_in_frame;
        const char* message;
        std::optional<Subscription> subscription; // none: a live delta
    };
    const Row rows[] = {
        {"a live frame ending the job with a farewell", "printing", "cancelled", "Print cancelled",
         std::nullopt},
        {"an idle printer's subscription", nullptr, "standby", "Ready",
         Subscription::DiscoveryReplay},
        {"a running print's subscription", nullptr, "printing", "Layer 3/120",
         Subscription::Refresh},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        PrinterStateTestAccess::reset(state);
        state.init_subjects(false);
        if (row.before) {
            state.update_from_status({{"print_stats", {{"state", row.before}}}});
        }
        const json frame = ended_frame(row.state_in_frame, row.message);
        if (row.subscription) {
            apply_subscription(state, frame, *row.subscription);
        } else {
            state.update_from_status(frame);
        }
        CHECK(shown_message(state) == row.message);
        CHECK(message_visible(state) == 1);
    }
}

TEST_CASE_METHOD(FreshPrinterState, "Display message: truncates long messages safely",
                 "[print][display_message]") {
    // Send a message longer than the 128-byte buffer
    std::string long_msg(200, 'A');
    json status = {{"display_status", {{"message", long_msg}}}};
    state.update_from_status(status);

    const char* msg = lv_subject_get_string(state.print_state().get_display_message_subject());
    // Should not crash, and should contain some content
    REQUIRE(std::strlen(msg) > 0);
    REQUIRE(std::strlen(msg) < 200); // Truncated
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
