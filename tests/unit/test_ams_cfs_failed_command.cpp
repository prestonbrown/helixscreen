// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
//
// A CFS command that fails, on the community box.py module: the frames, console
// lines and G-code error of a real unload that stalled the hub motor outside a
// print (tests/fixtures/cfs_k2plus_unload_hub_stall.json). The module ends the
// command on a null `operation` and latches the fault in boxes[i].fault until
// the box answers OK again or a new command starts.

#include "../test_fixtures.h"
#include "ams_backend_cfs.h"
#include "ams_state.h"
#include "cfs_status_parse.h"
#include "core/update_queue.h"
#include "moonraker_error.h"
#include "system/telemetry_manager.h"
#include "test_helpers/backend_harness.h"
#include "test_helpers/cfs_test_access.h"
#include "test_helpers/telemetry_test_fixture.h"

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

class FailingCfs : public AmsBackendCfs {
  public:
    using AmsBackendCfs::AmsBackendCfs;
    AmsError execute_gcode(const std::string& /*gcode*/) override {
        return AmsErrorHelper::success();
    }
    /// The script ends when the test completes or fails it.
    AmsError dispatch_action_script(std::string /*gcode*/) override {
        return AmsErrorHelper::success();
    }
};

struct FailedCommandFixture : public XMLTestFixture {
    FailedCommandFixture() : stall(load_fixture("cfs_k2plus_unload_hub_stall.json")) {
        CfsTestAccess::answer_unit_registration(*backend, json::object());
        AmsState::instance().init_subjects(true);
        feed(json{{"box", load_fixture("cfs_fork_four_box_L8MMBCCK.json")}});
        feed(json{{"box", {{"loaded_slot", 1}, {"filament_detected", true}}}});
    }

    ~FailedCommandFixture() override {
        helix::ui::UpdateQueue::instance().drain();
    }

    void feed(const json& params) {
        json notification;
        notification["params"] = json::array({params, 0.0});
        backend->fire_status(notification);
        drain();
    }

    static void drain() {
        helix::ui::UpdateQueue::instance().drain();
        helix::ui::UpdateQueue::instance().drain();
    }

    void console() {
        for (const auto& line : stall["console"]) {
            (void)backend->classify_error(line.get<std::string>(), helix::ClassifyContext{});
        }
    }

    /// The script's answer: Klipper's error for the BOX_UNLOAD it ran.
    void script_fails() {
        MoonrakerError err;
        err.type = MoonrakerErrorType::JSON_RPC_ERROR;
        err.message = stall["gcode_error"].get<std::string>();
        CfsTestAccess::fail_action(*backend, err);
        drain();
    }

    /// The app's unload, from dispatch to the box's frame after the failure.
    void failed_unload() {
        REQUIRE(backend->unload_filament(1).success());
        feed(stall["running"]);
        console();
        script_fails();
        feed(stall["failed"]);
    }

    [[nodiscard]] AmsAction action() const {
        return backend->get_system_info().action;
    }

    [[nodiscard]] static std::string status_line() {
        return lv_subject_get_string(AmsState::instance().get_ams_action_detail_subject());
    }

    /// The failed frame with the box answering OK again.
    [[nodiscard]] json recovered() const {
        json frame = stall["failed"];
        auto& box = frame["box"];
        box["state"] = "IDLE";
        box["status"] = "OK";
        box["status_code"] = 0;
        box["boxes"][0]["state"] = "IDLE";
        box["boxes"][0]["status"] = "OK";
        box["boxes"][0]["status_code"] = 0;
        box["boxes"][0]["fault"] = nullptr;
        return frame;
    }

    json stall;
    helix::test::RegisteredWired<FailingCfs> backend;
};

struct FailedCommandTelemetryFixture : public FailedCommandFixture, public TelemetryTestFixture {};

std::vector<json> filament_ops(TelemetryManager& tm) {
    std::vector<json> out;
    for (const auto& e : tm.get_queue_snapshot()) {
        if (e.value("event", "") == "filament_op") {
            out.push_back(e);
        }
    }
    return out;
}

} // namespace

TEST_CASE_METHOD(FailedCommandTelemetryFixture,
                 "An unload whose script failed is recorded as a failure with its cause",
                 "[ams][cfs][operation][telemetry]") {
    auto& tm = TelemetryManager::instance();
    tm.set_enabled(true);
    auto guards = tm.init_filament_op_observer();

    failed_unload();
    tm.flush_filament_ops();

    const auto events = filament_ops(tm);
    REQUIRE(events.size() == 1);
    CHECK(events[0]["op"] == "unload");
    CHECK(events[0]["outcome"] == "failed");
    CHECK(events[0]["error_class"] == "jam");
}

TEST_CASE_METHOD(FailedCommandTelemetryFixture,
                 "An unload from a slot clear of the toolhead sensor is recorded as an unload",
                 "[ams][cfs][operation][telemetry]") {
    // Slot 1 is loaded but its filament sits short of the toolhead sensor, so
    // the module skips the heat and cut and only pulls it back.
    auto& tm = TelemetryManager::instance();
    tm.set_enabled(true);
    auto guards = tm.init_filament_op_observer();
    feed(json{{"filament_switch_sensor filament_sensor", {{"filament_detected", false}}}});

    REQUIRE(backend->unload_filament(1).success());
    // The sidebar's watchdog syncs while the module has yet to report.
    AmsState::instance().sync_from_backend();
    CHECK(action() == AmsAction::UNLOADING);
    json running = stall["running"];
    running["box"]["operation"]["steps"] =
        json::array({stall["running"]["box"]["operation"]["steps"][1]});
    feed(running);
    CHECK(action() == AmsAction::UNLOADING);

    json done = recovered();
    done["box"]["loaded_slot"] = -1;
    feed(done);
    CfsTestAccess::complete_action(*backend);
    drain();
    REQUIRE(action() == AmsAction::IDLE);
    tm.flush_filament_ops();

    const auto events = filament_ops(tm);
    REQUIRE(events.size() == 1);
    CHECK(events[0]["op"] == "unload");
    CHECK(events[0]["outcome"] == "success");
}

TEST_CASE_METHOD(FailedCommandFixture, "A fatal box fault stays on the status line until it clears",
                 "[ams][cfs][operation]") {
    failed_unload();
    CHECK(action() == AmsAction::ERROR);
    CHECK(status_line() == "Hub motor stalled. It stalled while pulling filament back. "
                           "Check for a jam.");

    // The module resends the fault with every frame while it stands.
    feed(json{{"box", {{"temp_c", 25}}}});
    feed(stall["failed"]);
    CHECK(action() == AmsAction::ERROR);

    feed(recovered());
    CHECK(action() == AmsAction::IDLE);
    CHECK(status_line() == "Idle");
}

TEST_CASE_METHOD(FailedCommandFixture, "The fault says what clears it where no command does",
                 "[ams][cfs][operation][reset]") {
    failed_unload();
    const auto fault = backend->current_error();
    REQUIRE(fault.has_value());
    // box.py has no error-clear command for a button to send.
    CHECK(fault->recovery_actions.empty());
    CHECK(fault->detail.rfind(status_line(), 0) == 0);
    CHECK(fault->detail.size() > status_line().size());
}

TEST_CASE_METHOD(FailedCommandFixture, "A Klipper restart forgets the box's fault",
                 "[ams][cfs][operation]") {
    failed_unload();
    REQUIRE(action() == AmsAction::ERROR);

    CfsTestAccess::klipper_restarted(*backend);
    drain();
    CHECK(action() == AmsAction::IDLE);
    CHECK(status_line() == "Idle");
}

TEST_CASE_METHOD(FailedCommandFixture, "A fault frame ahead of the script's error waits for it",
                 "[ams][cfs][operation]") {
    REQUIRE(backend->unload_filament(1).success());
    feed(stall["running"]);
    feed(stall["failed"]);
    // The script is still the app's to settle.
    CHECK(action() != AmsAction::ERROR);

    script_fails();
    CHECK(action() == AmsAction::ERROR);
    CHECK(status_line().rfind("Hub motor stalled", 0) == 0);
}

TEST_CASE_METHOD(FailedCommandFixture,
                 "The user's next command takes the fault off the status line",
                 "[ams][cfs][operation]") {
    failed_unload();
    REQUIRE(action() == AmsAction::ERROR);

    SECTION("one the app sends") {
        REQUIRE(backend->unload_filament(1).success());
        feed(stall["running"]);
    }
    SECTION("one from the console") {
        feed(stall["running"]);
    }
    CHECK(action() != AmsAction::ERROR);
    CHECK(action() != AmsAction::IDLE);
    CHECK(status_line().find("Hub motor stalled") == std::string::npos);
}

TEST_CASE_METHOD(FailedCommandFixture, "A console unload that failed shows the box's fault",
                 "[ams][cfs][operation]") {
    feed(stall["running"]);
    console();
    feed(stall["failed"]);

    CHECK(action() == AmsAction::ERROR);
    CHECK(status_line().rfind("Hub motor stalled", 0) == 0);
}

TEST_CASE_METHOD(FailedCommandFixture, "In a print the box's fault is the module's to state",
                 "[ams][cfs][operation]") {
    CfsTestAccess::set_print_lifecycle(*backend, PrintState::Paused);
    feed(stall["failed"]);
    CHECK(action() == AmsAction::IDLE);
}

TEST_CASE_METHOD(FailedCommandFixture, "An advisory fault on a box off the path is no error",
                 "[ams][cfs][operation]") {
    json frame = recovered();
    frame["box"]["boxes"][0]["fault"] = {{"category", "advisory"},
                                         {"status", "BAD_CRC"},
                                         {"status_code", nullptr},
                                         {"title", "Communication errors"},
                                         {"message", "Check the box's cable."}};
    feed(frame);
    CHECK(action() == AmsAction::IDLE);
}

TEST_CASE_METHOD(FailedCommandFixture, "A script that timed out is no failure and no success",
                 "[ams][cfs][operation]") {
    REQUIRE(backend->unload_filament(1).success());
    MoonrakerError err;
    err.type = MoonrakerErrorType::TIMEOUT;
    err.message = "Request timed out";
    CfsTestAccess::fail_action(*backend, err);
    drain();

    CHECK(action() == AmsAction::IDLE);
    CHECK(backend->get_system_info().operation_stopped);
}
