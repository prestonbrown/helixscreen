// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_cancel_interrupt_report.cpp
 * @brief A cancel's own "Command interrupted" never reaches the user as a fault.
 *
 * Cancelling during a heater wait sends HEATER_INTERRUPT, and the firmware
 * answers "!! Command interrupted" while print_stats still says printing. The
 * real router, classifier and AbortManager decide whether that line is the
 * cancel's own answer (logged only) or another sender's (a toast) (#2249).
 */

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/abort_manager_test_access.h"
#include "../test_helpers/gcode_error_router_test_access.h"
#include "../test_helpers/print_state_test_drivers.h"
#include "../ui_test_utils.h"
#include "abort_manager.h"
#include "app_globals.h"
#include "core/update_queue.h"
#include "fault_modal_registry.h"
#include "fault_surface_correlation.h"
#include "gcode_error_router.h"
#include "printer_state.h"
#include "recovery_modal_presenter.h"
#include "rpc_error_correlation.h"

#include <memory>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix;

namespace {

constexpr const char* kInterruptedLine = "!! Command interrupted";

class CancelInterruptFixture : public LVGLUITestFixture {
  public:
    CancelInterruptFixture() {
        rpc_error_correlation::clear_for_test();
        fault_surface_correlation::clear_for_test();
        AbortManagerTestAccess::reset(AbortManager::instance());
        test::set_wire_state(get_printer_state(), PrintJobState::PRINTING);
        ui::set_test_notification_event_hook(
            [this](const ui::NotificationEvent& e) { reports.push_back(e); });
        presenter = std::make_unique<ui::RecoveryModalPresenter>(nullptr);
        router = std::make_unique<GcodeErrorRouter>(nullptr, nullptr, *presenter);
    }

    ~CancelInterruptFixture() override {
        ui::set_test_notification_event_hook(nullptr);
        router.reset();
        presenter.reset();
        AbortManagerTestAccess::reset(AbortManager::instance());
        test::set_wire_state(get_printer_state(), PrintJobState::STANDBY);
        ui::UpdateQueue::instance().drain();
        rpc_error_correlation::clear_for_test();
        fault_surface_correlation::clear_for_test();
    }

    void console(const std::string& line) {
        GcodeErrorRouterTestAccess::process_line(*router, line);
        ui::UpdateQueue::instance().drain();
        process_lvgl(300);
        ui::UpdateQueue::instance().drain();
    }

    std::vector<ui::NotificationEvent> reports;
    std::unique_ptr<ui::RecoveryModalPresenter> presenter;
    std::unique_ptr<GcodeErrorRouter> router;
};

} // namespace

TEST_CASE_METHOD(CancelInterruptFixture,
                 "A cancel that interrupted a heater wait raises no fault for it",
                 "[abort][error-center][2249]") {
    auto& m = AbortManager::instance();
    AbortManagerTestAccess::set_state(m, AbortManager::State::SENT_CANCEL);
    AbortManagerTestAccess::mark_heater_interrupt_sent(m);

    console(kInterruptedLine);

    CHECK(reports.empty());
}

TEST_CASE_METHOD(CancelInterruptFixture,
                 "A Command interrupted another client asked for is a toast, not a fault dialog",
                 "[abort][error-center][2249]") {
    console(kInterruptedLine);

    REQUIRE(reports.size() == 1);
    CHECK(reports.front().message.find("Command interrupted") != std::string::npos);
    CHECK_FALSE(reports.front().sticky);
    // The toast arm, not the printer-fault dialog: only toasts are held and
    // shown late.
    CHECK(GcodeErrorRouterTestAccess::deferred_shown_count(*router) == 1);
    CHECK(ui::tracked_fault_modal_count() == 0);
}
