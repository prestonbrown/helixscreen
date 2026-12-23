// Copyright (C) 2025-2026 356C LLC
// tests/unit/test_print_control_buttons.cpp
// SPDX-License-Identifier: GPL-3.0-or-later
#include "../lvgl_test_fixture.h"
#include "../test_helpers/happy_hare_test_fixtures.h"
#include "../test_helpers/print_control_buttons_test_access.h"
#include "../test_helpers/printer_state_test_access.h"
#include "app_globals.h"
#include "core/update_queue.h"
#include "gcode_error_router.h"
#include "print_control_buttons.h"
#include "printer_print_state.h"
#include "printer_state.h"
#include "recovery_modal_presenter.h"
#include "system_settings_manager.h"

#include <lvgl.h>
#include <string>

#include "../catch_amalgamated.hpp"
using ButtonsAccess = helix::ui::PrintControlButtonsTestAccess;

namespace {

struct ControlButtonsFixture : LVGLTestFixture {
    ControlButtonsFixture() {
        // Tear the controller down FIRST: its observer is registered on the
        // print_state_enum subject. PrinterStateTestAccess::reset() deinits that
        // subject (freeing its observers in LVGL); resetting the controller
        // observer afterwards would lv_observer_delete() a freed observer (UAF
        // across sequential test cases — the singleton persists).
        ButtonsAccess::reset();

        // Fresh PrinterState subjects so print_state_enum is valid to observe.
        helix::PrinterStateTestAccess::reset(get_printer_state());
        get_printer_state().init_subjects(false);

        helix::ui::PrintControlButtons::instance().init_subjects();
    }
};

std::string read_str(const char* name) {
    return lv_subject_get_string(lv_xml_get_subject(nullptr, name));
}
void set_print_state(helix::PrintJobState s) {
    lv_subject_set_int(get_printer_state().print_state().get_print_state_enum_subject(),
                       static_cast<int>(s));
    // observe<int> defers via queue_update — drain so the controller reacts.
    helix::ui::UpdateQueue::instance().drain_until_empty();
}

} // namespace

TEST_CASE_METHOD(ControlButtonsFixture, "klipper error also releases a pending pause",
                 "[print_control][slow]") {
    using helix::ui::PendingAction;
    using helix::ui::PrintControlButtons;

    set_print_state(helix::PrintJobState::PRINTING);
    ButtonsAccess::set_pending(PendingAction::Pausing);
    REQUIRE(read_str("print_control_primary_label") == "Pausing...");

    PrintControlButtons::instance().notify_printer_error("Move out of range");

    REQUIRE(ButtonsAccess::pending() == PendingAction::None);
    REQUIRE(read_str("print_control_primary_label") == "Pause");
}
