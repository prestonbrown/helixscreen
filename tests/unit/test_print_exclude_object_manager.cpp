// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_print_exclude_object_manager.cpp
 * @brief PrintExcludeObjectManager: the status subscription is the truth
 *
 * printer.gcode.script blocks until Klipper runs the queued gcode, so an EXCLUDE_OBJECT sent
 * during pre-print can outlive the transport timeout. A timeout is therefore advisory: the manager
 * waits for the exclude_object status to confirm, and reverts only on a hard error.
 */

#include "../../include/core/update_queue.h"
#include "../../include/moonraker_api.h"
#include "../../include/moonraker_client_mock.h"
#include "../../include/moonraker_error.h"
#include "../../include/printer_state.h"
#include "../../include/ui_print_exclude_object_manager.h"
#include "../../lvgl/lvgl.h"
#include "../lvgl_test_fixture.h"
#include "../test_helpers/print_exclude_object_manager_test_access.h"
#include "../ui_test_utils.h"
#include "printer_excluded_objects_state.h"

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using namespace helix;
using namespace helix::ui;

namespace {

/// Fixture: manager wired to mock client and PrinterState, no gcode_viewer widget.
/// The manager's viewer-touching branches are all guarded by `if (gcode_viewer_)`,
/// so passing nullptr keeps us out of the LVGL widget graph while still exercising
/// the observer, awaiting-confirmation, and excluded_objects_ bookkeeping.
class ExcludeManagerFixture : public LVGLTestFixture {
  public:
    ExcludeManagerFixture() : mock_client(MoonrakerClientMock::PrinterType::VORON_24) {
        state.init_subjects(false);
        mock_client.connect("ws://mock/websocket", []() {}, []() {});
        api = std::make_unique<MoonrakerAPI>(mock_client, state);
        manager = std::make_unique<PrintExcludeObjectManager>(api.get(), state, nullptr);
        manager->init();
        // observe<int> defers an initial-value callback through UpdateQueue
        // (per L048 / core/observer_factory.h). Drain it so the print-state
        // watchdog's STANDBY=0 fire-on-subscribe doesn't clear test-injected
        // awaiting_confirmation_ entries on the first real drain.
        UpdateQueue::instance().drain();
    }

    ~ExcludeManagerFixture() {
        if (manager) {
            manager->deinit();
            manager.reset();
        }
        // Drain any pending UI updates the manager queued so they don't leak into
        // the next test's static singleton state (L053).
        UpdateQueue::instance().drain();
        api.reset();
        mock_client.disconnect();
    }

    MoonrakerClientMock mock_client;
    PrinterState state;
    std::unique_ptr<MoonrakerAPI> api;
    std::unique_ptr<PrintExcludeObjectManager> manager;
};

/// Helper to drive the print-state subject the same way Moonraker's status push does —
/// we feed a minimal notification payload through update_from_status().
void set_print_state_str(PrinterState& state, const char* moonraker_state) {
    json status = {{"print_stats", {{"state", moonraker_state}}}};
    state.update_from_status(status);
}

} // namespace

// Status subscription is the source of truth

TEST_CASE_METHOD(ExcludeManagerFixture,
                 "the excluded set follows Klipper and confirms what was dispatched",
                 "[exclude_object][manager][regression]") {
    using Access = PrintExcludeObjectManagerTestAccess;
    auto report = [this](const std::unordered_set<std::string>& names) {
        state.excluded_objects_state().set_excluded_objects(names);
        UpdateQueue::instance().drain();
    };

    Access::add_awaiting_confirmation(*manager, "Part_B");
    REQUIRE(manager->get_excluded_objects().count("Part_B") == 0);

    // Excluded by another frontend: picked up, and ours is still waiting.
    report({"Part_A"});
    CHECK(manager->get_excluded_objects().count("Part_A") == 1);
    CHECK(manager->get_excluded_objects().count("Part_B") == 0);
    CHECK(Access::is_awaiting_confirmation(*manager, "Part_B"));

    report({"Part_A", "Part_B"});
    CHECK(manager->get_excluded_objects().count("Part_B") == 1);
    CHECK_FALSE(Access::is_awaiting_confirmation(*manager, "Part_B"));

    report({"Part_A"});
    CHECK(manager->get_excluded_objects().count("Part_A") == 1);
    CHECK(manager->get_excluded_objects().count("Part_B") == 0);

    // RESET_EXCLUDE empties the set without forgetting a dispatch still in flight.
    Access::add_awaiting_confirmation(*manager, "InFlight");
    report({});
    CHECK(manager->get_excluded_objects().empty());
    CHECK(Access::is_awaiting_confirmation(*manager, "InFlight"));
}

// RPC error branching — TIMEOUT is advisory, other errors are fatal-to-the-dispatch

TEST_CASE_METHOD(ExcludeManagerFixture,
                 "only a timeout leaves a dispatched exclusion waiting for confirmation",
                 "[exclude_object][manager][regression]") {
    using Access = PrintExcludeObjectManagerTestAccess;
    struct Row {
        const char* object;
        MoonrakerErrorType type;
        bool still_waiting;
    };
    const Row rows[] = {
        // Klipper may still run a queued command, and confirm it later.
        {"LateExclude", MoonrakerErrorType::TIMEOUT, true},
        {"BadName", MoonrakerErrorType::VALIDATION_ERROR, false},
        {"Orphaned", MoonrakerErrorType::CONNECTION_LOST, false},
    };
    for (const Row& row : rows) {
        INFO(row.object);
        Access::add_awaiting_confirmation(*manager, row.object);
        MoonrakerError err;
        err.type = row.type;
        err.method = "printer.gcode.script";
        Access::handle_rpc_error(*manager, row.object, err);
        UpdateQueue::instance().drain();
        CHECK(Access::is_awaiting_confirmation(*manager, row.object) == row.still_waiting);
        CHECK(manager->get_excluded_objects().count(row.object) == 0);
    }

    state.excluded_objects_state().set_excluded_objects({"LateExclude"});
    UpdateQueue::instance().drain();
    CHECK(manager->get_excluded_objects().count("LateExclude") == 1);
    CHECK_FALSE(Access::is_awaiting_confirmation(*manager, "LateExclude"));
}

// Print-state watchdog — drop stuck optimistic visuals when the print ends

TEST_CASE_METHOD(ExcludeManagerFixture,
                 "a print ending drops unconfirmed exclusions and a pause keeps them",
                 "[exclude_object][manager][watchdog]") {
    using Access = PrintExcludeObjectManagerTestAccess;
    struct Row {
        const char* state;
        bool still_waiting;
    };
    const Row rows[] = {{"paused", true},
                        {"cancelled", false},
                        {"complete", false},
                        {"error", false},
                        {"standby", false}};
    for (const Row& row : rows) {
        INFO(row.state);
        set_print_state_str(state, "printing");
        UpdateQueue::instance().drain();
        Access::add_awaiting_confirmation(*manager, "Unconfirmed");
        set_print_state_str(state, row.state);
        UpdateQueue::instance().drain();
        CHECK(Access::is_awaiting_confirmation(*manager, "Unconfirmed") == row.still_waiting);
        CHECK(manager->get_excluded_objects().empty());
    }
}

TEST_CASE_METHOD(ExcludeManagerFixture, "confirmed exclusions survive the watchdog",
                 "[exclude_object][manager][watchdog]") {
    // Dispatch, Klipper confirms, THEN the user cancels. The confirmed exclusion
    // must stay in excluded_objects_ — only un-confirmed awaiting entries get dropped.
    PrintExcludeObjectManagerTestAccess::add_awaiting_confirmation(*manager, "ConfirmedPart");
    state.excluded_objects_state().set_excluded_objects({"ConfirmedPart"});
    UpdateQueue::instance().drain();
    REQUIRE(manager->get_excluded_objects().count("ConfirmedPart") == 1);

    set_print_state_str(state, "cancelled");
    UpdateQueue::instance().drain();

    REQUIRE(manager->get_excluded_objects().count("ConfirmedPart") == 1);
}

TEST_CASE_METHOD(ExcludeManagerFixture,
                 "clear_excluded_objects() also clears awaiting-confirmation",
                 "[exclude_object][manager]") {
    // A new print starts — both confirmed exclusions AND any in-flight dispatches
    // must reset, otherwise a stale awaiting entry could promote itself when the
    // next print's first status push arrives.
    PrintExcludeObjectManagerTestAccess::add_awaiting_confirmation(*manager, "StalePart");
    state.excluded_objects_state().set_excluded_objects({"Confirmed"});
    UpdateQueue::instance().drain();
    REQUIRE(manager->get_excluded_objects().count("Confirmed") == 1);

    manager->clear_excluded_objects();

    REQUIRE(manager->get_excluded_objects().empty());
    REQUIRE_FALSE(
        PrintExcludeObjectManagerTestAccess::is_awaiting_confirmation(*manager, "StalePart"));
}
