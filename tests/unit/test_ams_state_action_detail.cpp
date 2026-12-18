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
    CHECK_FALSE(helix::idle_system_note(false, false).empty());
    CHECK(helix::idle_system_note(false, true).empty());
    // A backend that publishes no homing says nothing about it.
    CHECK(helix::idle_system_note(false, std::nullopt).empty());
    // A switched-off unit names its reason under the actions instead.
    CHECK(helix::idle_system_note(true, false).empty());
}

namespace {
/// A backend whose selector homing, bowden travel and action the case sets.
class StatusLineMock : public AmsBackendMock {
  public:
    StatusLineMock() : AmsBackendMock(4) {}
    AmsSystemInfo get_system_info() const override {
        AmsSystemInfo info = AmsBackendMock::get_system_info();
        info.action = action;
        info.selector_homed = homed;
        info.bowden_travel = travel;
        return info;
    }
    AmsAction action = AmsAction::IDLE;
    std::optional<bool> homed = true;
    std::optional<AmsSystemInfo::BowdenTravel> travel;
};

[[nodiscard]] bool names_travel(const std::string& text) {
    return text.find("412") != std::string::npos && text.find("550") != std::string::npos;
}
} // namespace

TEST_CASE_METHOD(LVGLTestFixture,
                 "status line: the idle note gives way to the print, the travel joins a move",
                 "[ams][ams_state][action_detail]") {
    auto& ams = AmsState::instance();
    get_printer_state().init_subjects(false);
    ams.init_subjects(false);
    set_print_state(PrintJobState::STANDBY);
    auto owned = std::make_unique<StatusLineMock>();
    StatusLineMock& mock = *owned;
    ams.set_backend(std::move(owned));
    mock.start();
    const auto sync = [&] {
        ams.sync_from_backend();
        helix::ui::UpdateQueue::instance().drain();
    };
    sync();
    const std::string idle = detail_text();

    // An unhomed selector is news only while the printer has nothing else to report.
    mock.homed = false;
    sync();
    const std::string note = detail_text();
    CHECK_FALSE(note.empty());
    CHECK(note != idle);
    set_print_state(PrintJobState::PAUSED);
    CHECK(detail_text() == "Paused");
    set_print_state(PrintJobState::PRINTING);
    CHECK(detail_text() == "Printing now");
    set_print_state(PrintJobState::STANDBY);
    CHECK(detail_text() == note);

    // The travel follows the move that names it, and only a move.
    mock.homed = true;
    mock.travel = AmsSystemInfo::BowdenTravel{412, 550};
    for (const auto [action, word] :
         {std::pair{AmsAction::LOADING, "Loading"}, std::pair{AmsAction::UNLOADING, "Unloading"}}) {
        CAPTURE(word);
        mock.action = action;
        sync();
        CHECK(detail_text().rfind(word, 0) == 0);
        CHECK(names_travel(detail_text()));
    }
    mock.action = AmsAction::ERROR;
    sync();
    CHECK_FALSE(names_travel(detail_text()));
    mock.action = AmsAction::IDLE;
    sync();
    CHECK_FALSE(names_travel(detail_text()));

    // A departed printer's unhomed selector is not news about the next one.
    mock.homed = false;
    sync();
    REQUIRE(detail_text() == note);
    mock.stop();
    ams.clear_backends();
    set_print_state(PrintJobState::PRINTING);
    set_print_state(PrintJobState::STANDBY);
    CHECK(detail_text() == idle);
    ams.deinit_subjects();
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

namespace {
/// A lane no tool maps to, as on an ACE or OpenAMS unit the slicer has not mapped.
class UnmappedLaneMock : public AmsBackendMock {
  public:
    UnmappedLaneMock() : AmsBackendMock(4) {}
    AmsSystemInfo get_system_info() const override {
        AmsSystemInfo info = AmsBackendMock::get_system_info();
        for (auto& unit : info.units) {
            for (auto& slot : unit.slots) {
                if (slot.global_index == 3) {
                    slot.mapped_tool = -1;
                }
            }
        }
        return info;
    }
};
} // namespace

TEST_CASE_METHOD(LVGLTestFixture,
                 "the toolchange line follows a target the sidebar sets, and hides on an unmapped "
                 "lane",
                 "[ams][ams_state][toolchange]") {
    auto& ams = AmsState::instance();
    ams.init_subjects(false);
    auto mock = std::make_unique<UnmappedLaneMock>();
    auto* mock_ptr = mock.get();
    ams.set_backend(std::move(mock));
    mock_ptr->start();
    ams.sync_from_backend();
    const auto text = [&] {
        return std::string(lv_subject_get_string(ams.get_toolchange_next_text_subject()));
    };
    const auto shown = [&] { return lv_subject_get_int(ams.get_toolchange_next_shown_subject()); };
    CHECK(shown() == 0);

    // A load the sidebar starts names its lane before the backend says anything.
    ams.set_pending_target_slot(2);
    helix::ui::UpdateQueue::instance().drain();
    CHECK(lv_subject_get_int(ams.get_pending_target_slot_subject()) == 2);
    CHECK(text() == "T2");
    CHECK(lv_subject_get_int(ams.get_toolchange_next_color_subject()) ==
          static_cast<int>(mock_ptr->get_slot_info(2).color_rgb));
    CHECK(shown() == 1);

    // No tool to name: the arrow and the dot go with the label.
    ams.set_pending_target_slot(3);
    helix::ui::UpdateQueue::instance().drain();
    CHECK(lv_subject_get_int(ams.get_pending_target_slot_subject()) == 3);
    CHECK(text().empty());
    CHECK(shown() == 0);

    ams.set_pending_target_slot(2);
    helix::ui::UpdateQueue::instance().drain();
    ams.set_pending_target_slot(-1);
    helix::ui::UpdateQueue::instance().drain();
    CHECK(text().empty());
    CHECK(shown() == 0);

    mock_ptr->stop();
    ams.clear_backends();
    ams.deinit_subjects();
}
