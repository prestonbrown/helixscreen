// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// A READY that ends a restart whose flow suppressed the recovery dialog toasts directly, since
// there is no dialog to dismiss; a READY with nothing expected stays quiet.

#include "ui_emergency_stop.h"
#include "ui_toast_manager.h"

#include "../test_fixtures.h"
#include "../test_helpers/emergency_stop_test_access.h"
#include "../ui_test_utils.h"
#include "core/update_queue.h"
#include "moonraker_api.h"
#include "printer_state.h"

#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using helix::KlippyState;
using helix::ui::UpdateQueue;

namespace {

class ReadyToastFixture : public XMLTestFixture {
  public:
    ReadyToastFixture() {
        ToastManager::instance().init();
        auto& estop = EmergencyStopOverlay::instance();
        estop.init(state(), &api());
        estop.init_subjects();
        estop.create(); // subscribes the klippy_state observer

        // Park klippy in SHUTDOWN with the dialog suppressed: the first-fire skip is burned and no
        // dialog is up, so the READY below takes the toast path.
        estop.suppress_recovery_dialog(recovery_suppression::LONG);
        state().set_klippy_state_sync(KlippyState::SHUTDOWN);
        settle();
        settle();
        EmergencyStopOverlayTestAccess::reset_suppression(estop);
    }

    ~ReadyToastFixture() override {
        auto& estop = EmergencyStopOverlay::instance();
        EmergencyStopOverlayTestAccess::reset_suppression(estop);
        EmergencyStopOverlayTestAccess::set_restart_in_progress(estop, false);
        estop.deinit_subjects();
        helix::ui::set_test_toast_hook(nullptr);
        UpdateQueue::instance().drain();
    }

    // The READY branch hops through async_call, so a single drain leaves the toast in flight.
    void settle() {
        UpdateQueue::instance().drain_until_empty(16);
    }

    struct Shown {
        ToastSeverity severity;
        std::string message;
    };
    std::vector<Shown> shown;

    /// Drive one klippy READY transition with every toast routed into `shown`.
    void go_ready() {
        helix::ui::set_test_toast_hook([this](ToastSeverity severity, const std::string& message,
                                              uint32_t) { shown.push_back({severity, message}); });
        state().set_klippy_state_sync(KlippyState::READY);
        settle();
        settle(); // the READY branch hops through async_call before toasting
        helix::ui::set_test_toast_hook(nullptr);
    }
};

} // namespace

TEST_CASE_METHOD(ReadyToastFixture,
                 "A READY ending an expected restart announces the printer ready",
                 "[recovery][readytoast]") {
    auto& estop = EmergencyStopOverlay::instance();
    const bool suppressed = GENERATE(true, false);
    CAPTURE(suppressed);
    if (suppressed) {
        estop.suppress_recovery_dialog(recovery_suppression::LONG); // SAVE_CONFIG and the like
    } else {
        EmergencyStopOverlayTestAccess::set_restart_in_progress(estop,
                                                                true); // the dialog's Restart
    }
    go_ready();

    REQUIRE(shown.size() == 1);
    CHECK(shown[0].severity == ToastSeverity::SUCCESS);
    CHECK_FALSE(shown[0].message.empty());
}

TEST_CASE_METHOD(ReadyToastFixture, "A plain READY with nothing expected stays silent",
                 "[recovery][readytoast]") {
    // The first READY at app start.
    go_ready();

    CHECK(shown.empty());
}
