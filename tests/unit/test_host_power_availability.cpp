// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_split_button.h"

#include "../../src/ui/panel_widgets/shutdown_widget.h"
#include "../lvgl_test_fixture.h"
#include "../lvgl_ui_test_fixture.h"
#include "../test_fixtures.h"
#include "../test_helpers/filament_sensor_manager_test_access.h"
#include "../test_helpers/post_unload_grace_test_access.h"
#include "../test_helpers/scoped_runtime_config.h"
#include "../ui_test_utils.h"
#include "ams_backend_ad5x_ifs.h"
#include "ams_backend_cfs.h"
#include "ams_state.h"
#include "app_globals.h"
#include "async_lifetime_guard.h"
#include "config.h"
#include "core/static_subject_registry.h"
#include "core/update_queue.h"
#include "filament_sensor_manager.h"
#include "lvgl/lvgl.h"
#include "moonraker_api_mock.h"
#include "moonraker_error.h"
#include "platform_info.h"
#include "print_lifecycle_state.h"
#include "printer_print_state.h"
#include "printer_state.h"
#include "system/update_checker.h"
#include "test_helpers/printer_state_test_access.h"
#include "test_helpers/update_checker_test_access.h"
#include "upgrade_nudge.h"

#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

// A screen that cannot power its own host offers only the printer.
//
// platform_screen_power_supported() is false on Android, an app with no
// logind, systemctl or busybox to call. Such a screen still shuts down and
// reboots the printer, through Moonraker RPCs any client can send, and never
// reaches SystemPower: not from its dialog, and not after a failed RPC.

using namespace helix;

namespace {

/// RAII platform-override guard — every test that flips the override restores
/// it on scope exit so one failure cannot leak Android-ness into other tests.
class PlatformOverrideGuard {
  public:
    explicit PlatformOverrideGuard(int value) {
        set_platform_override(value);
    }
    ~PlatformOverrideGuard() {
        set_platform_override(-1);
    }
};

/// Counts machine.shutdown requests and fails each one, or accepts it.
class FailingShutdownApi : public MoonrakerAPIMock {
  public:
    using MoonrakerAPIMock::MoonrakerAPIMock;

    int shutdowns = 0;
    bool accepts = false;

    void machine_shutdown(SuccessCallback on_success, ErrorCallback on_error) override {
        ++shutdowns;
        if (accepts) {
            on_success();
            return;
        }
        on_error(MoonrakerError::connection_lost("machine.shutdown"));
    }
    [[nodiscard]] bool is_connected() const override {
        return true;
    }
};

/// Records every toast while alive.
class ToastLog {
  public:
    ToastLog() {
        helix::ui::set_test_toast_hook([this](ToastSeverity, const std::string& message, uint32_t) {
            messages.push_back(message);
        });
    }
    ~ToastLog() {
        helix::ui::set_test_toast_hook(nullptr);
    }
    [[nodiscard]] bool has(const std::string& message) const {
        for (const auto& m : messages) {
            if (m == message) {
                return true;
            }
        }
        return false;
    }
    std::vector<std::string> messages;
};

} // namespace

TEST_CASE_METHOD(XMLTestFixture, "show_shutdown_dialog on Android offers only the printer",
                 "[android][shutdown][power]") {
    REQUIRE(register_component("shutdown_modal"));
    ui_split_button_init();
    // ShutdownModal registers its subjects into the component scope once per
    // process; this fixture's scope is new, so drop the stale registration.
    StaticSubjectRegistry::instance().deinit_one("ShutdownModal");

    // Both entry points (home widget, Advanced panel rows) funnel through
    // show_shutdown_dialog.
    PlatformOverrideGuard android(1);
    ShutdownModal modal;
    helix::AsyncLifetimeGuard lifetime;
    helix::show_shutdown_dialog(&api(), modal, lifetime, test_screen());
    REQUIRE(modal.is_visible());
    process_lvgl(10);

    lv_obj_t* dlg = modal.dialog();
    lv_obj_t* dual = lv_obj_find_by_name(dlg, "dual_buttons");
    lv_obj_t* printer_text = lv_obj_find_by_name(dlg, "confirm_printer");
    REQUIRE(dual != nullptr);
    REQUIRE(printer_text != nullptr);
    CHECK(lv_obj_is_hidden(dual));
    CHECK_FALSE(lv_obj_is_hidden(printer_text));

    modal.hide();
    process_lvgl(10);
}

TEST_CASE_METHOD(XMLTestFixture, "A failed printer shutdown on Android never powers this device",
                 "[android][shutdown][power]") {
    REQUIRE(register_component("shutdown_modal"));
    ui_split_button_init();
    StaticSubjectRegistry::instance().deinit_one("ShutdownModal");
    // Test mode turns a local power action into a toast instead of a real one.
    ScopedRuntimeConfig scoped_config;
    REQUIRE(get_runtime_config() != nullptr);
    get_runtime_config()->test_mode = true;
    ToastLog toasts;

    PlatformOverrideGuard android(1);
    FailingShutdownApi failing_api{client(), state()};
    ShutdownModal modal;
    helix::AsyncLifetimeGuard lifetime;
    helix::show_shutdown_dialog(&failing_api, modal, lifetime, test_screen());
    REQUIRE(modal.is_visible());

    modal.fire_printer_shutdown();
    helix::ui::UpdateQueue::instance().drain_until_empty(16);

    CHECK(failing_api.shutdowns == 1);
    CHECK(toasts.has("Shutdown failed"));
    CHECK_FALSE(toasts.has("TEST: would shut down screen"));

    modal.hide();
    process_lvgl(10);
}

TEST_CASE_METHOD(XMLTestFixture,
                 "The still-reachable check after a shutdown is silent once the printer changed",
                 "[shutdown][power]") {
    ToastLog toasts;
    FailingShutdownApi printer{client(), state()};
    printer.accepts = true;
    IMoonrakerAPI* const before = get_moonraker_api();
    ShutdownModal modal;
    helix::AsyncLifetimeGuard lifetime;
    PlatformOverrideGuard android(1);
    REQUIRE(register_component("shutdown_modal"));
    ui_split_button_init();
    StaticSubjectRegistry::instance().deinit_one("ShutdownModal");
    const bool switched = GENERATE(false, true);
    set_moonraker_api(&printer);
    helix::show_shutdown_dialog(&printer, modal, lifetime, test_screen());
    modal.fire_printer_shutdown();
    helix::ui::UpdateQueue::instance().drain_until_empty(16);
    Config* config = Config::get_instance();
    const std::string first = config->get_active_printer_id();
    config->set<std::string>("/printers/another/moonraker_host", "192.0.2.1");
    REQUIRE((!switched || config->set_active_printer("another")));
    process_lvgl(21000);
    CHECK(toasts.has("Shutdown failed — host is still reachable") == !switched);
    config->set_active_printer(first);
    set_moonraker_api(before);
    modal.hide();
    process_lvgl(10);
}

TEST_CASE_METHOD(LVGLUITestFixture, "Local power refuses on a screen that cannot power itself",
                 "[android][shutdown][power]") {
    // Test mode turns a local power action into a toast instead of a real one.
    ScopedRuntimeConfig scoped_config;
    REQUIRE(get_runtime_config() != nullptr);
    get_runtime_config()->test_mode = true;
    ToastLog toasts;

    SECTION("desktop reaches the local path") {
        PlatformOverrideGuard desktop(0);
        CHECK(invoke_local_power(/*is_reboot=*/false) == PowerResult::Dispatched);
        CHECK(toasts.has("TEST: would shut down screen"));
    }
    SECTION("Android does not") {
        PlatformOverrideGuard android(1);
        CHECK(invoke_local_power(/*is_reboot=*/true) == PowerResult::Failed);
        CHECK(toasts.messages.empty());
    }
}

// Print-state guards that must count Preparing, not just PRINTING/PAUSED.
//
// Two consumers of the published `print_lifecycle` subject that used to compare
// the raw job state against PRINTING (|| PAUSED) and now ask
// job_holds_machine():
//
//  1. FilamentSensorManager's AD5X-IFS idle-unload toast suppression. The
//     firmware pulls filament back out of the toolhead between prints, so a
//     head-sensor-empty while nothing is running is noise. A head-empty during
//     a host-side pre-print block is NOT that, and swallowing it hides a real
//     failure at the worst possible moment.
//
//  2. UpgradeNudge's visibility gate. A user who has just committed to a print
//     is the last person who wants an upgrade prompt, and a paused print is
//     still mid-print.
//
//  3. The sensor-edge toast's runout-surface ownership term (#1388): during a
//     job, a backend that raises its own runout fault owns the surface and the
//     toast yields; a backend with no fault of its own (or no backend at all)
//     keeps the toast, because there it is the only runout signal.
//
// Both are driven through the real subject, never by writing
// print_state_enum directly: the lifecycle is published by
// PrinterPrintState::publish_lifecycle_state(), which only runs from
// update_from_status() and set_print_start_state(). Poking the raw job-state
// subject leaves print_lifecycle stale, and every assertion here would then
// pass for the wrong reason.

using json = nlohmann::json;

// Friend shim reaching FilamentSensorManager's private state. Per-TU class (same
// idiom as BypassArmingTestAccess / RunoutScopeTestAccess) to avoid an ODR clash
// with the other suites' shims.

namespace {

/// Drive the published print_lifecycle subject the way production does.
///
/// @param wire_state print_stats.state as Moonraker spells it
/// @param phase      live pre-print phase; IDLE means none is running
///
/// A host-side pre-print block is (standby, phase != IDLE): the printer has not
/// been handed the job yet, so the wire still reads standby while the lifecycle
/// is already Preparing. That combination is exactly what the old
/// `PRINTING || PAUSED` comparison could not express.
void drive_lifecycle(PrinterState& ps, const char* wire_state,
                     PrintStartPhase phase = PrintStartPhase::IDLE) {
    ps.update_from_status(json{{"print_stats", {{"state", wire_state}}}});
    ps.print_state().set_print_start_state(phase, "", 0);
    // set_print_start_state defers, and its callback publishes the lifecycle.
    helix::ui::UpdateQueue::instance().drain_until_empty();
}

PrintState published_lifecycle(PrinterState& ps) {
    return ps.print_state().get_print_lifecycle();
}

/// UpgradeNudge asks UpdateChecker whether anything is worth nudging about
/// before it ever looks at print state, so the gate is unreachable until a
/// release is cached.
class UpgradeNudgeFixture : public LVGLTestFixture {
  public:
    PrinterState& printer_state = get_printer_state();

    UpgradeNudgeFixture() {
        PrinterStateTestAccess::reset(printer_state);
        printer_state.init_subjects(false);
        UpdateCheckerTestAccess::seed_available_update(UpdateChecker::instance());
        // Normal is the intensity at which the badge query is the visibility
        // gate alone: no dismissal check on top of it.
        Config::get_instance()->set<std::string>("/upgrade_nudge/intensity", "normal");
        UpgradeNudge::instance().reload();
    }

    ~UpgradeNudgeFixture() override {
        UpdateChecker::instance().clear_cache();
        Config::get_instance()->set<std::string>("/upgrade_nudge/intensity", "off");
        UpgradeNudge::instance().reload();
        helix::ui::UpdateQueue::instance().drain();
        PrinterStateTestAccess::reset(printer_state);
        printer_state.init_subjects(false);
    }

    /// The query the Settings icon's red dot goes by.
    bool visible() const {
        return UpgradeNudge::instance().should_show_settings_badge();
    }
};

} // namespace

TEST_CASE_METHOD(UpgradeNudgeFixture, "upgrade nudge hides while a job owns the machine",
                 "[updates][upgrade-nudge][job-holds-machine]") {
    REQUIRE(UpdateChecker::instance().has_update_available());
    REQUIRE(UpgradeNudge::instance().get_intensity() == UpgradeNudge::Intensity::Normal);

    drive_lifecycle(printer_state, "standby");
    CHECK(visible());
    drive_lifecycle(printer_state, "printing");
    CHECK_FALSE(visible());
    drive_lifecycle(printer_state, "paused");
    CHECK_FALSE(visible());
    drive_lifecycle(printer_state, "complete");
    REQUIRE(published_lifecycle(printer_state) == PrintState::Complete);
    CHECK(visible());
    drive_lifecycle(printer_state, "standby", PrintStartPhase::HOMING);
    REQUIRE(published_lifecycle(printer_state) == PrintState::Preparing);
    CHECK_FALSE(visible());
}
