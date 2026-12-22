// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
//
// A CFS script Klipper refuses reaches the user once. Klipper reports the
// refusal twice, as a `!!` console line and as the script's RPC error, and the
// backend's ERROR state raises a third candidate through AmsErrorBridge. These
// drive the router, the bridge and the presenter as production wires them.

#include "ui_notification.h"
#include "ui_panel_ams.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/gcode_error_router_test_access.h"
#include "../test_helpers/recovery_modal_presenter_test_access.h"
#include "../ui_test_utils.h"
#include "ams_backend_cfs.h"
#include "ams_error_bridge.h"
#include "ams_state.h"
#include "app_globals.h"
#include "core/update_queue.h"
#include "fault_surface_correlation.h"
#include "gcode_error_router.h"
#include "moonraker_error.h"
#include "printer_state.h"
#include "recovery_modal_presenter.h"
#include "rpc_error_correlation.h"
#include "rpc_error_policy.h"
#include "system/telemetry_manager.h"
#include "test_helpers/backend_harness.h"
#include "test_helpers/cfs_box_fixtures.h"
#include "test_helpers/cfs_test_access.h"
#include "test_helpers/telemetry_test_fixture.h"

#include <algorithm>
#include <fstream>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using json = nlohmann::json;
using namespace helix;
using namespace helix::printer;

namespace {

json load_fixture(const char* name) {
    const std::string src = __FILE__;
    const std::string path = src.substr(0, src.rfind("tests/unit/")) + "tests/fixtures/" + name;
    std::ifstream f(path);
    INFO("fixture missing: " << path);
    REQUIRE(f.is_open());
    json j;
    f >> j;
    return j;
}

/// Homed, so a stock script goes out without a G28 ahead of it.
class HomedCfs : public AmsBackendCfs {
  public:
    using AmsBackendCfs::AmsBackendCfs;
    [[nodiscard]] bool toolhead_homed() const override {
        return true;
    }
};

/// K2 stock firmware's refusal of a retract, as the `!!` line and the RPC
/// error both carry it.
constexpr const char* kKey849 =
    R"({"code":"key849","msg":"retrude error, failed to exit connections","values":[1,"A"]})";

struct RefusalSurfaceFixture : public LVGLUITestFixture {
    RefusalSurfaceFixture() {
        fault_surface_correlation::clear_for_test();
        rpc_error_correlation::clear_for_test();
        // execute_gcode refuses every script until Klipper reports ready.
        get_printer_state().set_klippy_state_sync(KlippyState::READY);
        CfsTestAccess::answer_unit_registration(*backend, json::object());
        AmsState::instance().init_subjects(true);
        AmsState::instance().set_action(AmsAction::IDLE);
        helix::ui::set_test_notification_event_hook(
            [this](const helix::ui::NotificationEvent& e) { notified.push_back(e); });
    }

    ~RefusalSurfaceFixture() override {
        helix::ui::set_test_notification_event_hook(nullptr);
        helix::ui::UpdateQueue::instance().drain();
        fault_surface_correlation::clear_for_test();
        rpc_error_correlation::clear_for_test();
    }

    void feed(const json& params) {
        json notification;
        notification["params"] = json::array({params, 0.0});
        backend->fire_status(notification);
        AmsState::instance().sync_from_backend();
        settle(0);
    }

    void settle(int ms) {
        helix::ui::UpdateQueue::instance().drain();
        process_lvgl(ms);
        helix::ui::UpdateQueue::instance().drain();
    }

    /// Klipper's answer to the app's script, as the request tracker delivers
    /// it: the ownership record the caller's promise earns, then the callback.
    void script_refused(const std::string& klipper_message, bool then_settle = true) {
        auto& calls = backend->wire().fake_client().rpc_calls;
        const auto it = std::find_if(calls.rbegin(), calls.rend(), [](const auto& c) {
            return c.method == "printer.gcode.script";
        });
        REQUIRE(it != calls.rend());
        REQUIRE(it->error_cb);
        REQUIRE(it->intent.has_value());
        const MoonrakerError err =
            MoonrakerError::json_rpc_error("printer.gcode.script", klipper_message);
        if (rpc_error_policy::decide(*it->intent, rpc_error_policy::RequestFacts{true, false})
                .record_for_dedup) {
            rpc_error_correlation::record_caller_handled(err.message);
        }
        it->error_cb(err);
        if (then_settle) {
            settle(0);
        }
    }

    void console(const std::string& line) {
        GcodeErrorRouterTestAccess::process_line(router, line);
        settle(0);
    }

    /// Every notification raised, plus the recovery dialog when it is up.
    [[nodiscard]] size_t surfaces() const {
        return notified.size() + (presenter.is_visible() ? 1 : 0);
    }

    [[nodiscard]] std::string shown_text() const {
        if (presenter.is_visible()) {
            return RecoveryModalPresenterTestAccess::shown_detail(presenter);
        }
        return notified.empty() ? std::string() : notified.front().message;
    }

    test::RegisteredWired<HomedCfs> backend;
    helix::ui::RecoveryModalPresenter presenter{nullptr};
    AmsErrorBridge bridge{presenter};
    GcodeErrorRouter router{nullptr, nullptr, presenter};
    std::vector<helix::ui::NotificationEvent> notified;
};

struct RefusalTelemetryFixture : public RefusalSurfaceFixture, public TelemetryTestFixture {};

} // namespace

TEST_CASE_METHOD(RefusalTelemetryFixture,
                 "A stock CFS refusal is recorded as failed and leaves nothing to reset",
                 "[ams][cfs][operation][telemetry][reset]") {
    auto& tm = TelemetryManager::instance();
    tm.set_enabled(true);
    auto guards = tm.init_filament_op_observer();
    feed(test::make_cfs_status_json());
    feed(json{{"filament_switch_sensor filament_sensor", {{"filament_detected", true}}},
              {"box", {{"filament", 1}}}});

    REQUIRE(backend->unload_filament(0).success());
    AmsState::instance().sync_from_backend();
    console(std::string("!! ") + kKey849);
    script_refused(kKey849);
    settle(0);
    helix::ui::UpdateQueue::instance().drain_until_empty();

    // The firmware's coded dialog is the report, and BOX_ERROR_CLEAR is what
    // clears the box: the app holds no ERROR of its own for Reset to clear.
    CHECK(backend->get_system_info().action == AmsAction::IDLE);
    CHECK(lv_subject_get_int(AmsState::instance().get_ams_action_subject()) ==
          static_cast<int>(AmsAction::IDLE));
    tm.flush_filament_ops();
    std::vector<json> ops;
    for (const auto& e : tm.get_queue_snapshot()) {
        if (e.value("event", "") == "filament_op") {
            ops.push_back(e);
        }
    }
    REQUIRE(ops.size() == 1);
    CHECK(ops[0]["op"] == "unload");
    CHECK(ops[0]["outcome"] == "failed");
}

TEST_CASE_METHOD(RefusalSurfaceFixture,
                 "A stock CFS refusal shows the firmware's coded dialog and nothing else",
                 "[ams][cfs][operation][surface]") {
    feed(test::make_cfs_status_json());
    feed(json{{"filament_switch_sensor filament_sensor", {{"filament_detected", true}}},
              {"box", {{"filament", 1}}}});
    bridge.start();
    // The panel the sidebar sits on, with its own loading-error dialog.
    ensure_ams_widgets_registered();
    AmsPanel panel(get_printer_state(), nullptr);
    panel.init_subjects();
    auto* panel_obj = static_cast<lv_obj_t*>(lv_xml_create(test_screen(), "ams_panel", nullptr));
    REQUIRE(panel_obj != nullptr);
    panel.setup(panel_obj, test_screen());
    panel.on_activate();
    settle(0);

    REQUIRE(backend->unload_filament(0).success());
    settle(0);
    // Klipper broadcasts the `!!` copy ahead of the script's answer.
    console(std::string("!! ") + kKey849);
    // Counted after every queue pass, as the screen would draw them.
    size_t most = 0;
    script_refused(kKey849, /*then_settle=*/false);
    for (int i = 0; i < 10; ++i) {
        helix::ui::UpdateQueue::instance().drain();
        process_lvgl(20);
        most = std::max(most, surfaces() + (panel.is_error_modal_visible() ? 1 : 0));
    }

    INFO("first surface: " << shown_text());
    CHECK(most == 1);
    CHECK(shown_text().find("unit 1 slot A") != std::string::npos);

    panel.on_deactivate(DeactivateReason::NavigateAway);
    panel.clear_panel_reference();
    lv_obj_delete(panel_obj);
    settle(0);
}

TEST_CASE_METHOD(RefusalSurfaceFixture, "A box.py refusal shows one dialog with the module's words",
                 "[ams][cfs][operation][surface]") {
    const json stall = load_fixture("cfs_k2plus_unload_hub_stall.json");
    feed(json{{"box", load_fixture("cfs_fork_four_box_L8MMBCCK.json")}});
    feed(json{{"box", {{"loaded_slot", 1}, {"filament_detected", true}}},
              {"filament_switch_sensor filament_sensor", {{"filament_detected", true}}}});
    bridge.start();
    settle(0);

    REQUIRE(backend->unload_filament(1).success());
    settle(0);
    feed(stall["running"]);
    console(stall["console"][2].get<std::string>());
    script_refused(stall["gcode_error"].get<std::string>());
    feed(stall["failed"]);
    settle(400);

    REQUIRE(backend->get_system_info().action == AmsAction::ERROR);
    INFO("first surface: " << shown_text());
    CHECK(surfaces() == 1);
    CHECK(presenter.is_visible());
    CHECK(shown_text().find("Hub motor stalled") != std::string::npos);
}
