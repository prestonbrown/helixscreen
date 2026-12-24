// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * Which shutdown dialog opens, and which scope its split buttons start on.
 *
 * A screen on the printer's own host gets one row of buttons that go through
 * Moonraker, or straight to local power when Moonraker is down or the host
 * does not run systemd (Moonraker's own power path needs it). A screen on a different
 * host gets the Both / Printer / Screen split buttons, starting on Screen: the
 * user is standing at the screen, and taking a printer down from another
 * machine is the choice that has to be made on purpose.
 *
 * A screen that cannot power its own host (Android) offers only the printer:
 * Shutdown and Reboot go to the printer's Moonraker, never Screen or Both.
 *
 * A screen whose service user has no polkit grant for logind power-off and
 * reboot gets a toast that says so, since restarting the service installs it.
 */

#include "ui_split_button.h"

#include "../../src/ui/panel_widgets/shutdown_widget.h"
#include "../test_fixtures.h"
#include "../test_helpers/printer_state_test_access.h"
#include "app_globals.h"
#include "async_lifetime_guard.h"
#include "core/static_subject_registry.h"
#include "core/update_queue.h"
#include "platform_info.h"
#include "printer_network_state.h"
#include "printer_state.h"
#include "system_power.h"

#include <functional>
#include <optional>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix;

TEST_CASE("Shutdown dialog plan: mode and default scope", "[shutdown][power][android]") {
    using M = ShutdownDialogMode;
    struct Row {
        const char* name;
        bool api_connected;
        bool live_remote;
        bool configured_same;
        bool systemd;
        bool screen_power;
        ShutdownDialogMode mode;
    };
    const Row rows[] = {
        {"remote", true, true, false, true, true, M::Dual},
        {"live verdict outranks a stale configured host", true, true, true, true, true, M::Dual},
        {"disconnected, configured host is remote", false, false, false, true, true, M::Dual},
        {"remote, no systemd here", true, true, false, false, true, M::Dual},
        {"remote, no systemd, disconnected", false, true, false, false, true, M::Dual},
        {"same host", true, false, false, true, true, M::SingleViaMoonraker},
        {"same host, no systemd", true, false, true, false, true, M::SingleViaLocalPower},
        {"same host, no systemd, disconnected", false, false, true, false, true,
         M::SingleViaLocalPower},
        {"disconnected, configured host is this one", false, true, true, true, true,
         M::SingleViaLocalPower},
        // A screen that cannot power itself offers only the printer, whatever the verdict.
        {"no screen power, remote", true, true, false, true, false, M::PrinterOnly},
        {"no screen power, same host", true, false, true, true, false, M::PrinterOnly},
        {"no screen power, disconnected", false, false, false, false, false, M::PrinterOnly},
        {"no screen power, firmware panel", true, true, false, false, false, M::PrinterOnly},
    };
    for (const Row& r : rows) {
        INFO(r.name);
        const auto plan = plan_shutdown_dialog(r.api_connected, r.live_remote, r.configured_same,
                                               r.systemd, r.screen_power);
        CHECK(plan.mode == r.mode);
        // A split dialog starts on Screen: taking a printer down is chosen on purpose.
        if (r.mode == M::Dual) {
            CHECK(plan.dual_default == ShutdownScope::Screen);
        }
    }
}

namespace {

/// True when @p obj and every ancestor are unhidden.
bool shown(lv_obj_t* obj) {
    for (; obj; obj = lv_obj_get_parent(obj)) {
        if (lv_obj_is_hidden(obj)) {
            return false;
        }
    }
    return true;
}

} // namespace

TEST_CASE_METHOD(XMLTestFixture, "Printer-only shutdown modal names the printer and has no scopes",
                 "[shutdown][power][android]") {
    REQUIRE(register_component("shutdown_modal"));
    ui_split_button_init();
    // ShutdownModal registers its subjects into the component scope once per
    // process; this fixture's scope is new, so drop the stale registration.
    StaticSubjectRegistry::instance().deinit_one("ShutdownModal");

    ShutdownModal modal;
    int shutdowns = 0;
    int reboots = 0;
    modal.set_printer_only_callbacks([&]() { ++shutdowns; }, [&]() { ++reboots; });
    REQUIRE(modal.show(test_screen()));
    process_lvgl(10);

    lv_obj_t* dlg = modal.dialog();
    CHECK(shown(lv_obj_find_by_name(dlg, "confirm_printer")));
    CHECK_FALSE(shown(lv_obj_find_by_name(dlg, "confirm_this_device")));

    modal.fire_printer_reboot();
    CHECK(reboots == 1);
    CHECK(shutdowns == 0);
    modal.hide();
    process_lvgl(10);

    // A same-host dialog afterwards names this device again.
    auto noop = []() {};
    modal.set_single_callbacks(noop, noop);
    REQUIRE(modal.show(test_screen()));
    process_lvgl(10);
    dlg = modal.dialog();
    CHECK(shown(lv_obj_find_by_name(dlg, "confirm_this_device")));
    CHECK_FALSE(shown(lv_obj_find_by_name(dlg, "confirm_printer")));
    modal.hide();
    process_lvgl(10);
}

TEST_CASE_METHOD(XMLTestFixture, "Dual-scope shutdown modal opens on the requested scope",
                 "[shutdown][power]") {
    REQUIRE(register_component("shutdown_modal"));
    ui_split_button_init();
    auto noop = []() {};

    // The XML parses with Screen selected, so only on_show() can pick another scope.
    for (const ShutdownScope scope :
         {ShutdownScope::Screen, ShutdownScope::Printer, ShutdownScope::Both}) {
        CAPTURE(static_cast<int>(scope));
        const auto want = static_cast<uint32_t>(scope);
        ShutdownModal modal;
        // A selection narrowed by the user does not survive the reopen.
        for (int open = 0; open < 2; ++open) {
            CAPTURE(open);
            modal.set_dual_callbacks(noop, noop, noop, noop, noop, noop, scope);
            REQUIRE(modal.show(test_screen()));
            process_lvgl(10);
            for (const char* name : {"split_restart", "split_shutdown"}) {
                CAPTURE(name);
                lv_obj_t* button = lv_obj_find_by_name(modal.dialog(), name);
                REQUIRE(button != nullptr);
                CHECK(ui_split_button_get_selected(button) == want);
                ui_split_button_set_selected(button, (want + 1) % 3);
            }
            modal.hide();
            process_lvgl(10);
        }
    }
}

TEST_CASE("logind authorization errors are recognised", "[shutdown][power]") {
    CHECK(is_authorization_error("org.freedesktop.DBus.Error.InteractiveAuthorizationRequired"));
    CHECK(is_authorization_error("org.freedesktop.DBus.Error.AccessDenied"));
    CHECK_FALSE(is_authorization_error("org.freedesktop.DBus.Error.NoReply"));
    CHECK_FALSE(is_authorization_error("org.freedesktop.login1.OperationInProgress"));
    CHECK_FALSE(is_authorization_error(""));
    CHECK_FALSE(is_authorization_error(nullptr));
}

TEST_CASE("Local power holds black only after the request dispatched", "[shutdown][power]") {
    std::vector<std::string> steps;
    auto power_returning = [&steps](PowerResult r) {
        return [&steps, r]() {
            steps.push_back("power");
            return r;
        };
    };
    auto stop_drawing = [&steps]() { steps.push_back("stop_drawing"); };
    auto clear = [&steps]() { steps.push_back("clear"); };

    SECTION("dispatched: power, then stop drawing, then clear") {
        CHECK(power_then_hold_black(power_returning(PowerResult::Dispatched), stop_drawing,
                                    clear) == PowerResult::Dispatched);
        CHECK(steps == std::vector<std::string>{"power", "stop_drawing", "clear"});
    }

    SECTION("failed or refused: the screen is left alone") {
        for (const PowerResult r : {PowerResult::Failed, PowerResult::NotAuthorized}) {
            steps.clear();
            CHECK(power_then_hold_black(power_returning(r), stop_drawing, clear) == r);
            CHECK(steps == std::vector<std::string>{"power"});
        }
    }
}

TEST_CASE("A failed local power retries through a connected Moonraker", "[shutdown][power]") {
    CHECK(host_power_follow_up(PowerResult::Dispatched, true) == HostPowerFollowUp::Done);
    CHECK(host_power_follow_up(PowerResult::Dispatched, false) == HostPowerFollowUp::Done);
    CHECK(host_power_follow_up(PowerResult::Failed, true) == HostPowerFollowUp::RetryViaMoonraker);
    CHECK(host_power_follow_up(PowerResult::NotAuthorized, true) ==
          HostPowerFollowUp::RetryViaMoonraker);
    CHECK(host_power_follow_up(PowerResult::Failed, false) == HostPowerFollowUp::Toast);
    CHECK(host_power_follow_up(PowerResult::NotAuthorized, false) == HostPowerFollowUp::Toast);
}

TEST_CASE("A power request runs at once only with its scope settled and nothing asking",
          "[shutdown][power][safety]") {
    using I = PowerIntent;
    using S = ShutdownScope;
    using T = PowerTarget;
    constexpr auto kJob = PowerJobState::Active;
    constexpr auto kIdle = PowerJobState::Idle;
    constexpr auto kUnknown = PowerJobState::Unknown;
    const ShutdownDialogPlan single{ShutdownDialogMode::SingleViaMoonraker, S::Screen};
    const ShutdownDialogPlan local{ShutdownDialogMode::SingleViaLocalPower, S::Screen};
    const ShutdownDialogPlan dual{ShutdownDialogMode::Dual, S::Screen};
    const ShutdownDialogPlan printer{ShutdownDialogMode::PrinterOnly, S::Printer};
    struct Row {
        const char* name;
        PowerIntent intent;
        bool confirm;
        ShutdownDialogPlan plan;
        PowerTarget target;
        PowerJobState job;
        bool run_now;
        bool warn;
        std::optional<ShutdownScope> scope = std::nullopt;
    };
    const Row rows[] = {
        // One host: confirmation alone decides.
        {"single, no confirm", I::Shutdown, false, single, T::Ask, kIdle, true, false},
        {"local, target ignored", I::Reboot, false, local, T::Printer, kIdle, true, false},
        {"single, confirm", I::Reboot, true, single, T::Printer, kIdle, false, false},
        // Printer only: a stored target naming the screen still asks.
        {"printer only", I::Reboot, false, printer, T::Printer, kIdle, true, false},
        {"printer only, ask", I::Reboot, false, printer, T::Ask, kIdle, true, false},
        {"printer only, screen", I::Shutdown, false, printer, T::Screen, kIdle, false, false},
        {"printer only, confirm", I::Reboot, true, printer, T::Printer, kIdle, false, false},
        // Two hosts.
        {"dual, printer", I::Reboot, false, dual, T::Printer, kIdle, true, false, S::Printer},
        {"dual, screen", I::Shutdown, false, dual, T::Screen, kIdle, true, false, S::Screen},
        {"dual, ask", I::Shutdown, false, dual, T::Ask, kIdle, false, false, S::Screen},
        {"dual, confirm", I::Shutdown, true, dual, T::Printer, kIdle, false, false, S::Printer},
        // The Home power button names no action.
        {"dual, home button", I::Choose, false, dual, T::Printer, kIdle, false, false, S::Printer},
        {"single, home button", I::Choose, false, single, T::Ask, kIdle, false, false},
        // A running job always asks.
        {"single, job", I::Shutdown, false, single, T::Ask, kJob, false, false},
        {"dual, job", I::Reboot, false, dual, T::Printer, kJob, false, false},
        // An unknown job state asks, with the warning, instead of acting or refusing.
        {"local, unknown", I::Reboot, false, local, T::Ask, kUnknown, false, true},
        {"dual, unknown", I::Shutdown, false, dual, T::Printer, kUnknown, false, true, S::Printer},
        {"home button, unknown", I::Choose, true, single, T::Ask, kUnknown, false, true},
    };
    for (const Row& r : rows) {
        INFO(r.name);
        const auto d = decide_power_request(r.intent, r.confirm, r.plan, r.target, r.job);
        CHECK(d.run_now == r.run_now);
        CHECK(d.warn_status_unknown == r.warn);
        if (r.scope) {
            CHECK(d.scope == *r.scope);
        }
    }

    CHECK(classify_power_job(/*known=*/true, /*active=*/false) == kIdle);
    CHECK(classify_power_job(/*known=*/true, /*active=*/true) == kJob);
    CHECK(classify_power_job(/*known=*/false, /*active=*/false) == kUnknown);
    CHECK(classify_power_job(/*known=*/false, /*active=*/true) == kUnknown);
}

namespace {

/// The global PrinterState as a fresh start leaves it: nothing from Moonraker yet.
class FreshPrinterStateFixture : public XMLTestFixture {
  public:
    FreshPrinterStateFixture() {
        PrinterStateTestAccess::reset(get_printer_state());
        get_printer_state().init_subjects(false);
        set_platform_override(0);
    }
    ~FreshPrinterStateFixture() override {
        set_platform_override(-1);
        PrinterStateTestAccess::reset(get_printer_state());
    }

    static void connect_ready() {
        get_printer_state().set_printer_connection_state(
            static_cast<int>(ConnectionState::CONNECTED), nullptr);
        helix::ui::UpdateQueue::instance().drain();
        get_printer_state().set_klippy_state_sync(KlippyState::READY);
    }
    static void apply_print_stats(const char* state) {
        get_printer_state().update_from_status({{"print_stats", {{"state", state}}}});
    }
};

} // namespace

TEST_CASE_METHOD(FreshPrinterStateFixture,
                 "The job state is known only once Klipper is ready and print_stats arrived",
                 "[shutdown][power][safety]") {
    CHECK_FALSE(power_job_state_known());

    connect_ready();
    REQUIRE(lv_subject_get_int(
                get_printer_state().network_state().get_printer_connection_state_subject()) ==
            static_cast<int>(ConnectionState::CONNECTED));
    // Connected and ready, but the job subjects still hold their STANDBY defaults.
    CHECK_FALSE(power_job_state_known());

    apply_print_stats("printing");
    CHECK(power_job_state_known());
    CHECK(power_job_active());

    get_printer_state().set_klippy_state_sync(KlippyState::SHUTDOWN);
    CHECK_FALSE(power_job_state_known());
}

TEST_CASE_METHOD(FreshPrinterStateFixture,
                 "The power dialog warns while the printer's status is not known",
                 "[shutdown][power][safety]") {
    // Registering the component makes a fresh scope; the modal's subjects
    // must register into it, not into the scope an earlier test left behind.
    StaticSubjectRegistry::instance().deinit_one("ShutdownModal");
    REQUIRE(register_component("shutdown_modal"));
    ui_split_button_init();
    const auto note_visible = [](ShutdownModal& modal) {
        lv_obj_t* note = lv_obj_find_by_name(modal.dialog(), "status_unknown_note");
        REQUIRE(note != nullptr);
        return !lv_obj_is_hidden(note);
    };

    // PowerIntent::Choose never acts without a button press, so nothing here
    // powers down the machine running the tests.
    SECTION("before Moonraker reports, the warning shows") {
        ShutdownModal modal;
        helix::AsyncLifetimeGuard lifetime;
        helix::show_shutdown_dialog(&api(), modal, lifetime, test_screen());
        REQUIRE(modal.is_visible());
        CHECK(note_visible(modal));
    }

    SECTION("once the job state is known, it does not") {
        connect_ready();
        apply_print_stats("standby");
        ShutdownModal modal;
        helix::AsyncLifetimeGuard lifetime;
        helix::show_shutdown_dialog(&api(), modal, lifetime, test_screen());
        REQUIRE(modal.is_visible());
        CHECK_FALSE(note_visible(modal));
    }
}

// Runs the local action only on the printer's own host: powering this device down for a
// remote printer would kill the screen and leave the printer up.
TEST_CASE_METHOD(HelixTestFixture, "A failed machine action runs the local one only where allowed",
                 "[shutdown][power]") {
    using helix::PowerResult;
    struct Row {
        const char* name;
        bool is_reboot;
        bool allow_local;
        bool has_local;
        PowerResult local_result;
        int calls;
        PowerResult handled;
    };
    const Row rows[] = {
        {"same host, reboot", true, true, true, PowerResult::Dispatched, 1,
         PowerResult::Dispatched},
        {"same host, shutdown", false, true, true, PowerResult::Dispatched, 1,
         PowerResult::Dispatched},
        {"the local action fails", true, true, true, PowerResult::Failed, 1, PowerResult::Failed},
        {"refused by polkit", false, true, true, PowerResult::NotAuthorized, 1,
         PowerResult::NotAuthorized},
        {"remote printer", true, false, true, PowerResult::Dispatched, 0, PowerResult::Failed},
        {"no local action", true, true, false, PowerResult::Dispatched, 0, PowerResult::Failed},
    };
    for (const Row& r : rows) {
        INFO(r.name);
        int calls = 0;
        std::function<PowerResult()> local;
        if (r.has_local) {
            local = [&]() {
                ++calls;
                return r.local_result;
            };
        }
        CHECK(helix::handle_machine_power_failure("sudo: not found", r.is_reboot, r.allow_local,
                                                  local) == r.handled);
        CHECK(calls == r.calls);
    }
}
