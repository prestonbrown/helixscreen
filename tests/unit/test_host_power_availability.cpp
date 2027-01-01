// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_host_power_availability.cpp
 * @brief A screen that cannot power its own host offers only the printer.
 *
 * platform_screen_power_supported() is false on Android, an app with no
 * logind, systemctl or busybox to call. Such a screen still shuts down and
 * reboots the printer, through Moonraker RPCs any client can send, and never
 * reaches SystemPower: not from its dialog, and not after a failed RPC.
 */

#include "ui_split_button.h"
#include "ui_update_queue.h"

#include "../../src/ui/panel_widgets/shutdown_widget.h"
#include "../lvgl_ui_test_fixture.h"
#include "../test_fixtures.h"
#include "../test_helpers/scoped_runtime_config.h"
#include "../ui_test_utils.h"
#include "async_lifetime_guard.h"
#include "config.h"
#include "lvgl/lvgl.h"
#include "moonraker_api_mock.h"
#include "moonraker_error.h"
#include "panel_widget_registry.h"
#include "platform_info.h"
#include "static_subject_registry.h"

#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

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

TEST_CASE("Screen power predicate follows the platform override", "[android][platform][power]") {
    SECTION("desktop powers its own host") {
        PlatformOverrideGuard desktop(0);
        CHECK(platform_screen_power_supported());
    }
    SECTION("Android does not") {
        PlatformOverrideGuard android(1);
        CHECK_FALSE(platform_screen_power_supported());
    }
}

TEST_CASE("Shutdown widget is offered on every platform", "[android][panel_widget][power]") {
    const auto* def = find_widget_def("shutdown");
    REQUIRE(def != nullptr);
    CHECK(def->hardware_gate_subject == nullptr);
}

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
    CHECK(lv_obj_has_flag(dual, LV_OBJ_FLAG_HIDDEN));
    CHECK_FALSE(lv_obj_has_flag(printer_text, LV_OBJ_FLAG_HIDDEN));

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
    helix::ui::UpdateQueue::instance().drain();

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
    helix::ui::UpdateQueue::instance().drain();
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
