// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// A Klipper restart ends every firmware-side filament operation, so a backend
// still reporting one busy when Klipper comes back ready would refuse every
// tool change for nothing. AmsState ends it once, for every backend, on the
// klippy_state transition into READY.

#include "../lvgl_test_fixture.h"
#include "../test_helpers/ad5x_ifs_test_access.h"
#include "../test_helpers/afc_test_access.h"
#include "../test_helpers/cfs_test_access.h"
#include "../test_helpers/gcode_recording_api.h"
#include "../test_helpers/mock_printer.h"
#include "../test_helpers/snapmaker_test_access.h"
#include "../test_helpers/toolchanger_test_access.h"
#include "ams_backend_ad5x_ifs.h"
#include "ams_backend_afc.h"
#include "ams_backend_cfs.h"
#include "ams_backend_mock.h"
#include "ams_backend_snapmaker.h"
#include "ams_backend_toolchanger.h"
#include "ams_state.h"
#include "ams_step_operation.h"
#include "ams_types.h"
#include "app_globals.h"
#include "core/update_queue.h"
#include "moonraker_client_mock.h"
#include "printer_discovery.h"
#include "printer_state.h"
#include "test_helpers/backend_harness.h"
#include "test_helpers/moonraker_client_mock_test_access.h"
#include "test_helpers/update_queue_test_access.h"

#include <algorithm>
#include <memory>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using helix::AmsAction;
using helix::AmsState;
using helix::KlippyState;
using json = nlohmann::json;

namespace {

class RestartRecordingBackend : public helix::AmsBackendMock {
  public:
    RestartRecordingBackend() : helix::AmsBackendMock(4) {}

    int restarts = 0;
    int readies = 0;
    void on_klipper_restarted() override {
        ++restarts;
    }
    void on_klippy_ready() override {
        ++readies;
    }
};

class KlipperRestartFixture : public LVGLTestFixture {
  public:
    KlipperRestartFixture() {
        get_printer_state().init_subjects(false);
        get_printer_state().set_klippy_state_sync(KlippyState::READY);
        AmsState::instance().init_subjects(true);
    }

    ~KlipperRestartFixture() override {
        AmsState::instance().set_backend(nullptr);
        get_printer_state().set_klippy_state_sync(KlippyState::READY);
        settle();
    }

    void settle() {
        helix::ui::UpdateQueue::instance().drain_until_empty();
    }

    void restart_klipper() {
        get_printer_state().set_klippy_state_sync(KlippyState::STARTUP);
        get_printer_state().set_klippy_state_sync(KlippyState::READY);
        settle();
    }
};

json u1_feed_status(int extruder_idx, const std::string& channel_state) {
    const char* feed_key = (extruder_idx <= 1) ? "filament_feed left" : "filament_feed right";
    return json{{feed_key, json{{"extruder" + std::to_string(extruder_idx),
                                 json{{"filament_detected", true},
                                      {"channel_state", channel_state},
                                      {"channel_error", "ok"}}}}}};
}

} // namespace

TEST_CASE_METHOD(KlipperRestartFixture,
                 "Each edge into READY tells the backends, and only a return to it is a restart",
                 "[ams][klipper_restart_expiry][klippy_ready]") {
    auto to = [this](KlippyState state) {
        get_printer_state().set_klippy_state_sync(state);
        settle();
    };
    to(KlippyState::SHUTDOWN);
    AmsState::instance().init_subjects(true);
    settle();
    auto owned = std::make_unique<RestartRecordingBackend>();
    auto* backend = owned.get();
    AmsState::instance().set_backend(std::move(owned));
    auto counts = [&] { return std::pair{backend->readies, backend->restarts}; };

    to(KlippyState::READY); // the connect: nothing restarted
    CHECK(counts() == std::pair{1, 0});

    // Installing the observer under a READY Klipper is no edge, nor is READY again.
    AmsState::instance().init_subjects(true);
    settle();
    to(KlippyState::READY);
    CHECK(counts() == std::pair{1, 0});

    to(KlippyState::STARTUP);
    CHECK(counts() == std::pair{1, 0});
    to(KlippyState::READY);
    CHECK(counts() == std::pair{2, 1});

    to(KlippyState::SHUTDOWN);
    to(KlippyState::READY);
    CHECK(counts() == std::pair{3, 2});
}

TEST_CASE_METHOD(KlipperRestartFixture, "A deinit and re-init leave exactly one restart observer",
                 "[ams][klipper_restart_expiry]") {
    // The printer-switch cycle. Klipper is READY and the observer has seen it.
    AmsState::instance().deinit_subjects();

    // Deinitialized: a restart edge reaches nothing.
    auto first = std::make_unique<RestartRecordingBackend>();
    auto* stale = first.get();
    AmsState::instance().set_backend(std::move(first));
    restart_klipper();
    CHECK(stale->restarts == 0);

    AmsState::instance().init_subjects(true);
    settle();
    auto second = std::make_unique<RestartRecordingBackend>();
    auto* backend = second.get();
    AmsState::instance().set_backend(std::move(second));

    restart_klipper();
    CHECK(backend->restarts == 1);
}

TEST_CASE_METHOD(KlipperRestartFixture, "A U1 operation latched busy ends with a Klipper restart",
                 "[ams][snapmaker][klipper_restart_expiry]") {
    helix::test::RegisteredWired<helix::AmsBackendSnapmaker> backend;

    backend->fire_status(u1_feed_status(1, "load_feeding"));
    REQUIRE(helix::ams_action_is_busy(backend->get_current_action()));

    restart_klipper();

    CHECK(backend->get_current_action() == AmsAction::IDLE);
}

TEST_CASE_METHOD(KlipperRestartFixture,
                 "AD5X IFS ends its operation and phase tracking on a restart",
                 "[ams][ad5x][klipper_restart_expiry]") {
    helix::AmsBackendAd5xIfs backend(nullptr, nullptr);
    helix::Ad5xIfsTestAccess::begin_phase(backend, /*is_unload=*/false);
    REQUIRE(helix::Ad5xIfsTestAccess::phase_active(backend));

    backend.on_klipper_restarted();

    CHECK(backend.get_current_action() == AmsAction::IDLE);
    CHECK_FALSE(helix::Ad5xIfsTestAccess::phase_active(backend));
}

TEST_CASE_METHOD(KlipperRestartFixture, "CFS ends its operation and phase tracking on a restart",
                 "[ams][cfs][klipper_restart_expiry]") {
    helix::printer::AmsBackendCfs backend(nullptr, nullptr);
    helix::CfsTestAccess::force_phase_intent(backend, AmsAction::LOADING);
    REQUIRE(helix::CfsTestAccess::phase_active(backend));

    backend.on_klipper_restarted();

    CHECK(backend.get_current_action() == AmsAction::IDLE);
    CHECK_FALSE(helix::CfsTestAccess::phase_active(backend));
}

TEST_CASE_METHOD(KlipperRestartFixture, "AFC drops its optimistic dispatch on a Klipper restart",
                 "[ams][afc][klipper_restart_expiry]") {
    helix::AmsBackendAfc backend(nullptr, nullptr);
    helix::AfcTestAccess::system_info(backend).action = AmsAction::SELECTING;
    helix::AfcTestAccess::pending_dispatch_action(backend) = AmsAction::SELECTING;

    backend.on_klipper_restarted();

    CHECK_FALSE(helix::AfcTestAccess::pending_dispatch_action(backend).has_value());
    CHECK(backend.get_current_action() == AmsAction::IDLE);
}

TEST_CASE_METHOD(KlipperRestartFixture,
                 "ToolChanger drops its optimistic dispatch on a Klipper restart",
                 "[ams][toolchanger][klipper_restart_expiry]") {
    helix::AmsBackendToolChanger backend(nullptr, nullptr);
    helix::ToolChangerTestAccess::arm_dispatch(backend, AmsAction::SELECTING);
    REQUIRE(helix::ToolChangerTestAccess::has_pending_dispatch(backend));

    backend.on_klipper_restarted();

    CHECK_FALSE(helix::ToolChangerTestAccess::has_pending_dispatch(backend));
    CHECK(backend.get_current_action() == AmsAction::IDLE);
}

namespace {

/// The Creator 5 Pro on Z-Mod with its read-only T_INFO macro.
helix::PrinterDiscovery zmod_c5_tinfo_discovery() {
    json objects = json::array({"zmod", "zmod_color", "save_variables", "extruder", "extruder1",
                                "extruder2", "extruder3", "heater_bed", "toolhead", "gcode_move",
                                "configfile", "gcode_macro T_INFO"});
    for (int i = 1; i <= 4; ++i) {
        objects.push_back("gcode_button extruder_pos" + std::to_string(i));
        objects.push_back("gcode_button extruder_grab" + std::to_string(i));
    }
    helix::PrinterDiscovery hw;
    hw.parse_objects(objects);
    return hw;
}

int tinfo_count(const helix::test::GcodeRecordingApi& api) {
    return static_cast<int>(std::count(api.sent.begin(), api.sent.end(), std::string("T_INFO")));
}

} // namespace

TEST_CASE_METHOD(KlipperRestartFixture,
                 "The Z-Mod tool-state query goes out once Klipper first reads ready",
                 "[ams][toolchanger][zmod][tinfo][klippy_ready]") {
    // #2091: the backend can start before klippy_state turns READY, and Klipper
    // refuses gcode until it does.
    MoonrakerClientMock client{MoonrakerClientMock::PrinterType::VORON_24};
    helix::PrinterState api_state;
    api_state.init_subjects(false);
    helix::test::GcodeRecordingApi api{client, api_state};

    const auto hw = zmod_c5_tinfo_discovery();
    auto owned = std::make_unique<helix::AmsBackendToolChanger>(&api, &client);
    auto* backend = owned.get();
    backend->set_discovery(hw);
    backend->set_discovered_tools({"T0", "T1", "T2", "T3"});

    get_printer_state().set_klippy_state_sync(KlippyState::SHUTDOWN);
    AmsState::instance().init_subjects(true);
    settle();
    AmsState::instance().set_backend(std::move(owned));
    REQUIRE(backend->start().success());
    settle();
    CHECK(tinfo_count(api) == 0);

    get_printer_state().set_klippy_state_sync(KlippyState::READY);
    settle();
    CHECK(tinfo_count(api) == 1);
    get_printer_state().set_klippy_state_sync(KlippyState::READY);
    settle();
    CHECK(tinfo_count(api) == 1);

    restart_klipper(); // re-seeds it once
    CHECK(tinfo_count(api) == 2);

    backend->stop();
    AmsState::instance().set_backend(nullptr);
    settle();
}

// The callback-taking execute_gcode() forms run their callbacks on the
//        main thread, behind earlier status frames (#1761).
//
// The real MoonrakerAPI answers on the libhv response thread, while the
// backend applies status frames on the main thread through the UpdateQueue. A
// completion run inline can judge state those queued frames are about to
// replace. The mock client answers inside the send, so a callback that has
// already run when execute_gcode() returns ran inline.

using json = nlohmann::json;

namespace {

/// A real ToolChanger backend talking to the mock client through the real
/// MoonrakerAPI. Nothing overrides execute_gcode(), so every send takes the
/// production path.
class LiveToolChanger : public helix::AmsBackendToolChanger {
  public:
    explicit LiveToolChanger(MockPrinter& p) : helix::AmsBackendToolChanger(&p.api, &p.client) {
        set_discovered_tools({"T0", "T1", "T2", "T3", "T4"});
        running_ = true;
    }

    ~LiveToolChanger() override {
        if (drain_on_destroy) {
            drain();
        }
    }

    /// Off to destroy the backend with its deferred callbacks still queued.
    bool drain_on_destroy = true;

    static void drain() {
        helix::ui::UpdateQueue::instance().drain_until_empty();
    }

    /// Put tool @p n on the carriage with the toolchanger idle.
    void seat_tool(int n) {
        handle_status_update(
            json{{"method", "notify_status_update"},
                 {"params",
                  json::array(
                      {json{{"toolchanger", {{"status", "ready"}, {"tool_number", n}}}}, 0.0})}});
        drain();
    }

    [[nodiscard]] bool toolhead_homed() const override {
        return true;
    }
};

/// Records whether a callback ran and which UpdateQueue callback it ran from.
struct Witness {
    bool ran = false;
    std::string ran_from;

    helix::SharedCallback<void()> on_complete() {
        return [this]() { record(); };
    }
    helix::SharedCallback<void(const MoonrakerError&)> on_error() {
        return [this](const MoonrakerError&) { record(); };
    }

  private:
    void record() {
        ran = true;
        const char* tag = helix::ui::UpdateQueue::current_callback_tag();
        ran_from = tag ? tag : "";
    }
};

void refuse_every_script(MockPrinter& p) {
    helix::MoonrakerClientMockTestAccess::set_method_handler(
        p.client, "printer.gcode.script",
        [](MoonrakerClientMock*, const json&, helix::SharedCallback<void(const json&)>,
           helix::SharedCallback<void(const MoonrakerError&)> error_cb) -> bool {
            if (error_cb) {
                error_cb(MoonrakerError::unknown("Unknown command", "printer.gcode.script"));
            }
            return true;
        });
}

} // namespace

TEST_CASE("Legacy execute_gcode error runs from the UpdateQueue, not the answering thread",
          "[ams][toolchanger][threading][1761]") {
    MockPrinter printer;
    refuse_every_script(printer);
    LiveToolChanger backend(printer);
    Witness complete;
    Witness error;

    REQUIRE(backend.execute_gcode("M400", complete.on_complete(), error.on_error()).success());
    CHECK_FALSE(error.ran);
    LiveToolChanger::drain();
    REQUIRE(error.ran);
    CHECK(error.ran_from == "AmsSubscriptionBackend::execute_gcode_error");
    CHECK_FALSE(complete.ran);
}

TEST_CASE(
    "Legacy execute_gcode callbacks are dropped when the backend dies before the queue drains",
    "[ams][toolchanger][threading][1761]") {
    MockPrinter acking;
    MockPrinter refusing;
    refuse_every_script(refusing);
    Witness complete;
    Witness error;
    Witness refused_complete;
    Witness refused_error;

    {
        LiveToolChanger acked(acking);
        LiveToolChanger refused(refusing);
        acked.drain_on_destroy = false;
        refused.drain_on_destroy = false;
        REQUIRE(acked.execute_gcode("M400", complete.on_complete(), error.on_error()).success());
        REQUIRE(
            refused.execute_gcode("M400", refused_complete.on_complete(), refused_error.on_error())
                .success());
    }
    // Both answers are queued; their owner is gone.
    LiveToolChanger::drain();
    CHECK_FALSE(complete.ran);
    CHECK_FALSE(error.ran);
    CHECK_FALSE(refused_complete.ran);
    CHECK_FALSE(refused_error.ran);
}

TEST_CASE("Toolchanger mount of the mounted tool finalizes on main through the real API",
          "[ams][toolchanger][dispatch][threading][1761]") {
    MockPrinter printer;
    LiveToolChanger backend(printer);
    backend.seat_tool(4);
    REQUIRE(backend.get_current_action() == helix::AmsAction::IDLE);

    std::vector<std::pair<helix::AmsAction, std::string>> trace;
    backend.set_event_callback([&](const std::string& event, const std::string&) {
        if (event == helix::AmsBackend::EVENT_STATE_CHANGED) {
            const char* tag = helix::ui::UpdateQueue::current_callback_tag();
            trace.emplace_back(backend.get_current_action(), tag ? tag : "");
        }
    });

    REQUIRE(backend.change_tool(4).success());
    // The mock already acked SELECT_TOOL; the finalize is still queued.
    CHECK(backend.get_current_action() == helix::AmsAction::SELECTING);

    LiveToolChanger::drain();
    CHECK(backend.get_current_action() == helix::AmsAction::IDLE);
    REQUIRE_FALSE(trace.empty());
    CHECK(trace.front().first == helix::AmsAction::SELECTING);
    CHECK(trace.back().first == helix::AmsAction::IDLE);
    CHECK(trace.back().second == "AmsSubscriptionBackend::execute_gcode_complete");
}

using helix::ams_action_is_filament_operation;
using helix::detect_step_operation;
using helix::StepOperationType;

TEST_CASE("Step operation: which bar an action transition shows", "[ams-step][step-detect]") {
    constexpr auto kIdle = AmsAction::IDLE;
    constexpr auto kHeating = AmsAction::HEATING;
    constexpr auto kLoading = AmsAction::LOADING;
    constexpr auto kUnloading = AmsAction::UNLOADING;
    constexpr auto kFresh = StepOperationType::LOAD_FRESH;
    constexpr auto kSwap = StepOperationType::LOAD_SWAP;
    constexpr auto kUnload = StepOperationType::UNLOAD;
    struct Row {
        const char* name;
        AmsAction action;
        AmsAction prev;
        StepOperationType current;
        bool external;
        bool loaded;
        bool stand_alone;
        bool recreate;
        StepOperationType shown; // LOAD_FRESH and -1 when nothing is recreated
        int jump;
    };
    const Row rows[] = {
        {"swap starting cold", kHeating, kIdle, kFresh, true, true, false, true, kSwap, -1},
        {"swap starting at the unload", kUnloading, kIdle, kFresh, true, true, false, true, kSwap,
         -1},
        {"load into an empty head", kHeating, kIdle, kFresh, true, false, false, true, kFresh, -1},
        {"LOADING first is a fresh load", kLoading, kIdle, kFresh, true, true, false, true, kFresh,
         -1},
        {"unload", kUnloading, kHeating, kFresh, true, false, false, true, kUnload, -1},
        {"unloading after a cut", kUnloading, AmsAction::CUTTING, kFresh, true, false, false, false,
         kFresh, -1},
        {"unloading after tip forming", kUnloading, AmsAction::FORMING_TIP, kFresh, true, false,
         false, false, kFresh, -1},
        {"unloading inside a swap", kUnloading, kHeating, kSwap, true, false, false, false, kFresh,
         -1},
        {"unload that heats mid-way", kUnloading, kHeating, kUnload, true, true, false, false,
         kFresh, -1},
        // Skips the heat and cut/tip steps already done.
        {"a load turns the unload into a swap", kLoading, kUnloading, kUnload, true, false, false,
         true, kSwap, 2},
        {"loading inside a swap", kLoading, kUnloading, kSwap, true, false, false, false, kFresh,
         -1},
        {"mid-operation step", kHeating, kLoading, kFresh, true, true, false, false, kFresh, -1},
        {"idle", kIdle, kIdle, kFresh, true, true, false, false, kFresh, -1},
        {"our own start", kHeating, kIdle, kFresh, false, true, false, false, kFresh, -1},
        {"our own unload", kUnloading, kHeating, kFresh, false, false, false, false, kFresh, -1},
        {"our own unload then load", kLoading, kUnloading, kUnload, false, false, false, false,
         kFresh, -1},
        // Stand-alone unloads (one toolhead per lane): never the first half of a swap.
        {"stand-alone unload", kUnloading, kIdle, kFresh, true, true, true, true, kUnload, -1},
        {"stand-alone heat is no swap", kHeating, kIdle, kFresh, true, true, true, true, kFresh,
         -1},
        {"stand-alone load after an unload", kLoading, kUnloading, kUnload, true, false, true, true,
         kFresh, -1},
    };

    for (const auto& row : rows) {
        INFO(row.name);
        const auto result =
            detect_step_operation(row.action, row.prev, row.current, row.external, row.loaded,
                                  ams_action_is_filament_operation(row.action), row.stand_alone);
        CHECK(result.should_recreate == row.recreate);
        CHECK(result.op_type == row.shown);
        CHECK(result.jump_to_step == row.jump);
    }
}
