// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
//
// What execute_macro_gcode() and execute_machine_gcode() do when the rpc drops. A macro that halts
// or restarts Klipper's host did what it said, so "<name> failed" would be a lie; only the restart
// arms the recovery-dialog suppression window. The dropped rpc is forced on the mock, so the macro
// name is arbitrary.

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

#include <optional>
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

TEST_CASE_METHOD(MacroFailureFixture, "A macro's dropped rpc is absorbed by what the macro does",
                 "[macro][restart][halt]") {
    using helix::MacroHostEffect;
    struct Row {
        const char* macro;
        MacroHostEffect effect;
        bool suppresses; // the 15 s recovery-dialog window and the disconnect modal
        std::optional<ToastSeverity> toast;
    };
    const Row rows[] = {
        // The host is not coming back: the recovery dialog shows at once and says it all.
        {kHaltingMacro, MacroHostEffect::Halts, false, std::nullopt},
        {kRestartingMacro, MacroHostEffect::Restarts, true, ToastSeverity::INFO},
        // Reaches neither: it really did fail.
        {"PLAIN_WRAPPER", MacroHostEffect::None, false, ToastSeverity::ERROR},
    };
    for (const auto& row : rows) {
        INFO(row.macro);
        EmergencyStopOverlayTestAccess::reset_suppression(EmergencyStopOverlay::instance());
        toasts.clear();
        const int modal_calls = api.suppress_disconnect_modal_calls();
        REQUIRE(helix::macro_host_effect(row.macro, hw) == row.effect);

        drop_next_rpc_for(row.macro);
        run(row.macro);

        CHECK(EmergencyStopOverlay::instance().is_recovery_suppressed() == row.suppresses);
        CHECK(api.suppress_disconnect_modal_calls() - modal_calls == (row.suppresses ? 1 : 0));
        REQUIRE(toasts.size() == (row.toast ? 1u : 0u));
        if (row.toast) {
            CHECK(toasts[0].severity == *row.toast);
            CHECK_FALSE(toasts[0].message.empty());
        }
    }
}

// MachineGcode::on_finished runs once, on the main thread, however the send ends.
TEST_CASE_METHOD(MacroFailureFixture,
                 "A machine gcode toasts its outcome from the queue and reports it finished",
                 "[macro][toast][machine_gcode][2044]") {
    helix::test::ToastLog log;
    helix::MachineGcode cmd;
    cmd.gcode = cmd.log_name = "PLAIN_WRAPPER";
    cmd.display_name = "Plain";
    int finished = 0;
    cmd.on_finished = [&finished] { ++finished; };
    const bool fails = GENERATE(false, true);
    CAPTURE(fails);
    if (fails) {
        drop_next_rpc_for(cmd.gcode.c_str());
    }

    helix::execute_machine_gcode(&api, cmd, "[MacroToastTest]");
    CHECK(log.shown.empty());
    settle();

    if (fails) {
        log.expect_one(ToastSeverity::ERROR, "Plain failed", 4000);
    } else {
        log.expect_one(ToastSeverity::SUCCESS, "Plain sent", 2000);
    }
    CHECK(finished == 1);
}

TEST_CASE_METHOD(MacroFailureFixture,
                 "A refused or unhomeable calibration says so and reports it finished",
                 "[macro][toast][machine_gcode][2044]") {
    helix::test::ToastLog log;
    helix::MachineGcode cmd;
    cmd.gcode = cmd.log_name = "PLAIN_WRAPPER";
    cmd.display_name = "Plain";
    int finished = 0;
    cmd.on_finished = [&finished] { ++finished; };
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
        CHECK(finished == 1);
    }
}

TEST_CASE_METHOD(MacroFailureFixture, "With no API to send through, both sends still finish",
                 "[macro][machine_gcode][2044]") {
    get_printer_state().init_subjects(false);
    helix::MachineGcode cmd;
    cmd.gcode = cmd.log_name = "PLAIN_WRAPPER";
    cmd.display_name = "Plain";
    int finished = 0;
    cmd.on_finished = [&finished] { ++finished; };

    helix::execute_machine_gcode(nullptr, cmd, "[MacroToastTest]");
    CHECK(finished == 1);
    helix::start_calibration_gcode(nullptr, cmd, /*needs_home=*/true, "[MacroToastTest]");
    CHECK(finished == 2);
}

// MachineGcode::on_finished: runs once, on the main thread, however the send ends.
