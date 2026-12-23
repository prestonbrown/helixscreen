// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 356C LLC

#include "../lvgl_test_fixture.h"
#include "../test_helpers/gcode_recording_api.h"
#include "../test_helpers/printer_state_test_access.h"
#include "../test_helpers/scoped_env.h"
#include "app_globals.h"
#include "core/update_queue.h"
#include "moonraker_advanced_api.h"
#include "moonraker_api.h"
#include "moonraker_client_mock.h"
#include "moonraker_error.h"
#include "printer_discovery.h"
#include "printer_state.h"
#include "save_config_live.h"
#include "save_config_restart.h"

#include <optional>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using namespace helix;
using helix::PrinterDiscovery;
using helix::save_config::restart_required;
using helix::ui::should_extend_save_timeout;
using nlohmann::json;

// SaveConfigWatch against the mock printer: which saves restart Klipper, and
// which replies still speak for the save in flight.

namespace {

constexpr const char* kQuery = "printer.objects.query";

class WatchFixture : public LVGLTestFixture {
  public:
    WatchFixture() : client(MoonrakerClientMock::PrinterType::VORON_24, 100.0) {
        state.init_subjects(false);
        state.set_klippy_state_sync(KlippyState::READY);
        // SaveConfigWatch observes the process-wide PrinterState's klippy subject.
        get_printer_state().init_subjects(false);
        get_printer_state().set_klippy_state_sync(KlippyState::READY);
        client.connect("ws://mock/websocket", []() {}, []() {});
        api = std::make_unique<MoonrakerAPI>(client, state);
    }
    ~WatchFixture() override {
        watch.end();
        client.stop_temperature_simulation();
        client.disconnect();
        api.reset();
        helix::ui::UpdateQueue::instance().drain();
    }

    void kalico() {
        helix::writable_hardware(*api).apply_printer_info(
            nlohmann::json{{"app", "Kalico"}, {"software_version", "v2025.1"}});
    }

    std::optional<bool> ask() {
        std::optional<bool> answer;
        watch.query_restarts(api.get(), [&answer](bool restarts) { answer = restarts; });
        wait_until([&] { return answer.has_value(); }, 2000);
        return answer;
    }

    MoonrakerClientMock client;
    PrinterState state;
    std::unique_ptr<MoonrakerAPI> api;
    helix::ui::SaveConfigWatch watch;
};

} // namespace

TEST_CASE_METHOD(WatchFixture, "query_restarts: an unreadable pending list means a restart",
                 "[save_config][save_watch]") {
    helix::ScopedEnv env{"HELIX_MOCK_KALICO", "1"};
    kalico();
    client.fail_next(kQuery, MoonrakerError::unknown("Klippy not ready"));
    CHECK(ask() == std::optional<bool>{true});
}

TEST_CASE_METHOD(WatchFixture,
                 "a pending-items reply for a save that already ended starts no SAVE_CONFIG",
                 "[save_config][save_watch]") {
    helix::ScopedEnv env{"HELIX_MOCK_KALICO", "1"};
    kalico();
    client.clear_gcode_script_history();
    client.defer_next(kQuery);
    client.defer_next(kQuery);

    int first_saved = 0;
    int second_saved = 0;
    watch.begin(api.get(), "", [&] { ++first_saved; }, [](const std::string&) {});
    watch.end();
    watch.begin(api.get(), "", [&] { ++second_saved; }, [](const std::string&) {});

    // The first save's reply arrives while the second is waiting on its own.
    client.fire_deferred(kQuery);
    process_lvgl(50);
    CHECK(client.gcode_script_history().empty());
    CHECK(watch.in_flight());

    client.fire_deferred(kQuery);
    REQUIRE(wait_until([&] { return second_saved == 1; }, 2000));
    CHECK(client.gcode_script_history() == std::vector<std::string>{"SAVE_CONFIG RESTART=0"});
    CHECK(first_saved == 0);
}

TEST_CASE_METHOD(WatchFixture, "an ended save's late answers do not settle the save after it",
                 "[save_config][save_watch]") {
    // SAVE_CONFIG acks wait here until the case sends one.
    helix::test::GcodeRecordingApi recorder{client, state};
    recorder.hold_acks = true;
    int second_saved = 0;
    auto begin_second = [&] {
        watch.end();
        watch.begin(&recorder, "", [&] { ++second_saved; }, [](const std::string&) {});
    };
    watch.begin(&recorder, "", [] {}, [](const std::string&) {});

    SECTION("the first SAVE_CONFIG's ack") {
        begin_second();
        REQUIRE(recorder.held_acks.size() == 2);
        recorder.held_acks[0]();
    }
    SECTION("the first save's Klipper restart, settled a tick later") {
        get_printer_state().set_klippy_state_sync(KlippyState::STARTUP);
        get_printer_state().set_klippy_state_sync(KlippyState::READY);
        // Runs the observer, which queues the settle for the next tick.
        helix::ui::UpdateQueue::instance().drain();
        begin_second();
    }
    process_lvgl(50);
    CHECK(second_saved == 0);
    CHECK(watch.in_flight());
}

// Whether a SAVE_CONFIG may skip the Klipper restart. Only a firmware that takes
// RESTART=0 (Kalico) may, and only when every pending item is one the command
// that staged it already applied to the running Klipper. Anything else keeps
// its old value until a restart, so it restarts.

namespace {

PrinterDiscovery kalico(json objects = json::array()) {
    PrinterDiscovery hw;
    hw.parse_objects(objects);
    hw.apply_printer_info(json{{"app", "Kalico"}, {"software_version", "v2025.1"}});
    return hw;
}

} // namespace

TEST_CASE("save config: on Kalico a PID result is live and an MPC result is not",
          "[save_config_policy]") {
    const PrinterDiscovery hw = kalico();
    CHECK_FALSE(restart_required(
        hw, json{{"extruder", {{"pid_version", "1"}, {"control", "pid"}, {"pid_kp", "22.1"}}},
                 {"heater_bed", {{"control", "pid_v"}, {"pid_ki", "1.2"}}},
                 {"pid_profile extruder hot", {{"pid_kd", "101.0"}}}}));
    CHECK(restart_required(hw, json{{"extruder", {{"control", "mpc"}}}}));
    CHECK(restart_required(hw, json{{"extruder", {{"block_heat_capacity", "18.4"}}}}));
    // A heater option PID calibration never stages.
    CHECK(restart_required(hw, json{{"extruder", {{"rotation_distance", "22"}}}}));
    // A section that only starts like a heater.
    CHECK(restart_required(hw, json{{"extruder_stepper belt", {{"pid_kp", "1"}}}}));
}

TEST_CASE("save config: on Kalico an input shaper result is live only with [input_shaper]",
          "[save_config_policy]") {
    const json shaper = {{"input_shaper", {{"shaper_type_x", "mzv"}, {"shaper_freq_x", "52.0"}}}};
    CHECK_FALSE(restart_required(kalico(json::array({"input_shaper"})), shaper));
    CHECK(restart_required(kalico(), shaper));
}

// SAVE_CONFIG never acks. Klipper's cmd_SAVE_CONFIG writes printer.cfg and then
// calls request_restart('restart') as its last act, so Moonraker fails the
// pending printer.gcode.script with 503 "Klippy Disconnected" every single time.
// Panels that believed that error reported "Failed to save configuration" on
// every SUCCESSFUL save, on every printer (prestonbrown/helixscreen#1359).
//
// What is pinned here: the latch that tells a restart apart from a hang, and the
// bounded timeout extension built on it.

// SAVE_CONFIG restarts Klipper, which is back ~15s later: after the 15s expected-restart
// window has closed, so the 30s guard can only go by what was latched.

TEST_CASE("should_extend_save_timeout: only an expected restart, within its budget",
          "[save_config][save_timeout][1359]") {
    // Creality's CFS chains a second config write and restart ~50s after the first.
    CHECK(should_extend_save_timeout(/*expected_restart=*/true, /*extensions_used=*/0,
                                     /*max_extensions=*/4));
    CHECK(should_extend_save_timeout(true, 3, 4));
    // A hung save is still reported.
    CHECK_FALSE(should_extend_save_timeout(false, 0, 4));
    CHECK_FALSE(should_extend_save_timeout(false, 3, 4));
    // The budget runs out, so the panel cannot spin forever.
    CHECK_FALSE(should_extend_save_timeout(true, 4, 4));
    CHECK_FALSE(should_extend_save_timeout(true, 5, 4));
    CHECK_FALSE(should_extend_save_timeout(true, 0, 0));
}

namespace {

const json kMesh = {{"bed_mesh default", {{"version", "1"}, {"points", "0.1, 0.2"}}}};

const json kZOffset = {{"probe", {{"z_offset", "1.234"}}}};

} // namespace

TEST_CASE("save config: on Kalico only items already applied live skip the restart",
          "[save_config_policy]") {
    json mixed = kMesh;
    mixed.update(kZOffset);
    struct Row {
        const char* name;
        json pending;
        bool restart;
    };
    const Row rows[] = {
        {"a bed mesh profile", kMesh, false},
        {"a removed mesh profile", {{"bed_mesh old", nullptr}}, false},
        {"nothing pending", json::object(), false},
        {"a toolchanger tool offset", {{"tool T1", {{"gcode_x_offset", "0.12"}}}}, false},
        {"another tool option", {{"tool T1", {{"params_park_x", "10"}}}}, true},
        {"a z_offset", kZOffset, true},
        {"an endstop position", {{"stepper_z", {{"position_endstop", "0.5"}}}}, true},
        // One item that is not live is enough, whatever else is pending.
        {"a mesh and a z_offset", mixed, true},
        {"an unknown section", {{"axis_twist_compensation", {{"z_compensations", "0"}}}}, true},
        {"the bed_mesh section itself", {{"bed_mesh", {{"probe_count", "5,5"}}}}, true},
        {"a removed section", {{"extruder", nullptr}}, true},
        {"a malformed set", json::array(), true},
    };
    const PrinterDiscovery hw = kalico();
    for (const Row& row : rows) {
        INFO(row.name);
        CHECK(restart_required(hw, row.pending) == row.restart);
    }
}
