// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_modal.h"

#include "../lvgl_test_fixture.h"
#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/modal_answer.h"
#include "../test_helpers/scoped_shared_resource.h"
#include "../test_helpers/tool_switcher_rig.h"
#include "ams_backend_mock.h"
#include "ams_state.h"
#include "app_globals.h"
#include "cleanup_hold.h"
#include "cold_pull_runner.h"
#include "core/update_queue.h"
#include "moonraker_api.h"
#include "moonraker_client_mock.h"
#include "post_op_cooldown_manager.h"
#include "printer_state.h"
#include "printer_temperature_state.h"
#include "target_tool.h"
#include "temperature_controller.h"
#include "test_helpers/mock_client_subclass.h"

#include <memory>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using helix::ColdPullMaterial;
using helix::ColdPullStage;
using helix::ui::ColdPullRefusal;
using helix::ui::ColdPullRunner;

namespace {

/// Holds the extrusions the flow sends, keeping their callbacks for the test to answer.
class HeldExtrusionAPI : public MoonrakerAPI {
  public:
    using MoonrakerAPI::MoonrakerAPI;

    void execute_gcode(const std::string& gcode, SuccessCallback on_success, ErrorCallback on_error,
                       uint32_t timeout_ms = 0, bool silent = false,
                       SuccessCallback on_queued = nullptr, bool caller_surfaces_errors = true,
                       bool bypass_busy_gate = false) override {
        if (gcode.find("G1 E") != std::string::npos) {
            queued.push_back(on_queued);
            held_queued = std::move(on_queued);
            held_surfaces_errors = caller_surfaces_errors;
            ++held;
            return;
        }
        MoonrakerAPI::execute_gcode(gcode, std::move(on_success), std::move(on_error), timeout_ms,
                                    silent, std::move(on_queued), caller_surfaces_errors,
                                    bypass_busy_gate);
    }

    int held = 0;
    std::vector<SuccessCallback> queued; ///< Every held extrusion's, oldest first
    SuccessCallback held_queued;
    bool held_surfaces_errors = true;
};

/// A printer whose objects query fails, or is held unanswered.
class QueryGateClient : public helix::testing::MockClientSubclass {
  public:
    using MockClientSubclass::MockClientSubclass;
    using MoonrakerClientMock::send_jsonrpc;

    helix::RequestId send_jsonrpc(
        const std::string& method, const json& params,
        helix::SharedCallback<void(const json&)> success_cb,
        helix::SharedCallback<void(const MoonrakerError&)> error_cb, uint32_t timeout_ms = 0,
        bool silent = false,
        std::optional<helix::rpc_error_policy::CallerIntent> intent = std::nullopt) override {
        if (method == "printer.objects.query" && (fail_query || hold_query)) {
            ++queries;
            if (fail_query && error_cb) {
                error_cb(MoonrakerError::connection_lost(method));
            }
            return 1;
        }
        return MoonrakerClientMock::send_jsonrpc(method, params, std::move(success_cb),
                                                 std::move(error_cb), timeout_ms, silent, intent);
    }

    bool fail_query = false;
    bool hold_query = false;
    int queries = 0;
};

class RunnerFixture : public LVGLTestFixture {
  public:
    RunnerFixture() : client(MoonrakerClientMock::PrinterType::VORON_24) {
        state.init_subjects(false);
        state.temperature_state().init_extruders({"extruder"});
        state.set_klippy_state_sync(helix::KlippyState::READY);
        state.set_printer_connection_state(2, "Connected");
        client.connect("ws://mock/websocket", []() {}, []() {});
        api = std::make_unique<HeldExtrusionAPI>(client, state);
        previous_api_ = get_moonraker_api();
        previous_client_ = get_moonraker_client();
        set_moonraker_api(api.get());
        set_moonraker_client(&client);
        controller =
            std::make_unique<helix_test::ScopedSharedResource<helix::TemperatureController>>(
                std::make_shared<helix::TemperatureController>(state, api.get()));
        helix::AmsState::instance().init_subjects(true);
        helix::AmsState::instance().clear_backends();
        PostOpCooldownManager::instance().init();
        drain();
        runner = std::make_unique<ColdPullRunner>(state);
        client.clear_gcode_script_history();
    }

    ~RunnerFixture() override {
        runner.reset();
        controller.reset();
        PostOpCooldownManager::instance().cancel();
        helix::AmsState::instance().clear_backends();
        set_moonraker_api(previous_api_);
        set_moonraker_client(previous_client_);
        drain();
        client.disconnect();
        api.reset();
    }

    static void drain() {
        helix::ui::UpdateQueue::instance().drain_until_empty();
    }

    void feed(const char* heater, double actual_c, double target_c) {
        state.update_from_status({{heater, {{"temperature", actual_c}, {"target", target_c}}}});
        drain();
    }

    void connection(int value) {
        state.set_printer_connection_state(value, "");
        drain();
    }

    /// Start a PLA pull on the active head and take it to Heating at 230 °C.
    void begin_heating(const char* heater = "extruder") {
        REQUIRE(runner->start(ColdPullMaterial::Pla, {230, 90}, false) == ColdPullRefusal::Ok);
        runner->toolhead_ready();
        drain();
        feed(heater, 25, 230);
        REQUIRE(runner->flow()->stage() == ColdPullStage::Heating);
    }

    [[nodiscard]] bool sent(const std::string& needle) const {
        for (const auto& script : client.gcode_script_history()) {
            if (script.find(needle) != std::string::npos) {
                return true;
            }
        }
        return false;
    }

    helix::testing::ShutdownFirst<QueryGateClient> client;
    helix::PrinterState state;
    std::unique_ptr<HeldExtrusionAPI> api;
    std::unique_ptr<helix_test::ScopedSharedResource<helix::TemperatureController>> controller;
    std::unique_ptr<ColdPullRunner> runner;

  private:
    helix::IMoonrakerAPI* previous_api_ = nullptr;
    helix::IMoonrakerClient* previous_client_ = nullptr;
};

/// A toolchanger with two heads, T0 on the carriage.
class TwoHeadFixture : public RunnerFixture {
  public:
    TwoHeadFixture() {
        state.temperature_state().init_extruders({"extruder", "extruder1"});
        mount(0);
    }
    ~TwoHeadFixture() override {
        runner.reset();
        helix::ui::TargetTool::instance().deinit_subjects();
    }

    /// The changer reports @p status with @p tool on the carriage; -1 parks, with
    /// Klipper still naming the last extruder.
    void mount(int tool, const char* status = "ready") {
        if (tool >= 0) {
            state.update_from_status(
                {{"toolhead", {{"extruder", tool == 0 ? "extruder" : "extruder1"}}}});
        }
        rig.backend->feed_status(status, tool);
        helix::ToolState::instance().update_from_status({{"toolchanger", {{"tool_number", tool}}}});
        drain();
    }

    helix::ToolChangerRig rig{2};
};

} // namespace

TEST_CASE_METHOD(TwoHeadFixture, "cold pull: an unmounted head never heats",
                 "[cold_pull][multi_extruder]") {
    mount(-1);
    CHECK(runner->start(ColdPullMaterial::Pla, {230, 90}, false) == ColdPullRefusal::NoTool);

    mount(0);
    REQUIRE(runner->start(ColdPullMaterial::Pla, {230, 90}, false) == ColdPullRefusal::Ok);
    mount(1);
    runner->toolhead_ready();
    drain();
    CHECK_FALSE(sent("SET_HEATER_TEMPERATURE"));
}

TEST_CASE_METHOD(TwoHeadFixture,
                 "cold pull: an empty lane system over fixed heads pulls on Klipper's extruder",
                 "[cold_pull][multi_extruder]") {
    rig.backend->heads_dock = false;
    mount(1);
    helix::ToolTopology topo; // no lane loaded, so no active tool
    topo.tool_count = 2;
    topo.tool_to_slot = {0, 1};
    topo.tool_extruder = {"extruder", "extruder1"};
    topo.tools_are_lanes = true;
    helix::ToolState::instance().set_ams_topology(topo);
    drain();
    CHECK_FALSE(ColdPullRunner::offers_nozzle_choice()); // T<n> would load a lane
    CHECK(runner->start(ColdPullMaterial::Pla, {230, 90}, false) == ColdPullRefusal::Ok);
    helix::ToolState::instance().clear_ams_topology();
}

TEST_CASE_METHOD(TwoHeadFixture, "cold pull: a docked nozzle heats only after a finished change",
                 "[cold_pull][multi_extruder]") {
    helix::ui::TargetTool::instance().attach(state);
    helix::ui::TargetTool::instance().pick(1);
    rig.backend->tool_change_should_fail = GENERATE(false, true);
    runner->start_on_target();
    drain();
    REQUIRE(rig.backend->change_tool_calls == 1);

    // The status names the tool while the pickup is still running.
    mount(1, "changing");
    CHECK_FALSE(runner->running());
    const bool picked_up = GENERATE(false, true);
    mount(1, picked_up ? "ready" : "error");
    CHECK(runner->running() == (picked_up && !rig.backend->tool_change_should_fail));
    CHECK_FALSE(runner->changing_tool());
    if (runner->running()) {
        runner->toolhead_ready();
        feed("extruder1", 25, 230);
        CHECK(sent("SET_HEATER_TEMPERATURE HEATER=extruder1 TARGET=230"));
        runner->cancel();
        drain();
        CHECK(sent("SET_HEATER_TEMPERATURE HEATER=extruder1 TARGET=0"));
    }
}

TEST_CASE_METHOD(LVGLUITestFixture, "cold pull: the Change Tool dialog belongs to Setup",
                 "[cold_pull][tool_change]") {
    helix::ToolChangerRig rig{2};
    helix::SafetySettingsManager::instance().set_tool_change_require_confirmation(true);
    state().temperature_state().init_extruders({"extruder", "extruder1"});
    state().set_klippy_state_sync(helix::KlippyState::READY);
    state().set_printer_connection_state(2, "Connected");
    process_lvgl(50);
    helix::ui::TargetTool::instance().attach(state());
    helix::ui::TargetTool::instance().pick(1);
    ColdPullRunner runner(state());
    runner.start_on_target();
    REQUIRE(ModalStack::instance().top_dialog() != nullptr);

    if (GENERATE(false, true)) {
        helix::test::answer_top_modal("btn_secondary"); // declined
    } else {
        runner.forget_tool_change(); // the page closes
    }
    process_lvgl(500);
    CHECK(ModalStack::instance().stack_empty());
    CHECK_FALSE(runner.changing_tool());
    CHECK(rig.backend->change_tool_calls == 0);
    helix::ui::TargetTool::instance().deinit_subjects();
}

TEST_CASE_METHOD(RunnerFixture, "cold pull: teardown sends the cleanup before the disconnect only",
                 "[cold_pull]") {
    begin_heating();
    client.clear_gcode_script_history();

    runner->before_disconnect();
    drain();
    CHECK(sent("SET_HEATER_TEMPERATURE HEATER=extruder TARGET=0"));
    CHECK_FALSE(runner->running());

    // The link going down and a later connection owe nothing more.
    client.clear_gcode_script_history();
    connection(0);
    connection(2);
    runner.reset();
    drain();
    CHECK(client.gcode_script_history().empty());
}

TEST_CASE_METHOD(RunnerFixture, "cold pull: SIGTERM sees the heater held only while it is",
                 "[cold_pull][sigterm]") {
    REQUIRE_FALSE(helix::CleanupHold::any_held_signal_safe());
    REQUIRE(runner->start(ColdPullMaterial::Pla, {230, 90}, false) == ColdPullRefusal::Ok);
    drain();
    REQUIRE(runner->flow()->stage() == ColdPullStage::Preparing);
    CHECK_FALSE(helix::CleanupHold::any_held_signal_safe()); // nothing is hot yet

    runner->toolhead_ready();
    drain();
    feed("extruder", 25, 230);
    REQUIRE(helix::CleanupHold::any_held_signal_safe());

    SECTION("cancel") {
        runner->cancel();
        drain();
        CHECK_FALSE(helix::CleanupHold::any_held_signal_safe());
    }
    SECTION("teardown") {
        runner->before_disconnect();
        drain();
        CHECK_FALSE(helix::CleanupHold::any_held_signal_safe());
    }
    SECTION("runner destroyed") {
        runner.reset();
        CHECK_FALSE(helix::CleanupHold::any_held_signal_safe());
    }
    SECTION("a job takes the machine") {
        state.update_from_status({{"print_stats", {{"state", "printing"}}}});
        drain();
        REQUIRE_FALSE(runner->running());
        CHECK_FALSE(helix::CleanupHold::any_held_signal_safe());
    }
    SECTION("the link drops: nothing can be sent") {
        connection(0);
        REQUIRE_FALSE(runner->running());
        CHECK_FALSE(helix::CleanupHold::any_held_signal_safe());

        SECTION("held again while the owed target is being read") {
            client.hold_query = true;
            connection(2);
            REQUIRE(client.queries == 1);
            CHECK(helix::CleanupHold::any_held_signal_safe());

            runner->before_disconnect();
            drain();
            CHECK_FALSE(helix::CleanupHold::any_held_signal_safe());
        }
        SECTION("released when the owed read fails") {
            client.fail_query = true;
            connection(2);
            REQUIRE(client.queries == 1);
            CHECK_FALSE(helix::CleanupHold::any_held_signal_safe());
        }
    }
}

TEST_CASE_METHOD(RunnerFixture, "cold pull: a feed queued behind another operation resolves",
                 "[cold_pull]") {
    begin_heating();
    feed("extruder", 228, 230);
    REQUIRE(runner->flow()->stage() == ColdPullStage::Feed);

    runner->extrude();
    drain();
    REQUIRE(api->held == 1);
    REQUIRE(runner->flow()->busy());
    // Its error callback only logs, so Klipper's own report of a refusal shows.
    CHECK_FALSE(api->held_surfaces_errors);

    REQUIRE(api->held_queued);
    api->held_queued();
    drain();
    CHECK_FALSE(runner->flow()->busy());
}

TEST_CASE_METHOD(RunnerFixture, "cold pull: a seated lane heats with nothing unloaded",
                 "[cold_pull]") {
    helix::AmsState::instance().set_backend(std::make_unique<helix::AmsBackendMock>(4));
    auto* backend = helix::AmsState::instance().get_backend();
    REQUIRE(backend->is_filament_loaded());
    REQUIRE(runner->start(ColdPullMaterial::Pla, {230, 90}, false) == ColdPullRefusal::Ok);

    CHECK(runner->flow()->params().toolhead_loaded);
    REQUIRE(runner->flow()->stage() == ColdPullStage::Preparing);
    runner->toolhead_ready();
    drain();
    CHECK(runner->flow()->stage() == ColdPullStage::Heating);
    CHECK(sent("SET_HEATER_TEMPERATURE HEATER=extruder TARGET=230"));
    CHECK(backend->is_filament_loaded());
}

TEST_CASE_METHOD(RunnerFixture,
                 "cold pull: a reconnect cleans up only a target the printer still has",
                 "[cold_pull]") {
    begin_heating();
    connection(0);
    REQUIRE(runner->flow()->stage() == ColdPullStage::Abandoned);
    client.clear_gcode_script_history();

    SECTION("set elsewhere while the link was down: it stands") {
        // The heater's subject still shows 230 from before the drop.
        client.set_extruder_target(200);
        connection(2);
        CHECK_FALSE(sent("TARGET=0"));
    }
    SECTION("still ours: it goes off") {
        connection(2);
        CHECK(sent("SET_HEATER_TEMPERATURE HEATER=extruder TARGET=0"));
    }
    SECTION("the target query fails while still connected: it goes off") {
        client.fail_query = true;
        connection(2);
        REQUIRE(client.queries == 1);
        CHECK(sent("SET_HEATER_TEMPERATURE HEATER=extruder TARGET=0"));
    }
    SECTION("teardown arrives while the query is unanswered: it goes off") {
        client.hold_query = true;
        connection(2);
        REQUIRE(client.queries == 1);
        REQUIRE_FALSE(sent("TARGET=0"));
        runner->before_disconnect();
        drain();
        CHECK(sent("SET_HEATER_TEMPERATURE HEATER=extruder TARGET=0"));
    }
    SECTION("the overlay reopens Setup before the reconnect") {
        runner->prepare_setup();
        connection(2);
        CHECK(sent("SET_HEATER_TEMPERATURE HEATER=extruder TARGET=0"));
    }
}

TEST_CASE_METHOD(RunnerFixture,
                 "cold pull: an earlier pull's late reply leaves the next pull alone",
                 "[cold_pull]") {
    begin_heating();
    feed("extruder", 228, 230);
    runner->extrude();
    drain();
    runner->cancel();
    feed("extruder", 25, 0);

    begin_heating();
    feed("extruder", 228, 230);
    runner->extrude();
    drain();
    REQUIRE(api->queued.size() == 2);
    REQUIRE(runner->flow()->busy());

    api->queued.front()();
    drain();
    CHECK(runner->flow()->busy());
}
