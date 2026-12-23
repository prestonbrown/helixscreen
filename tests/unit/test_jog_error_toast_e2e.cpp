// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
// tests/unit/test_jog_error_toast_e2e.cpp

/**
 * @file test_jog_error_toast_e2e.cpp
 * @brief One readable toast per rejected jog, against the mock client.
 *
 * A Klipper rejection arrives twice: as the RPC error, which the caller toasts, and as a `!!`
 * line on the gcode response stream, which the real GcodeErrorRouter must suppress. The
 * broadcast lands first, so the router's deferred re-check is what closes the gap.
 */

#include "../../include/moonraker_api.h"
#include "../../include/moonraker_client_mock.h"
#include "../../include/printer_state.h"
#include "../../include/rpc_error_correlation.h"
#include "../../include/ui_error_reporting.h"
#include "../lvgl_test_fixture.h"
#include "../test_helpers/gcode_error_router_test_access.h"
#include "../test_helpers/log_capture.h"
#include "../test_helpers/printer_state_test_access.h"
#include "../ui_test_utils.h"
#include "core/update_queue.h"
#include "gcode_error_router.h"
#include "printer_print_state.h"
#include "recovery_modal_presenter.h"

#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix;

TEST_CASE_METHOD(LVGLTestFixture, "mock jog rejection surfaces exactly one readable toast",
                 "[api][movement][errors][mock_fidelity][e2e]") {
    rpc_error_correlation::clear_for_test();

    ExclusiveLogCapture log(512);

    MoonrakerClientMock mock(MoonrakerClientMock::PrinterType::VORON_24);
    PrinterState state;
    state.init_subjects(false);
    state.set_klippy_state_sync(KlippyState::READY);
    lv_subject_set_int(state.print_state().get_print_state_enum_subject(),
                       static_cast<int>(PrintJobState::STANDBY));
    helix::PrinterStateTestAccess::set_sustained_idle_timeout_printing(state, false);
    mock.connect("ws://mock/websocket", []() {}, []() {});
    MoonrakerAPI api(mock, state);

    // The Voron 2.4 persona's X max is 175, so a normal-sized jog from here overshoots.
    mock.gcode_script("G28");
    mock.gcode_script("G0 X170");

    helix::ui::RecoveryModalPresenter presenter(nullptr);
    helix::GcodeErrorRouter router(&api, &mock, presenter);

    std::vector<std::string> error_notifications;
    helix::ui::set_test_notification_error_hook(
        [&error_notifications](const std::string& m) { error_notifications.push_back(m); });

    std::string rendered_toast;
    {
        // The MotionPanel jog error handler, verbatim (ui_panel_motion.cpp).
        api.motion().move_relative(50.0, 0.0, 0.0, 6000.0, 600.0, nullptr,
                                   [&](const MoonrakerError& err) {
                                       rendered_toast = err.user_message();
                                       NOTIFY_ERROR("Jog failed: {}", rendered_toast);
                                   });

        // Run past present_deferred_toast()'s 150ms re-check.
        helix::ui::UpdateQueue::instance().drain();
        process_lvgl(400);
        helix::ui::UpdateQueue::instance().drain();

        INFO("rendered toast: " << rendered_toast);
        CHECK(rendered_toast.find("out of range") != std::string::npos);
        CHECK(rendered_toast.find("An unknown error occurred") == std::string::npos);
        CHECK(rendered_toast.rfind("!!", 0) != 0);
        CHECK(log.count_containing("[USER] Jog failed: Move out of range") == 1);
        CHECK(log.count_containing("An unknown error occurred") == 0);

        // Which suppression arm fires depends on channel ordering.
        const int suppressed = log.count_containing("Suppressing deferred `!!` toast") +
                               log.count_containing("Suppressing duplicate (RPC-handled)");
        INFO("suppression log lines: " << suppressed);
        CHECK(suppressed >= 1);

        CHECK(error_notifications == std::vector<std::string>{"Jog failed: " + rendered_toast});
    }
    helix::ui::set_test_notification_error_hook(nullptr);

    mock.stop_temperature_simulation();
    mock.disconnect();
    rpc_error_correlation::clear_for_test();
}
