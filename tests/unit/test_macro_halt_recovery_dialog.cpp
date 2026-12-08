// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
//
// What execute_macro_gcode() DOES with the classifier's answer, as opposed to
// what the classifier returns. test_macro_restart_analysis.cpp pins the
// verdict; this pins the consequence, and the consequence is the part a user
// feels.
//
// Both ExpectedRestart and ExpectedHalt absorb the dropped rpc - the macro did
// what it said, so "<name> failed" is a lie either way. They part company on
// begin_expected_klippy_restart(): it arms a 15s recovery-dialog suppression
// window plus a disconnect-modal suppression, which is right for a host that
// is coming back and wrong for one that is not. A halted printer needs the
// recovery dialog promptly, and it needs no toast of its own - the dialog is a
// full-screen modal that says more than a 3s INFO line could.
//
// Mock stack follows test_begin_expected_restart.cpp: MoonrakerClientMock +
// MoonrakerAPIMock over a stack PrinterState, with the global api left unset:
// the restart window is armed on the api the macro went through. The dropped
// rpc is injected with force_next_gcode_error() rather than
// relying on a mock branch, so the macro name stays arbitrary and the error
// shape is exactly Moonraker's.

#include "ui_emergency_stop.h"
#include "ui_toast_manager.h"

#include "../lvgl_test_fixture.h"
#include "../test_helpers/emergency_stop_test_access.h"
#include "../test_helpers/toast_log.h"
#include "../ui_test_utils.h"
#include "app_globals.h"
#include "core/update_queue.h"
#include "macro_executor.h"
#include "moonraker_api_mock.h"
#include "moonraker_client_mock.h"
#include "moonraker_error.h"
#include "printer_discovery.h"
#include "printer_motion_state.h"
#include "printer_print_state.h"
#include "printer_state.h"

#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using helix::ui::UpdateQueue;

namespace {

/// A macro name that no branch of MoonrakerClientMock::gcode_script() matches,
/// so the only thing that decides the rpc's fate is the forced error below.
constexpr const char* kHaltingMacro = "PANIC_WRAPPER";
constexpr const char* kRestartingMacro = "SAVE_WRAPPER";

class MacroFailureFixture : public LVGLTestFixture {
  public:
    MoonrakerClientMock client{MoonrakerClientMock::PrinterType::VORON_24};
    helix::PrinterState state;
    MoonrakerAPIMock api{client, state};
    helix::PrinterDiscovery hw;

    struct Shown {
        ToastSeverity severity;
        std::string message;
    };
    std::vector<Shown> toasts;

    MacroFailureFixture() {
        state.init_subjects(false);
        helix::ui::set_test_toast_hook([this](ToastSeverity severity, const std::string& m,
                                              uint32_t) { toasts.push_back({severity, m}); });
        // The overlay is a process-wide singleton and Catch2 runs the suite in
        // one process, so an inherited window would make the halt assertion
        // pass for the wrong reason.
        EmergencyStopOverlayTestAccess::reset_suppression(EmergencyStopOverlay::instance());
        hw.set_host_halting_macros({kHaltingMacro});
        hw.set_host_restarting_macros({kRestartingMacro});
    }

    ~MacroFailureFixture() override {
        helix::ui::set_test_toast_hook(nullptr);
        EmergencyStopOverlayTestAccess::reset_suppression(EmergencyStopOverlay::instance());
        settle();
    }

    /// Klipper's host went away mid-command, so Moonraker fails the pending
    /// printer.gcode.script. Scoped to @p macro so nothing else in the mock can
    /// consume it.
    void drop_next_rpc_for(const char* macro) {
        client.force_next_gcode_error(MoonrakerErrorType::CONNECTION_LOST, "Klippy Disconnected",
                                      macro);
    }

    void run(const char* macro) {
        helix::execute_macro_gcode(&api, macro, helix::MacroParamResult{}, "[MacroHaltTest]", hw);
        settle();
    }

    // The rpc callback settles on the calling thread, but the toast and the
    // suppression writes hop the queue, so drain until it stops producing.
    void settle() {
        helix::ui::UpdateQueue::instance().drain_until_empty();
    }
};

} // namespace

TEST_CASE_METHOD(MacroFailureFixture,
                 "A halting macro's dropped rpc must not arm the restart suppression",
                 "[macro][restart][halt]") {
    REQUIRE(helix::macro_host_effect(kHaltingMacro, hw) == helix::MacroHostEffect::Halts);

    drop_next_rpc_for(kHaltingMacro);
    run(kHaltingMacro);

    // The whole point of the branch: no suppression window, so the klippy
    // SHUTDOWN that follows raises the recovery dialog at once instead of
    // being held back for 15 seconds.
    CHECK_FALSE(EmergencyStopOverlay::instance().is_recovery_suppressed());
    CHECK(api.suppress_disconnect_modal_calls() == 0);

    // And nothing is said: not the false "<name> failed" (that is the absorb),
    // and not "Firmware restarting..." either, which would promise a recovery
    // that is not coming.
    CHECK(toasts.empty());
}

TEST_CASE_METHOD(MacroFailureFixture,
                 "A restarting macro's dropped rpc still arms the restart suppression",
                 "[macro][restart][halt]") {
    // The control. Without it the halt assertions above could pass because the
    // rpc never failed, or because execute_macro_gcode() never reached its
    // error callback at all.
    REQUIRE(helix::macro_host_effect(kRestartingMacro, hw) == helix::MacroHostEffect::Restarts);

    drop_next_rpc_for(kRestartingMacro);
    run(kRestartingMacro);

    CHECK(EmergencyStopOverlay::instance().is_recovery_suppressed());
    CHECK(api.suppress_disconnect_modal_calls() == 1);

    REQUIRE(toasts.size() == 1);
    CHECK(toasts[0].severity == ToastSeverity::INFO);
    CHECK_FALSE(toasts[0].message.empty());
}

TEST_CASE_METHOD(MacroFailureFixture, "An ordinary macro's failed rpc is still reported",
                 "[macro][restart][halt]") {
    // The third branch, so "no toast" cannot be mistaken for "this path says
    // nothing about anything". A macro that reaches neither family really did
    // fail and the user has to hear about it.
    const char* plain = "PLAIN_WRAPPER";
    REQUIRE(helix::macro_host_effect(plain, hw) == helix::MacroHostEffect::None);

    drop_next_rpc_for(plain);
    run(plain);

    CHECK_FALSE(EmergencyStopOverlay::instance().is_recovery_suppressed());
    CHECK(api.suppress_disconnect_modal_calls() == 0);

    REQUIRE(toasts.size() == 1);
    CHECK(toasts[0].severity == ToastSeverity::ERROR);
}

TEST_CASE_METHOD(MacroFailureFixture, "A machine gcode's outcome toasts its name from the queue",
                 "[macro][toast]") {
    helix::test::ToastLog log;
    helix::MachineGcode cmd;
    cmd.gcode = cmd.log_name = "PLAIN_WRAPPER";
    cmd.display_name = "Plain";

    SECTION("sent") {
        helix::execute_machine_gcode(&api, cmd, "[MacroToastTest]");
        CHECK(log.shown.empty());
        settle();
        log.expect_one(ToastSeverity::SUCCESS, "Plain sent", 2000);
    }
    SECTION("failed") {
        drop_next_rpc_for(cmd.gcode.c_str());
        helix::execute_machine_gcode(&api, cmd, "[MacroToastTest]");
        CHECK(log.shown.empty());
        settle();
        log.expect_one(ToastSeverity::ERROR, "Plain failed", 4000);
    }
}

TEST_CASE_METHOD(MacroFailureFixture, "A refused or unhomeable calibration says so",
                 "[macro][toast]") {
    helix::test::ToastLog log;
    helix::MachineGcode cmd;
    cmd.gcode = cmd.log_name = "PLAIN_WRAPPER";
    cmd.display_name = "Plain";
    helix::PrinterState& printer = get_printer_state();
    printer.init_subjects(false);

    SECTION("a print holds the machine") {
        lv_subject_t* blocked = printer.print_state().get_machine_motion_blocked_subject();
        lv_subject_set_int(blocked, 1);
        helix::start_calibration_gcode(&api, cmd, /*needs_home=*/false, "[MacroToastTest]");
        log.expect_one(ToastSeverity::WARNING, "Cannot calibrate while printing", 3000);
        lv_subject_set_int(blocked, 0);
    }
    SECTION("homing fails") {
        // The homed axes live on the process-wide PrinterState, which an earlier
        // case may have left homed; an unhomed toolhead is what sends the G28.
        lv_subject_set_string(printer.motion_state().get_homed_axes_subject(), "");
        client.force_next_gcode_error(MoonrakerErrorType::CONNECTION_LOST, "Klippy Disconnected",
                                      "G28");
        helix::start_calibration_gcode(&api, cmd, /*needs_home=*/true, "[MacroToastTest]");
        settle();
        log.expect_one(ToastSeverity::ERROR, "Plain failed", 4000);
    }
}

// MachineGcode::on_finished: runs once, on the main thread, however the send ends.

TEST_CASE_METHOD(MacroFailureFixture,
                 "A machine gcode with no API to send through still reports that it finished",
                 "[macro][machine_gcode][2044]") {
    helix::MachineGcode cmd;
    cmd.gcode = cmd.log_name = "PLAIN_WRAPPER";
    cmd.display_name = "Plain";
    bool finished = false;
    cmd.on_finished = [&finished] { finished = true; };

    helix::execute_machine_gcode(nullptr, cmd, "[MacroToastTest]");

    CHECK(finished);
}

TEST_CASE_METHOD(MacroFailureFixture,
                 "A machine gcode reports that it finished once the printer has answered",
                 "[macro][machine_gcode][2044]") {
    helix::test::ToastLog log;
    helix::MachineGcode cmd;
    cmd.gcode = cmd.log_name = "PLAIN_WRAPPER";
    cmd.display_name = "Plain";
    int finished = 0;
    cmd.on_finished = [&finished] { ++finished; };

    SECTION("answered") {
        helix::execute_machine_gcode(&api, cmd, "[MacroToastTest]");
        settle();
        CHECK(finished == 1);
    }
    SECTION("failed") {
        drop_next_rpc_for(cmd.gcode.c_str());
        helix::execute_machine_gcode(&api, cmd, "[MacroToastTest]");
        settle();
        CHECK(finished == 1);
    }
}

TEST_CASE_METHOD(MacroFailureFixture,
                 "A calibration with no API to send through still reports that it finished",
                 "[macro][machine_gcode][2044]") {
    get_printer_state().init_subjects(false);
    helix::MachineGcode cmd;
    cmd.gcode = cmd.log_name = "PLAIN_WRAPPER";
    cmd.display_name = "Plain";
    bool finished = false;
    cmd.on_finished = [&finished] { finished = true; };

    helix::start_calibration_gcode(nullptr, cmd, /*needs_home=*/true, "[MacroToastTest]");

    CHECK(finished);
}

TEST_CASE_METHOD(MacroFailureFixture, "A calibration that cannot home reports that it finished",
                 "[macro][machine_gcode][2044]") {
    helix::test::ToastLog log;
    get_printer_state().init_subjects(false);
    helix::MachineGcode cmd;
    cmd.gcode = cmd.log_name = "PLAIN_WRAPPER";
    cmd.display_name = "Plain";
    int finished = 0;
    cmd.on_finished = [&finished] { ++finished; };

    client.force_next_gcode_error(MoonrakerErrorType::CONNECTION_LOST, "Klippy Disconnected",
                                  "G28");
    helix::start_calibration_gcode(&api, cmd, /*needs_home=*/true, "[MacroToastTest]");
    settle();

    // The homing failure toasts, so the refusal path ran to its callback.
    REQUIRE(log.shown.size() == 1);
    CHECK(finished == 1);
}
