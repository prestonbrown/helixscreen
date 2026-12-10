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
#include "async_lifetime_guard.h"
#include "static_subject_registry.h"
#include "system_power.h"

#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix;

TEST_CASE("Shutdown dialog plan: remote screen defaults to Screen", "[shutdown][power]") {
    SECTION("connected, live verdict remote") {
        const auto plan = plan_shutdown_dialog(/*api_connected=*/true,
                                               /*live_moonraker_remote=*/true,
                                               /*configured_host_same=*/false,
                                               /*this_host_runs_systemd=*/true,
                                               /*screen_power_supported=*/true);
        CHECK(plan.mode == ShutdownDialogMode::Dual);
        CHECK(plan.dual_default == ShutdownScope::Screen);
    }

    SECTION("connected: the live verdict outranks a stale configured host") {
        const auto plan = plan_shutdown_dialog(/*api_connected=*/true,
                                               /*live_moonraker_remote=*/true,
                                               /*configured_host_same=*/true,
                                               /*this_host_runs_systemd=*/true,
                                               /*screen_power_supported=*/true);
        CHECK(plan.mode == ShutdownDialogMode::Dual);
        CHECK(plan.dual_default == ShutdownScope::Screen);
    }

    SECTION("disconnected: the configured host decides") {
        const auto plan = plan_shutdown_dialog(/*api_connected=*/false,
                                               /*live_moonraker_remote=*/false,
                                               /*configured_host_same=*/false,
                                               /*this_host_runs_systemd=*/true,
                                               /*screen_power_supported=*/true);
        CHECK(plan.mode == ShutdownDialogMode::Dual);
        CHECK(plan.dual_default == ShutdownScope::Screen);
    }
}

TEST_CASE("Shutdown dialog plan: a remote printer splits whatever this host runs",
          "[shutdown][power]") {
    for (const bool connected : {true, false}) {
        const auto plan = plan_shutdown_dialog(connected,
                                               /*live_moonraker_remote=*/true,
                                               /*configured_host_same=*/false,
                                               /*this_host_runs_systemd=*/false,
                                               /*screen_power_supported=*/true);
        CHECK(plan.mode == ShutdownDialogMode::Dual);
        CHECK(plan.dual_default == ShutdownScope::Screen);
    }
}

TEST_CASE("Shutdown dialog plan: same host stays single-scope", "[shutdown][power]") {
    SECTION("connected goes through Moonraker") {
        const auto plan = plan_shutdown_dialog(/*api_connected=*/true,
                                               /*live_moonraker_remote=*/false,
                                               /*configured_host_same=*/false,
                                               /*this_host_runs_systemd=*/true,
                                               /*screen_power_supported=*/true);
        CHECK(plan.mode == ShutdownDialogMode::SingleViaMoonraker);
    }

    SECTION("connected on a non-systemd host goes straight to local power") {
        const auto plan = plan_shutdown_dialog(/*api_connected=*/true,
                                               /*live_moonraker_remote=*/false,
                                               /*configured_host_same=*/true,
                                               /*this_host_runs_systemd=*/false,
                                               /*screen_power_supported=*/true);
        CHECK(plan.mode == ShutdownDialogMode::SingleViaLocalPower);
    }

    SECTION("disconnected on a non-systemd host uses local power too") {
        const auto plan = plan_shutdown_dialog(/*api_connected=*/false,
                                               /*live_moonraker_remote=*/false,
                                               /*configured_host_same=*/true,
                                               /*this_host_runs_systemd=*/false,
                                               /*screen_power_supported=*/true);
        CHECK(plan.mode == ShutdownDialogMode::SingleViaLocalPower);
    }

    SECTION("disconnected falls back to local power") {
        const auto plan = plan_shutdown_dialog(/*api_connected=*/false,
                                               /*live_moonraker_remote=*/true,
                                               /*configured_host_same=*/true,
                                               /*this_host_runs_systemd=*/true,
                                               /*screen_power_supported=*/true);
        CHECK(plan.mode == ShutdownDialogMode::SingleViaLocalPower);
    }
}

TEST_CASE("Shutdown dialog plan: a screen that cannot power itself offers only the printer",
          "[shutdown][power][android]") {
    // Whatever the host verdict says, including a same-host verdict that would
    // otherwise send the request to SystemPower on this device.
    for (const bool connected : {true, false}) {
        for (const bool live_remote : {true, false}) {
            for (const bool configured_same : {true, false}) {
                for (const bool systemd : {true, false}) {
                    CAPTURE(connected, live_remote, configured_same, systemd);
                    const auto plan =
                        plan_shutdown_dialog(connected, live_remote, configured_same, systemd,
                                             /*screen_power_supported=*/false);
                    CHECK(plan.mode == ShutdownDialogMode::PrinterOnly);
                }
            }
        }
    }
}

TEST_CASE("Shutdown dialog plan: a panel that cannot power itself acts on the printer only",
          "[shutdown][power]") {
    // A firmware panel on WiFi: the printer is another machine, and this one
    // has no init system to ask.
    const auto plan = plan_shutdown_dialog(/*api_connected=*/true,
                                           /*live_moonraker_remote=*/true,
                                           /*configured_host_same=*/false,
                                           /*this_host_runs_systemd=*/false,
                                           /*screen_power_supported=*/false);
    CHECK(plan.mode == ShutdownDialogMode::PrinterOnly);
}

namespace {

/// True when @p obj and every ancestor are unhidden.
bool shown(lv_obj_t* obj) {
    for (; obj; obj = lv_obj_get_parent(obj)) {
        if (lv_obj_has_flag(obj, LV_OBJ_FLAG_HIDDEN)) {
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
    CHECK(shown(lv_obj_find_by_name(dlg, "single_buttons")));
    CHECK_FALSE(shown(lv_obj_find_by_name(dlg, "dual_buttons")));

    modal.fire_printer_reboot();
    CHECK(reboots == 1);
    CHECK(shutdowns == 0);
    modal.hide();
    process_lvgl(10);

    SECTION("a same-host dialog afterwards names this device again") {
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
}

TEST_CASE_METHOD(XMLTestFixture, "Dual-scope shutdown modal opens on the requested scope",
                 "[shutdown][power]") {
    REQUIRE(register_component("shutdown_modal"));
    ui_split_button_init();

    ShutdownModal modal;
    auto noop = []() {};
    modal.set_dual_callbacks(noop, noop, noop, noop, noop, noop, ShutdownScope::Screen);
    REQUIRE(modal.show(test_screen()));
    process_lvgl(10);

    lv_obj_t* restart = lv_obj_find_by_name(modal.dialog(), "split_restart");
    lv_obj_t* shutdown = lv_obj_find_by_name(modal.dialog(), "split_shutdown");
    REQUIRE(restart != nullptr);
    REQUIRE(shutdown != nullptr);
    CHECK(ui_split_button_get_selected(restart) == static_cast<uint32_t>(ShutdownScope::Screen));
    CHECK(ui_split_button_get_selected(shutdown) == static_cast<uint32_t>(ShutdownScope::Screen));

    SECTION("a narrowed selection does not survive a reopen") {
        ui_split_button_set_selected(restart, static_cast<uint32_t>(ShutdownScope::Printer));
        ui_split_button_set_selected(shutdown, static_cast<uint32_t>(ShutdownScope::Both));
        modal.hide();
        process_lvgl(10);

        modal.set_dual_callbacks(noop, noop, noop, noop, noop, noop, ShutdownScope::Screen);
        REQUIRE(modal.show(test_screen()));
        process_lvgl(10);
        restart = lv_obj_find_by_name(modal.dialog(), "split_restart");
        shutdown = lv_obj_find_by_name(modal.dialog(), "split_shutdown");
        REQUIRE(restart != nullptr);
        REQUIRE(shutdown != nullptr);
        CHECK(ui_split_button_get_selected(restart) ==
              static_cast<uint32_t>(ShutdownScope::Screen));
        CHECK(ui_split_button_get_selected(shutdown) ==
              static_cast<uint32_t>(ShutdownScope::Screen));
    }

    modal.hide();
    process_lvgl(10);
}

TEST_CASE_METHOD(XMLTestFixture, "Dual-scope shutdown modal applies a non-XML default scope",
                 "[shutdown][power]") {
    // The XML parses with Screen selected, so only on_show() can put the
    // buttons on any other scope.
    REQUIRE(register_component("shutdown_modal"));
    ui_split_button_init();

    for (const ShutdownScope scope : {ShutdownScope::Printer, ShutdownScope::Both}) {
        ShutdownModal modal;
        auto noop = []() {};
        modal.set_dual_callbacks(noop, noop, noop, noop, noop, noop, scope);
        REQUIRE(modal.show(test_screen()));
        process_lvgl(10);

        lv_obj_t* restart = lv_obj_find_by_name(modal.dialog(), "split_restart");
        lv_obj_t* shutdown = lv_obj_find_by_name(modal.dialog(), "split_shutdown");
        REQUIRE(restart != nullptr);
        REQUIRE(shutdown != nullptr);
        CHECK(ui_split_button_get_selected(restart) == static_cast<uint32_t>(scope));
        CHECK(ui_split_button_get_selected(shutdown) == static_cast<uint32_t>(scope));

        modal.hide();
        process_lvgl(10);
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

TEST_CASE("Screen power failure toast names a missing permission", "[shutdown][power]") {
    CHECK(screen_power_failure_message(PowerResult::Dispatched, false) == nullptr);
    CHECK(screen_power_failure_message(PowerResult::Dispatched, true) == nullptr);

    const std::string denied = screen_power_failure_message(PowerResult::NotAuthorized, false);
    CHECK(denied.find("not permitted") != std::string::npos);
    CHECK(denied.find("Restart HelixScreen") != std::string::npos);
    CHECK(std::string(screen_power_failure_message(PowerResult::NotAuthorized, true)) == denied);

    CHECK(std::string(screen_power_failure_message(PowerResult::Failed, false)) ==
          "Screen shutdown failed");
    CHECK(std::string(screen_power_failure_message(PowerResult::Failed, true)) ==
          "Screen reboot failed");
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
