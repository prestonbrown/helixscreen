// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_estop_confirmation.cpp
 * @brief The E-Stop confirmation cycle: first press asks, second press confirms,
 *        and a dialog dismissed any other way never leaves the button dead.
 *
 * The navbar E-Stop stays above modal backdrops, so it can be pressed again while
 * its own confirmation is up. The dialog handle must clear itself when the dialog
 * object is freed, or a backdrop tap leaves it set and every later press reads as
 * "already visible" (#1795).
 *
 * Run with: ./build/bin/helix-tests "[estop][confirmation]"
 */

#include "ui_emergency_stop.h"
#include "ui_modal.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/emergency_stop_test_access.h"
#include "core/update_queue.h"
#include "moonraker_api_mock.h"
#include "moonraker_client_mock.h"

#include "../catch_amalgamated.hpp"

namespace {

using Access = EmergencyStopOverlayTestAccess;

/// Counts stop requests and never answers them, so no recovery dialog follows.
class CountingApi : public MoonrakerAPIMock {
  public:
    using MoonrakerAPIMock::MoonrakerAPIMock;

    void emergency_stop(SuccessCallback, ErrorCallback) override {
        ++stop_requests;
    }

    int stop_requests = 0;
};

class EstopConfirmationFixture : public LVGLUITestFixture {
  public:
    MoonrakerClientMock client{MoonrakerClientMock::PrinterType::VORON_24};
    CountingApi counting_api{client, state()};
    EmergencyStopOverlay& estop = EmergencyStopOverlay::instance();

    EstopConfirmationFixture() {
        estop.init(state(), &counting_api);
        estop.create();
        estop.set_require_confirmation(true);
        settle();
    }

    ~EstopConfirmationFixture() override {
        estop.set_require_confirmation(false);
        Access::reset_recovery_reason(estop);
        Access::reset_dependencies(estop);
        settle();
    }

    void settle() {
        process_lvgl(20);
        helix::ui::UpdateQueue::instance().drain();
    }

    void press() {
        Access::handle_click(estop);
        settle();
    }

    bool dialog_up() const {
        return Access::confirmation_dialog(estop) != nullptr;
    }
};

} // namespace

TEST_CASE_METHOD(EstopConfirmationFixture, "E-Stop: the first press asks for confirmation",
                 "[estop][confirmation]") {
    REQUIRE_FALSE(dialog_up());

    press();

    CHECK(dialog_up());
    CHECK(counting_api.stop_requests == 0);
}

TEST_CASE_METHOD(EstopConfirmationFixture,
                 "E-Stop: a confirmation closed by a backdrop tap does not kill the button",
                 "[estop][confirmation][1795]") {
    press();
    REQUIRE(dialog_up());

    // A backdrop tap or ESC hides the modal without going through the overlay.
    helix::ui::modal_hide(Access::confirmation_dialog(estop));
    settle();
    REQUIRE_FALSE(dialog_up());

    press();

    CHECK(dialog_up());
    CHECK(counting_api.stop_requests == 0);
}

TEST_CASE_METHOD(EstopConfirmationFixture,
                 "E-Stop: a second press while the dialog is up confirms, exactly once",
                 "[estop][confirmation]") {
    press();
    REQUIRE(dialog_up());

    press();

    CHECK(counting_api.stop_requests == 1);
    CHECK_FALSE(dialog_up());
}

TEST_CASE_METHOD(EstopConfirmationFixture,
                 "E-Stop: cancel sends nothing and the next press starts the cycle again",
                 "[estop][confirmation]") {
    press();
    REQUIRE(dialog_up());

    Access::estop_dialog_cancel_clicked();
    settle();

    CHECK(counting_api.stop_requests == 0);
    CHECK_FALSE(dialog_up());

    press();
    CHECK(dialog_up());
    CHECK(counting_api.stop_requests == 0);
}

TEST_CASE_METHOD(EstopConfirmationFixture, "E-Stop: the confirm button stops once and closes",
                 "[estop][confirmation]") {
    press();
    REQUIRE(dialog_up());

    Access::estop_dialog_confirm_clicked();
    settle();

    CHECK(counting_api.stop_requests == 1);
    CHECK_FALSE(dialog_up());
}

TEST_CASE_METHOD(EstopConfirmationFixture,
                 "E-Stop: with confirmation off a press stops at once and shows no dialog",
                 "[estop][confirmation]") {
    estop.set_require_confirmation(false);

    press();

    CHECK(counting_api.stop_requests == 1);
    CHECK_FALSE(dialog_up());
}

TEST_CASE_METHOD(EstopConfirmationFixture,
                 "E-Stop: a recovery dialog dismissed by hand does not block the next one",
                 "[estop][confirmation][recovery]") {
    REQUIRE(Access::show_recovery_for_main(estop, RecoveryReason::DISCONNECTED));
    settle();
    REQUIRE(Access::recovery_dialog(estop) != nullptr);

    helix::ui::modal_hide(Access::recovery_dialog(estop));
    settle();
    REQUIRE(Access::recovery_dialog(estop) == nullptr);

    Access::reset_recovery_reason(estop);
    REQUIRE(Access::show_recovery_for_main(estop, RecoveryReason::DISCONNECTED));
    settle();

    CHECK(Access::recovery_dialog(estop) != nullptr);
}
