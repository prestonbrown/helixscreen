// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../lvgl_test_fixture.h"
#include "app_globals.h"
#include "async_lifetime_guard.h"
#include "core/update_queue.h"
#include "error_event.h"
#include "gcode_error_router.h"
#include "led/led_controller.h"
#include "moonraker_api.h"
#include "moonraker_client_mock.h"
#include "printer_motion_state.h"
#include "printer_state.h"
#include "rpc_error_correlation.h"
#include "temperature_controller.h"
#include "toolhead_homing.h"

#include <functional>
#include <string>

#include "../catch_amalgamated.hpp"
#include "catch_amalgamated.hpp"

// Who owns the user-visible report for a failed printer.gcode.script.
//
// `IMoonrakerAPI::execute_gcode`'s trailing `caller_surfaces_errors` answers one
// question: does the caller's `on_error` actually SHOW a human something? When
// it claims yes, MoonrakerRequestTracker (and the mock's inline gcode registry,
// which shares the same helix::rpc_error_policy::decide() call) records the
// message through rpc_error_correlation::record_caller_handled(), and
// GcodeErrorRouter then suppresses its own toast for Klipper's matching `!!`
// broadcast. A callback that only logs must therefore NOT claim it — otherwise
// a rejected macro is reported by nobody at all.
//
// Assertions are on that dedup record (was_recently_handled): it is what mutes the router.
// The mock's gcode handler runs synchronously inside send_jsonrpc().

namespace {

/// Clears the process-wide correlation window on both sides of a test so a
/// record left by an earlier case can never be mistaken for this one's.
class OwnershipFixture : public LVGLTestFixture {
  public:
    OwnershipFixture() {
        helix::rpc_error_correlation::clear_for_test();
    }
    ~OwnershipFixture() override {
        helix::ui::UpdateQueue::instance().drain_until_empty();
        helix::rpc_error_correlation::clear_for_test();
    }
};

constexpr const char* kG28Rejection = "Must home axis first";

/// ensure_homed_then() reads the process-wide PrinterState via
/// get_printer_state() (it takes no state parameter), so the unhomed answer has
/// to be driven there — a local PrinterState owns unrelated subject storage.
helix::PrinterState& unhomed_global_state() {
    helix::PrinterState& state = get_printer_state();
    state.init_subjects(false);
    lv_subject_set_string(state.motion_state().get_homed_axes_subject(), "");
    return state;
}

} // namespace

// Every pre-operation G28 on the AMS backends routes through ensure_homed_then(), whose own
// on_error wrapper is non-null even when the caller passed nullptr.
TEST_CASE_METHOD(OwnershipFixture,
                 "ensure_homed_then claims the `!!` report only for a caller's handler",
                 "[error-center][gcode-ownership][homing]") {
    helix::PrinterState& state = unhomed_global_state();
    for (const bool has_handler : {false, true}) {
        CAPTURE(has_handler);
        helix::rpc_error_correlation::clear_for_test();
        MoonrakerClientMock client(MoonrakerClientMock::PrinterType::VORON_24);
        MoonrakerAPI api(client, state);
        client.force_next_gcode_error(MoonrakerErrorType::JSON_RPC_ERROR, kG28Rejection, "G28");

        helix::AsyncLifetimeGuard guard;
        bool then_ran = false;
        std::string seen;
        std::function<void(const MoonrakerError&)> on_error;
        if (has_handler) {
            on_error = [&seen](const MoonrakerError& e) { seen = e.message; };
        }
        helix::ensure_homed_then(&api, guard, [&then_ran]() { then_ran = true; }, on_error);

        REQUIRE(client.last_send_method() == "printer.gcode.script");
        REQUIRE(client.last_send_script() == "G28");
        CHECK_FALSE(then_ran);
        CHECK(client.current_send_intent().surfaces_errors == has_handler);
        CHECK(helix::rpc_error_correlation::was_recently_handled(kG28Rejection) == has_handler);
        helix::ui::UpdateQueue::instance().drain_until_empty();
        CHECK(seen == (has_handler ? kG28Rejection : ""));
    }
}

// LED backends wrap the caller's on_error in an adapter lambda, so ownership comes from the
// caller's handler, not from the wrapper.
TEST_CASE_METHOD(OwnershipFixture, "LED strip writes claim ownership only for a real handler",
                 "[error-center][gcode-ownership][led]") {
    constexpr const char* kRejection = "Printer is not ready";
    helix::PrinterState state;
    state.init_subjects(false);
    MoonrakerClientMock client(MoonrakerClientMock::PrinterType::VORON_24);
    MoonrakerAPI api(client, state);
    helix::led::NativeBackend backend;
    backend.set_api(&api);

    for (const bool has_handler : {false, true}) {
        CAPTURE(has_handler);
        helix::rpc_error_correlation::clear_for_test();
        client.force_next_gcode_error(MoonrakerErrorType::JSON_RPC_ERROR, kRejection, "SET_LED");
        std::string seen;
        helix::led::NativeBackend::ErrorCallback on_error;
        if (has_handler) {
            on_error = [&seen](const std::string& msg) { seen = msg; };
        }
        backend.set_color("neopixel bar", 1.0, 0.0, 0.0, 0.0, nullptr, on_error);

        REQUIRE(client.last_send_script().find("SET_LED LED=\"bar\"") == 0);
        CHECK(client.current_send_intent().surfaces_errors == has_handler);
        CHECK(helix::rpc_error_correlation::was_recently_handled(kRejection) == has_handler);
        CHECK(seen == (has_handler ? kRejection : ""));
    }
}

// TemperatureController: opts.toast is the flag that decides whether a human
// sees anything, because the NOTIFY_ERROR in its on_err is gated on it.

TEST_CASE_METHOD(OwnershipFixture, "TemperatureController ownership follows opts.toast",
                 "[error-center][gcode-ownership][temperature]") {
    MoonrakerClientMock client(MoonrakerClientMock::PrinterType::VORON_24);
    helix::PrinterState state;
    state.init_subjects(false);
    MoonrakerAPI api(client, state);
    helix::TemperatureController controller(state, &api);

    SECTION("toast=false sends a target nobody will report on") {
        helix::SendOptions opts;
        opts.toast = false;
        controller.set_target("extruder", 200.0, opts);

        REQUIRE(client.last_send_method() == "printer.gcode.script");
        CHECK_FALSE(client.current_send_intent().surfaces_errors);
    }

    SECTION("toast=true keeps the caller's own error toast as the report") {
        helix::SendOptions opts;
        opts.toast = true;
        controller.set_target("extruder", 200.0, opts);

        REQUIRE(client.last_send_method() == "printer.gcode.script");
        CHECK(client.current_send_intent().surfaces_errors);
    }
}

using helix::ErrorEvent;
using helix::ErrorSeverity;
using helix::PresentAs;
using helix::RecoverDispatch;
using helix::RecoveryAction;

TEST_CASE("Error event -> modal, toast or nothing, and what its recover button runs",
          "[error-center][routing][1172]") {
    RecoveryAction hot{"Resume", "RESUME", "a::resume", ""};
    hot.needs_hot_nozzle = true; // a toast has no preheat gate (#1193)
    struct Row {
        const char* name;
        ErrorSeverity severity;
        std::vector<RecoveryAction> actions;
        PresentAs presentation;
        RecoverDispatch dispatch;
    };
    using S = ErrorSeverity;
    using P = PresentAs;
    using D = RecoverDispatch;
    const Row rows[] = {
        {"critical", S::CRITICAL, {}, P::MODAL, D::PLAIN_TOAST},
        {"critical with action",
         S::CRITICAL,
         {{"Reset CFS", "BOX_ERROR_CLEAR", "t"}},
         P::MODAL_WITH_RECOVER,
         D::GCODE},
        {"info", S::INFO, {}, P::NONE, D::PLAIN_TOAST},
        {"warning", S::WARNING, {}, P::TOAST, D::PLAIN_TOAST},
        {"own gcode",
         S::WARNING,
         {{"Re-seat lane", "AFC_RESEAT LANE=lane1", "afc::reseat", ""}},
         P::TOAST_WITH_RECOVER,
         D::GCODE},
        // Identified by its log_tag: an empty gcode alone means "dismiss".
        {"key298",
         S::WARNING,
         {{"Recover", "", "error_classify::key298_recover", ""}},
         P::TOAST_WITH_RECOVER,
         D::RECOVERY_SERVICE},
        // A toast has one button.
        {"two actions",
         S::WARNING,
         {{"Resume", "RESUME", "a::resume", ""}, {"Unload", "TOOL_UNLOAD", "a::unload", ""}},
         P::TOAST_WITH_RECOVER,
         D::ESCALATE_TO_MODAL},
        {"hot nozzle action", S::WARNING, {hot}, P::TOAST_WITH_RECOVER, D::ESCALATE_TO_MODAL},
        // Nothing to run, so a button would do nothing; the fault still shows.
        {"unrunnable action",
         S::WARNING,
         {{"OK", "", "some::dismiss", ""}},
         P::TOAST_WITH_RECOVER,
         D::PLAIN_TOAST},
    };
    for (const auto& r : rows) {
        INFO(r.name);
        ErrorEvent e;
        e.severity = r.severity;
        e.recovery_actions = r.actions;
        CHECK(helix::decide_presentation(e) == r.presentation);
        CHECK(helix::decide_recover_dispatch(e) == r.dispatch);
    }
}
