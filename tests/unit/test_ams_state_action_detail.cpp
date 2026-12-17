// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_ams_state_action_detail.cpp
 * @brief Tests for AmsState::ams_action_detail subject derivation
 *
 * Verifies the priority logic that derives the user-visible AMS status
 * label from the combined view of AmsState and PrinterState:
 *   1. backend operation_detail (non-empty)
 *   2. ams_action != IDLE → action string
 *   3. PrintJobState::PRINTING → "Printing now"
 *   4. PrintJobState::PAUSED  → "Paused"
 *   5. otherwise              → "Idle"
 *
 * Also verifies the observer wired to the print state subject so the
 * label refreshes without waiting for the next sync_from_backend().
 */

#include "../lvgl_test_fixture.h"
#include "ams_backend_mock.h"
#include "ams_state.h"
#include "ams_status_line.h"
#include "ams_types.h"
#include "app_globals.h"
#include "core/update_queue.h"
#include "printer_print_state.h"
#include "printer_state.h"

#include "../catch_amalgamated.hpp"

using namespace helix;
using namespace helix::printer;

namespace {

// Helper: read the current ams_action_detail subject string.
std::string detail_text() {
    return std::string(lv_subject_get_string(AmsState::instance().get_ams_action_detail_subject()));
}

// Helper: set print state via Moonraker-side subject + drain queue.
void set_print_state(PrintJobState state) {
    lv_subject_set_int(get_printer_state().print_state().get_print_state_enum_subject(),
                       static_cast<int>(state));
    helix::ui::UpdateQueue::instance().drain();
}

} // namespace

TEST_CASE_METHOD(LVGLTestFixture, "AmsState::ams_action_detail priority",
                 "[ams][ams_state][action_detail]") {
    auto& ams = AmsState::instance();
    auto& printer = get_printer_state();

    // PrinterState MUST be initialized before AmsState: AmsState's
    // install_print_state_observer() binds to PrinterState's print_state_enum
    // subject, which must already be live. This mirrors the production init
    // order in subject_initializer.cpp (PrinterState first, then AmsState).
    printer.init_subjects(false);
    ams.init_subjects(false);

    // Start in a known clean baseline.
    set_print_state(PrintJobState::STANDBY);
    ams.set_action(AmsAction::IDLE);
    ams.set_action_detail("");

    SECTION("action != IDLE wins regardless of print state (printing)") {
        set_print_state(PrintJobState::PRINTING);
        ams.set_action(AmsAction::LOADING);
        // The observer recomputes when the action changes.
        helix::ui::UpdateQueue::instance().drain();

        CHECK(detail_text() == "Loading");
    }

    SECTION("backend operation_detail wins when set (printing)") {
        set_print_state(PrintJobState::PRINTING);
        ams.set_action(AmsAction::IDLE);
        ams.set_action_detail("Waiting for slot 2");
        helix::ui::UpdateQueue::instance().drain();

        CHECK(detail_text() == "Waiting for slot 2");
    }

    SECTION("IDLE + empty detail + PRINTING -> Printing now") {
        ams.set_action(AmsAction::IDLE);
        ams.set_action_detail("");
        set_print_state(PrintJobState::PRINTING);

        CHECK(detail_text() == "Printing now");
    }

    SECTION("IDLE + empty detail + PAUSED -> Paused") {
        ams.set_action(AmsAction::IDLE);
        ams.set_action_detail("");
        set_print_state(PrintJobState::PAUSED);

        CHECK(detail_text() == "Paused");
    }

    SECTION("IDLE + empty detail + STANDBY -> Idle") {
        ams.set_action(AmsAction::IDLE);
        ams.set_action_detail("");
        set_print_state(PrintJobState::STANDBY);

        CHECK(detail_text() == "Idle");
    }

    SECTION("Observer flips label when print state changes mid-session") {
        // Start idle + standby: label should read "Idle".
        ams.set_action(AmsAction::IDLE);
        ams.set_action_detail("");
        set_print_state(PrintJobState::STANDBY);
        REQUIRE(detail_text() == "Idle");

        // Transition to PRINTING — observer should rerun derivation
        // without anyone calling sync_from_backend() or set_action()/set_action_detail().
        set_print_state(PrintJobState::PRINTING);
        CHECK(detail_text() == "Printing now");

        // Pause it.
        set_print_state(PrintJobState::PAUSED);
        CHECK(detail_text() == "Paused");

        // Back to standby.
        set_print_state(PrintJobState::STANDBY);
        CHECK(detail_text() == "Idle");
    }

    // Restore clean state for any subsequent tests in the suite.
    set_print_state(PrintJobState::STANDBY);
    ams.set_action(AmsAction::IDLE);
    ams.set_action_detail("");
}

TEST_CASE("status line: an unhomed selector shows when nothing runs, unless the unit refuses",
          "[ams][ams_state][action_detail]") {
    CHECK(helix::idle_system_note(false, false) == "Selector not homed");
    CHECK(helix::idle_system_note(false, true).empty());
    // A backend that publishes no homing says nothing about it.
    CHECK(helix::idle_system_note(false, std::nullopt).empty());
    // A switched-off unit names its reason under the actions instead.
    CHECK(helix::idle_system_note(true, false).empty());
}

TEST_CASE("status line: a bowden move shows the filament's travel after the action",
          "[ams][ams_state][action_detail]") {
    CHECK(helix::with_bowden_travel("Loading", AmsSystemInfo::BowdenTravel{412, 550}) ==
          "Loading  412 / 550 mm");
    CHECK(helix::with_bowden_travel("Unloading", std::nullopt) == "Unloading");
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "the toolchange line names the lane a change is loading, by tool and color",
                 "[ams][ams_state][toolchange]") {
    auto& ams = AmsState::instance();
    ams.init_subjects(false);
    auto mock = std::make_unique<AmsBackendMock>(4);
    auto* mock_ptr = mock.get();
    // Long enough that the change is still under way when it is read.
    mock_ptr->set_operation_delay(60000);
    ams.set_backend(std::move(mock));
    mock_ptr->start();
    ams.sync_from_backend();
    CHECK(std::string(lv_subject_get_string(ams.get_toolchange_next_text_subject())).empty());

    REQUIRE(mock_ptr->change_tool(2).success());
    ams.sync_from_backend();
    CHECK(lv_subject_get_int(ams.get_pending_target_slot_subject()) == 2);
    CHECK(std::string(lv_subject_get_string(ams.get_toolchange_next_text_subject())) == "T2");
    CHECK(lv_subject_get_int(ams.get_toolchange_next_color_subject()) ==
          static_cast<int>(mock_ptr->get_slot_info(2).color_rgb));

    mock_ptr->stop();
    ams.clear_backends();
    CHECK(std::string(lv_subject_get_string(ams.get_toolchange_next_text_subject())).empty());
    ams.deinit_subjects();
}
