// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_tool_switcher_print_gate.cpp
 * @brief The home-panel tool switcher answers to the same print gate as every
 *        other filament surface, and never refuses in silence.
 *
 * Two defects are pinned here.
 *
 * 1. handle_tool_selected() showed a "Tool Change During Print" confirmation
 *    while PRINTING and dispatched on confirm — but every AmsSubscriptionBackend
 *    refuses PRINTING unconditionally. The user was warned, consented, tapped
 *    Change Tool, and the pill did not move. The UI must not offer what the
 *    backend will refuse; the gate is helix::ui::print_blocks_filament_op(), the
 *    same predicate the filament panel, the AMS sidebar and the AMS context menu
 *    already use, NOT a tool-change policy of its own.
 *
 * 2. Both request_tool_change() call sites passed no on_error, so a refusal that
 *    DID reach the backend vanished: no toast, no log on that branch. The only
 *    trace was the backend's own warning inside refuse_if_printing().
 *
 * PAUSED stays permitted on every backend that does not self-home — that is the
 * runout / colour-change recovery workflow, and greying it would make the
 * backend relaxation invisible (see test_ams_paused_filament_ops.cpp).
 */

#include "ui_modal.h"

#include "../lvgl_test_fixture.h"
#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/modal_answer.h"
#include "../test_helpers/print_state_test_drivers.h"
#include "../test_helpers/tool_switcher_rig.h"
#include "../test_helpers/tool_switcher_test_access.h"
#include "../ui_test_utils.h"
#include "ams_backend_mock.h"
#include "ams_state.h"
#include "core/update_queue.h"
#include "printer_print_state.h"
#include "printer_state.h"
#include "safety_settings_manager.h"
#include "tool_state.h"

#include <string>

#include "../catch_amalgamated.hpp"

using namespace helix;

namespace {

struct ToolSwitcherGateFixture : public LVGLTestFixture {
    ToolSwitcherGateFixture() {
        printer_state.init_subjects(false);
    }

    void set_print_state(helix::PrintJobState s) {
        helix::test::set_wire_state(printer_state, s);
    }

    /// A host-side pre-print block: the wire still reads standby.
    void set_preprint_phase(helix::PrintStartPhase phase) {
        printer_state.print_state().set_print_start_state(phase, "", 0);
        helix::ui::UpdateQueue::instance().drain_until_empty();
    }

    helix::PrinterState printer_state;
    ToolChangerRig rig{3};
    GateBackend* backend = rig.backend;
    std::vector<std::string>& warnings = rig.warnings;
    std::vector<std::string>& errors = rig.errors;
};

} // namespace

TEST_CASE_METHOD(ToolSwitcherGateFixture,
                 "tool switcher surfaces a backend tool-change failure instead of swallowing it",
                 "[ams][tool-switcher][tool-change]") {
    // STANDBY: the print gate lets this through, so only the backend can fail.
    set_print_state(helix::PrintJobState::STANDBY);
    backend->tool_change_should_fail = true;

    ToolSwitcherWidget widget("tool_switcher", printer_state);
    ToolSwitcherTestAccess::select_tool(widget, 1);

    CHECK(backend->change_tool_calls == 1);
    REQUIRE(errors.size() == 1);
    CHECK(errors[0].find("Tool change did not complete") != std::string::npos);
}

// PAUSED: allowed, except on a backend whose filament macros home themselves

TEST_CASE_METHOD(ToolSwitcherGateFixture, "PAUSED refuses on a self-homing backend (AD5X IFS)",
                 "[ams][tool-switcher][safety][paused]") {
    set_print_state(helix::PrintJobState::PAUSED);
    backend->self_homes = true;

    ToolSwitcherWidget widget("tool_switcher", printer_state);

    const AmsError refusal = ToolSwitcherTestAccess::refusal(widget);
    REQUIRE_FALSE(refusal.success());
    CHECK(refusal.user_msg == "Can't move filament while the print is paused");
    // "while printing" on a paused job reads as a bug.
    CHECK(refusal.user_msg.find("printing") == std::string::npos);

    ToolSwitcherTestAccess::select_tool(widget, 1);
    CHECK(backend->change_tool_calls == 0);
    REQUIRE(warnings.size() == 1);
}

// The greying has to track the print state LIVE
//
// PanelWidget instances are recycled across home-panel rebuilds, so the gate is
// published from attach() (via the print-state observer) and from every size
// change. Registering the observer only in on_size_changed() would leave a
// reused instance correct on first build and stale forever after.

TEST_CASE_METHOD(ToolSwitcherGateFixture,
                 "the published gate follows the print state as it changes",
                 "[ams][tool-switcher][safety]") {
    lv_obj_t* host = lv_obj_create(lv_screen_active());
    ToolSwitcherWidget widget("tool_switcher", printer_state);
    widget.attach(host, lv_screen_active());

    lv_subject_t* blocked = lv_xml_get_subject(nullptr, "tool_switcher_change_blocked");
    REQUIRE(blocked != nullptr);

    // observe<int>() defers through the UpdateQueue, so the gate lands on
    // the next tick — drain before asserting.
    auto tick = [] { helix::ui::UpdateQueue::instance().drain_until_empty(); };

    set_print_state(helix::PrintJobState::PRINTING);
    tick();
    CHECK(lv_subject_get_int(blocked) == 1);

    // PAUSED on a backend that does not self-home is the recovery workflow —
    // blocking it there would hide the backend relaxation entirely.
    set_print_state(helix::PrintJobState::PAUSED);
    tick();
    CHECK(lv_subject_get_int(blocked) == 0);

    set_print_state(helix::PrintJobState::PRINTING);
    tick();
    REQUIRE(lv_subject_get_int(blocked) == 1);
    set_print_state(helix::PrintJobState::STANDBY);
    tick();
    CHECK(lv_subject_get_int(blocked) == 0);

    widget.detach();
    lv_obj_delete(host);
}

TEST_CASE_METHOD(ToolSwitcherGateFixture,
                 "Park is sent only for a mounted tool, a free machine and a backend that can",
                 "[ams][tool-switcher][1784]") {
    using State = helix::PrintJobState;
    struct Row {
        const char* name;
        State state;
        bool mounted;
        bool can_park;
        int parks;
        bool refused; ///< with the reason on screen
    };
    // PAUSED too, unlike a tool change: resuming with the tool docked prints nothing.
    const Row row = GENERATE(Row{"free", State::STANDBY, true, true, 1, false},
                             Row{"printing", State::PRINTING, true, true, 0, true},
                             Row{"paused", State::PAUSED, true, true, 0, true},
                             Row{"empty carriage", State::STANDBY, false, true, 0, false},
                             Row{"backend cannot park", State::STANDBY, true, false, 0, false});
    INFO(row.name);
    set_print_state(row.state);
    backend->can_park = row.can_park;
    if (!row.mounted) {
        ToolState::instance().update_from_status(
            nlohmann::json{{"toolchanger", {{"tool_number", -1}}}});
    }
    REQUIRE((ToolState::instance().active_tool_index() >= 0) == row.mounted);

    ToolSwitcherWidget widget("tool_switcher", printer_state);
    ToolSwitcherTestAccess::park(widget);

    CHECK(backend->park_calls == row.parks);
    CHECK(errors.empty());
    if (row.refused) {
        REQUIRE(warnings.size() == 1);
        CHECK(warnings[0].find("Cannot park while a print is active") != std::string::npos);
    } else if (row.can_park) {
        CHECK(warnings.empty());
    }
}

// A sheet left open when a print starts (prestonbrown/helixscreen#1784)
//
// The sheet is raised while the machine is free, so nothing about it was
// refused when it opened. A print that starts while it is up must still refuse
// whatever it offers, through the same refusals as every other tap.

TEST_CASE_METHOD(LVGLUITestFixture,
                 "a sheet left open when a print starts refuses the head and Park it offers",
                 "[ams][tool-switcher][tool_switcher][1784]") {
    ToolChangerRig rig(3);
    helix::test::set_wire_state(state(), helix::PrintJobState::STANDBY);
    PanelWidgetHarness<ToolSwitcherWidget> h(test_screen(), "tool_switcher", state());
    process_lvgl(30);
    h.resize(2, 2, 160, 60);
    process_lvgl(30);

    lv_obj_send_event(h.child("tool_switcher_face"), LV_EVENT_CLICKED, nullptr);
    REQUIRE(h.widget().has_overlay_open());
    lv_obj_t* list = ToolSwitcherTestAccess::picker_list(h.widget());
    REQUIRE(list != nullptr);
    REQUIRE(lv_obj_get_child_count(list) == 3);
    lv_obj_t* head_row = lv_obj_get_child(list, 1);
    lv_obj_t* park_row = lv_obj_find_by_name(lv_obj_get_parent(list), "tool_park_btn");
    REQUIRE(head_row != nullptr);
    REQUIRE(park_row != nullptr);

    helix::test::set_wire_state(state(), helix::PrintJobState::PRINTING);
    process_lvgl(30);
    REQUIRE(h.widget().has_overlay_open());

    SECTION("a head row") {
        lv_obj_send_event(head_row, LV_EVENT_CLICKED, nullptr);
        CHECK(rig.backend->change_tool_calls == 0);
        REQUIRE(rig.warnings.size() == 1);
        CHECK(rig.warnings[0].find("Cannot run filament operation while printing") !=
              std::string::npos);
    }
    SECTION("the Park row") {
        lv_obj_send_event(park_row, LV_EVENT_CLICKED, nullptr);
        CHECK(rig.backend->park_calls == 0);
        REQUIRE(rig.warnings.size() == 1);
        CHECK(rig.warnings[0].find("Cannot park while a print is active") != std::string::npos);
    }
    CHECK_FALSE(h.widget().has_overlay_open());
}

// Confirm tool changes

namespace {

struct ToolSwitcherConfirmFixture : public LVGLUITestFixture {
    ToolSwitcherConfirmFixture() {
        helix::test::set_wire_state(state(), helix::PrintJobState::STANDBY);
    }
    ToolChangerRig rig{3};
};

} // namespace

TEST_CASE_METHOD(ToolSwitcherConfirmFixture, "with Confirm tool changes on, a head tap asks first",
                 "[ams][tool-switcher][tool-change][confirm]") {
    SafetySettingsManager::instance().set_tool_change_require_confirmation(true);
    ToolSwitcherWidget widget("tool_switcher", state());
    ToolSwitcherTestAccess::select_tool(widget, 1);

    CHECK(rig.backend->change_tool_calls == 0);
    REQUIRE(ModalStack::instance().top_dialog() != nullptr);

    SECTION("confirming changes tool") {
        helix::test::answer_top_modal("btn_primary");
        CHECK(rig.backend->change_tool_calls == 1);
        CHECK(rig.backend->last_tool == 1);
    }
    SECTION("cancelling changes nothing") {
        helix::test::answer_top_modal("btn_secondary");
        CHECK(rig.backend->change_tool_calls == 0);
    }
}
