// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_rpc_error_correlation_normalization.cpp
 * @brief Cross-channel dedup must compare both sides in the SAME normalization.
 *
 * One Klipper rejection reaches the UI on two transport-distinct channels:
 *
 *   (a) the JSON-RPC error response to printer.gcode.script -> routed by
 *       MoonrakerRequestTracker, which calls record_caller_handled() with the
 *       Klipper-supplied `error.message` when the caller owns the error UI;
 *   (b) the broadcast `!! <text>` line on the gcode-response stream -> routed
 *       by GcodeErrorRouter, which asks was_recently_handled() before toasting.
 *
 * Channel (b) words what it recognizes through the error_wording table, which
 * REPLACES the display text ("Must home axis first" reads as a cause and a fix).
 * Channel (a) records the raw text. The dedup match is exact-string by design
 * (see include/rpc_error_correlation.h -- substring would mask unrelated errors
 * sharing a phrase), so a reworded message must dedup on its raw text or the
 * user sees TWO toasts for one rejection on real hardware.
 *
 * These tests drive the REAL tracker and the REAL router -- not the mock's
 * inline gcode_script() dispatch -- so they exercise the production comparison.
 *
 * The router's toast is observed through the notification event hook
 * (tests/ui_test_utils.h), counting error notifications with a title: the
 * router's toast always carries one.
 */

#include "../../include/moonraker_api.h"
#include "../../include/moonraker_client_mock.h"
#include "../../include/printer_state.h"
#include "../../include/rpc_error_correlation.h"
#include "../lvgl_test_fixture.h"
#include "../test_helpers/gcode_error_router_test_access.h"
#include "../test_helpers/log_capture.h"
#include "../test_helpers/moonraker_request_tracker_test_access.h"
#include "../ui_test_utils.h"
#include "core/update_queue.h"
#include "gcode_error_router.h"
#include "moonraker_request.h"
#include "moonraker_request_tracker.h"
#include "recovery_modal_presenter.h"

#include <atomic>
#include <memory>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using namespace helix;

namespace {

nlohmann::json make_error_response(uint64_t id, const std::string& message) {
    return nlohmann::json{{"id", id}, {"error", {{"code", -32000}, {"message", message}}}};
}

struct ChannelResult {
    int router_toasts = 0;
    int suppressions = 0;
    bool caller_cb_fired = false;
    /// Generic "Printer command '...' failed" RPC_ERROR events the tracker
    /// emitted — the OTHER user-visible surface. Counted so a test can pin that
    /// exactly one surface speaks per rejection, not zero and not two.
    int generic_toasts = 0;
};

/// Fixture wrapper: run_both_channels() needs LVGLTestFixture::process_lvgl()
/// to pump present_deferred_toast()'s 150ms re-check timer.
class CorrelationFixture : public LVGLTestFixture {
  protected:
    /// Drives one Klipper rejection through BOTH production channels in the order real
    /// hardware produces them for a gcode.script rejection, and counts BOTH
    /// user-visible surfaces.
    ChannelResult run_both_channels(const std::string& klipper_message,
                                    helix::rpc_error_policy::CallerIntent intent,
                                    bool with_error_cb) {
        rpc_error_correlation::clear_for_test();

        MoonrakerClientMock mock(MoonrakerClientMock::PrinterType::VORON_24);
        PrinterState state;
        state.init_subjects(false);
        MoonrakerAPI api(mock, state);
        helix::ui::RecoveryModalPresenter presenter(nullptr);
        helix::GcodeErrorRouter router(&api, &mock, presenter);

        ChannelResult out;
        int error_notifications = 0;
        helix::ui::set_test_notification_event_hook(
            [&error_notifications](const helix::ui::NotificationEvent& e) {
                if (e.severity == ToastSeverity::ERROR && !e.title.empty()) {
                    ++error_notifications;
                }
            });
        {
            LogCapture log(512);

            MoonrakerRequestTracker tracker;
            PendingRequest req;
            req.id = 0;
            req.method = "printer.gcode.script";
            req.timeout_ms = 5000;
            req.intent = intent;
            req.timestamp = std::chrono::steady_clock::now();
            auto err_fired = std::make_shared<std::atomic<bool>>(false);
            if (with_error_cb) {
                req.error_callback = [err_fired](const MoonrakerError&) { err_fired->store(true); };
            }
            MoonrakerRequestTrackerTestAccess::inject_request(tracker, /*id=*/701, std::move(req));

            int generic = 0;
            tracker.route_response(
                make_error_response(701, klipper_message),
                [&generic](const MoonrakerEvent& evt) {
                    if (evt.type == MoonrakerEventType::RPC_ERROR) {
                        ++generic;
                    }
                },
                nullptr);
            out.caller_cb_fired = err_fired->load();
            out.generic_toasts = generic;

            GcodeErrorRouterTestAccess::process_line(router, "!! " + klipper_message);
            helix::ui::UpdateQueue::instance().drain();
            process_lvgl(400);
            helix::ui::UpdateQueue::instance().drain();

            out.router_toasts = error_notifications;
            out.suppressions = log.count_containing("Suppressing deferred `!!` toast") +
                               log.count_containing("Suppressing duplicate (RPC-handled)");
        }

        helix::ui::set_test_notification_event_hook(nullptr);
        mock.stop_temperature_simulation();
        rpc_error_correlation::clear_for_test();
        return out;
    }
};

} // namespace

TEST_CASE_METHOD(CorrelationFixture, "a caller that surfaces errors reports exactly once",
                 "[moonraker][tracker][dedup][errors]") {
    // The caller's own contextual toast is the single report: the generic fallback and
    // the `!!` copy both stay quiet (key69). The wording table rewords the first message
    // on the router side only, so only a raw-to-raw match pairs the two channels.
    for (const char* message :
         {"Must home axis first", "PRINT_START: chamber not at temperature"}) {
        CAPTURE(message);
        const auto r =
            run_both_channels(message,
                              helix::rpc_error_policy::CallerIntent{/*silent=*/false,
                                                                    /*surfaces_errors=*/true},
                              /*with_error_cb=*/true);

        INFO("router toasts: " << r.router_toasts << " suppressions: " << r.suppressions);
        CHECK(r.caller_cb_fired);
        CHECK(r.generic_toasts == 0);
        CHECK(r.router_toasts == 0);
        CHECK(r.suppressions >= 1);
    }
}

// The invariant: ONE Klipper rejection produces exactly ONE user-visible report.

TEST_CASE_METHOD(CorrelationFixture, "a gcode rejection nobody claims reports exactly once",
                 "[moonraker][tracker][dedup][errors]") {
    // The dominant macro-send shape: on_error == nullptr, not silent. Klipper
    // broadcasts `!!` for the same rejection, so the router is a strictly better
    // surface than the generic "Printer command '...' failed" fallback — but if
    // BOTH speak the user gets two toasts for one failure.
    auto r = run_both_channels("Must home axis first",
                               helix::rpc_error_policy::CallerIntent{/*silent=*/false,
                                                                     /*surfaces_errors=*/false},
                               /*with_error_cb=*/false);

    INFO("generic: " << r.generic_toasts << " router: " << r.router_toasts);
    CHECK(r.generic_toasts + r.router_toasts == 1);
}

TEST_CASE_METHOD(CorrelationFixture, "a silent log-only caller still reports exactly once",
                 "[moonraker][tracker][dedup][errors]") {
    // AmsSubscriptionBackend's shape: silent, error_cb logs only. The generic
    // fallback is opted out, so the `!!` router must be the one that speaks.
    auto r = run_both_channels("AFC_UNLOAD: lane not loaded",
                               helix::rpc_error_policy::CallerIntent{/*silent=*/true,
                                                                     /*surfaces_errors=*/
                                                                     false},
                               /*with_error_cb=*/true);

    INFO("generic: " << r.generic_toasts << " router: " << r.router_toasts);
    CHECK(r.generic_toasts == 0);
    CHECK(r.router_toasts == 1);
}
