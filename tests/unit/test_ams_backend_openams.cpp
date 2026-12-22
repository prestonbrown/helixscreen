// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// Cases 1 to 27 of test_ams_backend_openams.cpp before it was split, in its order. Mostly
// [general], [shared_hub], [discovery], [filament_slot_override][1710], [filament_slot_override],
// and more

#include "ui_ams_detail.h"
#include "ui_test_utils.h"

#include "../helix_test_fixture.h"
#include "../test_helpers/ams_backend_openams_fixtures.h"
#include "../test_helpers/mock_printer.h"
#include "ams_backend_openams.h"
#include "ams_error.h"
#include "ams_state.h"
#include "ams_types.h"
#include "buffer_reading.h"
#include "core/update_queue.h"
#include "filament_chip_model.h"
#include "filament_op_dispatch.h"
#include "filament_op_execute.h"
#include "filament_slot_override.h"
#include "filament_slot_override_store.h"
#include "lane_source_store.h"
#include "lvgl_ui_test_fixture.h"
#include "moonraker_api_mock.h"
#include "print_start_inputs.h"
#include "printer_discovery.h"
#include "printer_state.h"
#include "test_helpers/backend_user_edit.h"
#include "test_helpers/openams_status_json.h"
#include "test_helpers/openams_test_access.h"
#include "test_helpers/registered_backend.h"
#include "test_helpers/scoped_env.h"
#include "test_helpers/scoped_language.h"
#include "test_helpers/seeded_override.h"
#include "ui/ams_drawing_utils.h"

#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <unistd.h>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using helix::AmsAction;
using helix::AmsBackendOpenAms;
using helix::AmsResult;
using helix::AmsType;
using helix::PathTopology;
using helix::SlotStatus;
using json = nlohmann::json;
using namespace openams_json;

using helix::test::backup_pair_manager;
using helix::test::component_status;
using helix::test::ComponentRig;
using helix::test::kClearHt;
using helix::test::OpenAmsHarness;
using helix::test::TmpCacheDir;
using helix::test::tool_group;

// Discovery: who claims the printer

TEST_CASE("OpenAMS claims the printer only once its status shows the UI API",
          "[ams][openams][discovery]") {
    helix::PrinterDiscovery discovery;
    discovery.parse_objects(json::array({"oams_manager", "fps", "oams unit1", "extruder"}));

    // The name alone decides nothing.
    CHECK_FALSE(discovery.has_mmu());
    CHECK(discovery.detected_ams_systems().empty());
    const json query = discovery.claim_status_query();
    REQUIRE(query.contains("oams_manager"));

    SECTION("a supported API claims it") {
        discovery.settle_status_claims(
            json{{"oams_manager", {{"api_version", 1}, {"schema", "openams.manager"}}}});
        CHECK(discovery.has_mmu());
        CHECK(discovery.mmu_type() == AmsType::OPENAMS);
        REQUIRE(discovery.detected_ams_systems().size() == 1);
        CHECK(discovery.detected_ams_systems()[0].type == AmsType::OPENAMS);
    }

    SECTION("a manager that predates the API does not") {
        discovery.settle_status_claims(json{{"oams_manager", {{"current_group", "T0"}}}});
        CHECK_FALSE(discovery.has_mmu());
        CHECK(discovery.detected_ams_systems().empty());
    }

    SECTION("an API version this build does not read does not") {
        discovery.settle_status_claims(
            json{{"oams_manager", {{"api_version", 2}, {"schema", "openams.manager"}}}});
        CHECK_FALSE(discovery.has_mmu());
    }

    SECTION("a failed query does not") {
        discovery.settle_status_claims(json::object());
        CHECK_FALSE(discovery.has_mmu());
        CHECK(discovery.detected_ams_systems().empty());
    }
}

TEST_CASE("AFC keeps the printer when oams_manager is also present", "[ams][openams][discovery]") {
    const auto afc_first = json::array({"AFC", "AFC_OpenAMS AMS_1", "oams_manager"});
    const auto oams_first = json::array({"oams_manager", "AFC_OpenAMS AMS_1", "AFC"});
    for (const auto& objects : {afc_first, oams_first}) {
        helix::PrinterDiscovery discovery;
        discovery.parse_objects(objects);

        CHECK(discovery.mmu_type() == AmsType::AFC);
        CHECK(discovery.claim_status_query().empty());
        discovery.settle_status_claims(
            json{{"oams_manager", {{"api_version", 1}, {"schema", "openams.manager"}}}});
        CHECK(discovery.mmu_type() == AmsType::AFC);
        REQUIRE(discovery.detected_ams_systems().size() == 1);
        CHECK(discovery.detected_ams_systems()[0].type == AmsType::AFC);
    }
}

// Status model

TEST_CASE_METHOD(HelixTestFixture, "OpenAMS publishes its FPS as a one-sided pressure",
                 "[ams][openams]") {
    OpenAmsHarness backend;
    using Status = helix::ui::ClogMeterStatus;
    struct Row {
        const char* name;
        float pressure;
        json set_point;
        bool loaded;
        int value_pct;
        int target_pct;               // -1: no tick
        std::optional<Status> status; // unset when not checked
    };
    const std::vector<Row> rows{
        {"above set_point", 0.62f, 0.5, true, 62, 50, std::nullopt},
        {"below set_point", 0.3f, 0.5, true, 30, 50, Status::Ok},
        {"no set_point", 0.62f, nullptr, true, 62, -1, std::nullopt},
        {"empty gauge on a loaded lane", 0.03f, 0.5, true, 3, 50, Status::Warning},
        {"empty gauge on an idle lane", 0.03f, 0.5, false, 3, 50, Status::Ok},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        json m = row.loaded ? manager(json::array({lane("loaded", "T1", 2)}))
                            : manager(json::array({lane("unloaded")}));
        m["lanes"][0]["pressure"] = row.pressure;
        m["lanes"][0]["set_point"] = row.set_point;
        backend.feed(m);
        const auto info = backend.get_system_info();
        // The sensor is compression only and never reaches the two-ended scale.
        CHECK(info.pressure_sensor_bias() <= -1.5f);
        CHECK(info.units[0].buffer_health->fps_reported);
        CHECK(info.units[0].buffer_health->filament_loaded == row.loaded);
        const auto r = helix::buffer_reading(info, 0);
        CHECK(r.is_fill());
        CHECK(r.bias == 0.0f);
        CHECK(r.value_pct == row.value_pct);
        CHECK(r.target_pct == row.target_pct);
        CHECK(r.text_only() == (row.target_pct < 0));
        if (row.status) {
            CHECK(r.status == *row.status);
        }
    }

    // Several lanes: the one feeding the current slot wins the system view, and
    // each unit's own view draws its own lane.
    json m = manager(json::array({lane("unloaded"), lane("loaded", "T3", 9)}));
    m["lanes"][0]["pressure"] = 0.9;
    m["lanes"][0]["set_point"] = 0.5;
    m["lanes"][1]["id"] = "fps2";
    m["lanes"][1]["pressure"] = 0.3;
    m["lanes"][1]["set_point"] = 0.5;
    m["units"].push_back(json{{"id", "2"},
                              {"name", "unit2"},
                              {"kind", "oams"},
                              {"topology", "hub"},
                              {"lane", "fps2"},
                              {"connected", true},
                              {"slots", json::array({slot(9, 0, true, true)})}});
    m["groups"].push_back(json{{"name", "T3"}, {"lane", "fps2"}, {"slots", {9}}});
    backend.feed(m);

    const auto info = backend.get_system_info();
    REQUIRE(info.units.size() == 2);
    REQUIRE(info.current_slot == 4);
    CHECK(helix::buffer_reading(info, -1).value_pct == 30);
    CHECK(helix::buffer_reading(info, 0).value_pct == 90);
    CHECK(helix::buffer_reading(info, 0).status == Status::Warning);
    CHECK(helix::buffer_reading(info, 1).value_pct == 30);
}

TEST_CASE_METHOD(HelixTestFixture, "OpenAMS keeps the snapshot across partial status updates",
                 "[ams][openams]") {
    OpenAmsHarness backend;
    backend.feed(loaded_manager());
    backend.feed(json{{"lanes", json::array({lane("unloading", "T1", 2)})}});

    const auto info = backend.get_system_info();
    CHECK(info.total_slots == 4);
    CHECK(info.action == AmsAction::UNLOADING);

    // Units on different paths make the system MIXED; the backend applies what the
    // snapshot read.
    OpenAmsHarness mixed;
    auto status = loaded_manager();
    status["units"][1]["topology"] = "linear";
    mixed.feed(status);
    CHECK(mixed.get_topology() == PathTopology::MIXED);
}

TEST_CASE_METHOD(HelixTestFixture, "OpenAMS without a supported API presents nothing, not an error",
                 "[ams][openams]") {
    OpenAmsHarness backend;

    SECTION("a manager that predates the API") {
        backend.feed(json{{"current_group", "T0"}});
    }
    SECTION("an unknown API version") {
        json m = manager();
        m["api_version"] = 2;
        backend.feed(m);
    }

    const auto info = backend.get_system_info();
    CHECK(info.total_slots == 0);
    CHECK(info.units.empty());
    CHECK(info.action == AmsAction::IDLE);
    CHECK(info.operation_detail.empty());
    CHECK(backend.load_filament(0).result != AmsResult::SUCCESS);
    CHECK(backend.operations.empty());
}

// Load and tool change, through the public entry points

TEST_CASE_METHOD(HelixTestFixture, "OpenAMS load dispatches the advertised command and completes",
                 "[ams][openams]") {
    OpenAmsHarness backend;
    backend.feed(manager());

    REQUIRE(backend.load_filament(1).success());
    CHECK(backend.operations == std::vector<std::string>{"OPENAMS_LOAD GROUP=T0 SLOT=1"});
    CHECK(backend.get_current_action() == AmsAction::LOADING);
    CHECK(backend.get_system_info().pending_target_slot == 1);

    backend.events.clear();
    backend.complete_operation();

    CHECK(backend.get_current_action() == AmsAction::IDLE);
    CHECK(backend.get_system_info().pending_target_slot == -1);
    CHECK(std::find(backend.events.begin(), backend.events.end(),
                    helix::AmsBackend::kEventLoadComplete) != backend.events.end());
}

TEST_CASE_METHOD(HelixTestFixture, "OpenAMS drops its dispatched load on a Klipper restart",
                 "[ams][openams][klipper_restart_expiry]") {
    OpenAmsHarness backend;
    backend.feed(manager());
    REQUIRE(backend.load_filament(1).success());
    REQUIRE(backend.get_current_action() == AmsAction::LOADING);

    backend.on_klipper_restarted();
    helix::ui::UpdateQueue::instance().drain();
    CHECK(backend.get_current_action() == AmsAction::IDLE);

    // The next frame must not re-raise the dispatched action over what the
    // manager reports.
    backend.feed(manager());
    CHECK(backend.get_current_action() == AmsAction::IDLE);
    CHECK(backend.get_system_info().pending_target_slot == -1);

    // Nor does the dispatched command's late answer report an outcome.
    backend.events.clear();
    backend.complete_operation();
    CHECK(std::find(backend.events.begin(), backend.events.end(),
                    helix::AmsBackend::kEventLoadComplete) == backend.events.end());
}

TEST_CASE_METHOD(HelixTestFixture, "OpenAMS load failure unwinds and keeps the reason",
                 "[ams][openams]") {
    OpenAmsHarness backend;
    backend.feed(manager());

    REQUIRE(backend.load_filament(2).success());
    backend.events.clear();
    backend.fail_operation("OpenAMS slot 2 is not ready");

    auto info = backend.get_system_info();
    CHECK(info.action == AmsAction::IDLE);
    CHECK(info.pending_target_slot == -1);
    CHECK(info.operation_detail == "OpenAMS slot 2 is not ready");
    CHECK(std::find(backend.events.begin(), backend.events.end(),
                    helix::AmsBackend::kEventLoadComplete) == backend.events.end());

    // The reason survives the next frame, and clear_fault() retires it.
    backend.feed(json{{"ready", true}});
    CHECK(backend.get_system_info().operation_detail == "OpenAMS slot 2 is not ready");
    REQUIRE(backend.clear_fault(-1).success());
    CHECK(backend.get_system_info().operation_detail.empty());

    // A new operation is accepted once the failed one has unwound.
    REQUIRE(backend.load_filament(2).success());
    CHECK(backend.operations.size() == 2);
}

TEST_CASE_METHOD(HelixTestFixture, "OpenAMS unwinds when the load cannot be sent",
                 "[ams][openams]") {
    OpenAmsHarness backend;
    backend.feed(manager());
    backend.send_succeeds = false;

    CHECK_FALSE(backend.load_filament(1).success());
    CHECK(backend.get_current_action() == AmsAction::IDLE);
    CHECK(backend.get_system_info().pending_target_slot == -1);
}

TEST_CASE_METHOD(HelixTestFixture, "OpenAMS refuses to load a slot with no spool ready",
                 "[ams][openams]") {
    OpenAmsHarness backend;
    backend.feed(manager());

    CHECK(backend.load_filament(0).result == AmsResult::SLOT_NOT_AVAILABLE);
    CHECK(backend.operations.empty());
    CHECK(backend.get_current_action() == AmsAction::IDLE);
}

TEST_CASE_METHOD(HelixTestFixture, "OpenAMS tool change picks a ready slot in the tool's group",
                 "[ams][openams]") {
    OpenAmsHarness backend;

    SECTION("the first member with a spool ready, skipping an empty bay") {
        backend.feed(manager());
        REQUIRE(backend.change_tool(0).success());
        CHECK(backend.operations == std::vector<std::string>{"OPENAMS_LOAD GROUP=T0 SLOT=1"});
    }

    SECTION("the member already loaded, over an earlier ready one") {
        json m = manager(json::array({lane("loaded", "T0", 1)}));
        m["units"][0]["slots"][0]["ready"] = true;
        m["units"][0]["slots"][1]["loaded"] = true;
        backend.feed(m);
        REQUIRE(backend.change_tool(0).success());
        CHECK(backend.operations == std::vector<std::string>{"OPENAMS_LOAD GROUP=T0 SLOT=1"});
    }

    SECTION("no member ready refuses without sending") {
        json m = manager();
        m["units"][0]["slots"][1]["ready"] = false;
        backend.feed(m);
        CHECK(backend.change_tool(0).result == AmsResult::SLOT_NOT_AVAILABLE);
        CHECK(backend.operations.empty());
    }

    SECTION("a tool with no group refuses without sending") {
        backend.feed(manager());
        CHECK(backend.change_tool(7).result == AmsResult::INVALID_TOOL);
        CHECK(backend.operations.empty());
    }
}

TEST_CASE_METHOD(HelixTestFixture, "OpenAMS refuses every action while the manager is not ready",
                 "[ams][openams]") {
    OpenAmsHarness backend;
    json m = loaded_manager();
    m["ready"] = false;
    backend.feed(m);

    // Status is still shown.
    CHECK(backend.get_system_info().total_slots == 4);
    CHECK(backend.load_filament(1).result == AmsResult::WRONG_STATE);
    CHECK(backend.change_tool(0).result == AmsResult::WRONG_STATE);
    CHECK(backend.unload_filament(2).result == AmsResult::WRONG_STATE);
    CHECK(backend.operations.empty());
}

// Missing commands disable only their own action

TEST_CASE_METHOD(HelixTestFixture, "OpenAMS refuses only what a missing command drops",
                 "[ams][openams][commands]") {
    const auto without = [](json commands, std::initializer_list<const char*> missing) {
        for (const char* key : missing) {
            commands.erase(key);
        }
        return commands;
    };
    const auto refused_without_macro_names = [](const helix::AmsError& result) {
        CHECK(result.result == AmsResult::NOT_SUPPORTED);
        CHECK(result.technical_msg.find("oams_macros") == std::string::npos);
        CHECK(result.technical_msg.find("OPENAMS_") == std::string::npos);
    };

    { // no load: status and unload still work
        OpenAmsHarness backend;
        backend.feed(loaded_manager(without(all_commands(), {"load"})));
        CHECK(backend.get_system_info().total_slots == 4);
        refused_without_macro_names(backend.load_filament(1));
        CHECK(backend.change_tool(0).result == AmsResult::NOT_SUPPORTED);
        CHECK(backend.operations.empty());
        CHECK(backend.can_unload_from_toolhead(2));
        REQUIRE(backend.unload_filament(2).success());
        CHECK(backend.operations == std::vector<std::string>{"OPENAMS_UNLOAD FPS=fps"});
        backend.complete_operation();
        CHECK(std::find(backend.events.begin(), backend.events.end(),
                        helix::AmsBackend::kEventUnloadComplete) != backend.events.end());
        CHECK(backend.reset_available());
        CHECK(backend.recover_available());
        REQUIRE(backend.reset().success());
        CHECK(backend.commands == std::vector<std::string>{"OAMSM_CLEAR_ERRORS"});
    }
    { // no unload: an empty lane still loads
        OpenAmsHarness backend;
        const json commands = without(all_commands(), {"unload"});
        backend.feed(loaded_manager(commands));
        CHECK_FALSE(backend.can_unload_from_toolhead(2));
        refused_without_macro_names(backend.unload_filament(2));
        CHECK(backend.operations.empty());
        backend.feed(manager(json::array({lane("unloaded")}), commands));
        REQUIRE(backend.load_filament(1).success());
    }
    { // neither load nor unload, under the toolhead command names
        OpenAmsHarness backend;
        backend.feed(shared_manager(0, without(toolhead_commands(), {"load", "unload"})));
        refused_without_macro_names(backend.load_filament(2));
        refused_without_macro_names(backend.unload_filament(0));
    }
    { // no reset or cancel
        OpenAmsHarness backend;
        backend.feed(manager(json::array({lane("loading", "T1", nullptr)}),
                             without(all_commands(), {"reset", "cancel"})));
        CHECK_FALSE(backend.reset_available());
        CHECK_FALSE(backend.recover_available());
        CHECK(backend.reset().result == AmsResult::NOT_SUPPORTED);
        CHECK(backend.cancel().result == AmsResult::NOT_SUPPORTED);
        CHECK(backend.commands.empty());
    }
}

// Cancel

TEST_CASE_METHOD(HelixTestFixture, "OpenAMS offers Abort and cancels only what cancel can reach",
                 "[ams][openams]") {
    OpenAmsHarness backend;
    backend.feed(manager());
    CHECK(backend.can_cancel_operation());

    // A load started here holds the G-code queue: nothing can cancel it, and
    // our own record of it is untouched.
    REQUIRE(backend.load_filament(1).success());
    CHECK_FALSE(backend.can_cancel_operation());
    backend.feed(json{{"lanes", json::array({lane("loading", "T0", nullptr)})}});
    CHECK(backend.cancel().result == AmsResult::BUSY);
    CHECK(backend.commands.empty());
    CHECK(backend.get_current_action() == AmsAction::LOADING);
    CHECK(backend.get_system_info().pending_target_slot == 1);
    backend.complete_operation();

    // With nothing running, cancel sends nothing.
    backend.feed(loaded_manager());
    CHECK(backend.can_cancel_operation());
    REQUIRE(backend.get_current_action() == AmsAction::IDLE);
    CHECK(backend.cancel().success());
    CHECK(backend.commands.empty());

    // A load the manager runs on its own is reachable.
    backend.feed(manager(json::array({lane("loading", "T1", nullptr)})));
    REQUIRE(backend.cancel().success());
    CHECK(backend.commands == std::vector<std::string>{"OAMSM_LOAD_FILAMENT_CANCEL"});

    json no_cancel = all_commands();
    no_cancel.erase("cancel");
    backend.feed(manager(json::array({lane("loading", "T1", nullptr)}), no_cancel));
    CHECK_FALSE(backend.can_cancel_operation());
}

// Slot identity persistence

TEST_CASE_METHOD(HelixTestFixture, "OpenAMS persists metered weight and clears slot metadata",
                 "[ams][openams][filament_slot_override]") {
    TmpCacheDir tmp("persist");
    MockPrinter mock_printer;
    auto& api = mock_printer.api;

    OpenAmsHarness backend(&api);
    auto store = std::make_unique<helix::ams::FilamentSlotOverrideStore>(&api, "openams");
    helix::OpenAmsTestAccess::inject_override_store(backend, std::move(store));
    backend.feed(manager());

    helix::ams::FilamentSlotOverride ovr;
    ovr.brand = "Polymaker";
    ovr.material = "PLA";
    ovr.color_rgb = 0xFF5500;
    ovr.spoolman_id = 42;
    ovr.total_weight_g = 1000.0f;
    ovr.remaining_weight_g = 800.0f;
    helix::OpenAmsTestAccess::seed_override(backend, 1, ovr);

    backend.update_slot_weight(1, 640.0f, 1000.0f, /*persist=*/true);

    auto stored = helix::OpenAmsTestAccess::get_override(backend, 1);
    REQUIRE(stored.has_value());
    CHECK(stored->remaining_weight_g == 640.0f);
    CHECK(stored->brand == "Polymaker");
    const json record = mock_printer.client.mock_db_get("lane_data", "lane2");
    REQUIRE(record.is_object());
    CHECK(record.value("remaining_weight_g", -1.0f) == 640.0f);

    backend.clear_slot_override(1);

    CHECK_FALSE(helix::OpenAmsTestAccess::get_override(backend, 1).has_value());
    CHECK(mock_printer.client.mock_db_get("lane_data", "lane2").is_null());
    const auto info = backend.get_slot_info(1);
    CHECK(info.brand.empty());
    CHECK(info.material.empty());
    CHECK(info.spoolman_id == 0);
    CHECK(info.color_rgb == helix::kAmsDefaultSlotColor);
    CHECK(info.remaining_weight_g < 0.0f);
}

TEST_CASE_METHOD(LVGLUITestFixture,
                 "OpenAMS asks about a spool inserted into an observed empty slot, not a clear",
                 "[ams][openams][filament_slot_override][1710]") {
    // OpenAMS reads nothing off a spool, so an insert has no evidence either
    // way: the record stays and the user is asked. Tapping Clear clears it.
    TmpCacheDir tmp("insert_notice");
    MockPrinter mock_printer;
    auto& api = mock_printer.api;

    helix::test::RegisteredBackend<OpenAmsHarness> backend_reg(&api);
    OpenAmsHarness& backend = *backend_reg;
    auto store = std::make_unique<helix::ams::FilamentSlotOverrideStore>(&api, "openams");
    helix::OpenAmsTestAccess::inject_override_store(backend, std::move(store));

    // Every bay carries details, so any insert the backend judged would ask.
    mock_printer.client.mock_db_set(
        "lane_data", "lane2",
        json{{"vendor", "Polymaker"}, {"material", "PLA"}, {"color", "#FF5500"}});
    helix::ams::FilamentSlotOverride ovr;
    ovr.brand = "Polymaker";
    ovr.material = "PLA";
    ovr.color_rgb = 0xFF5500;
    helix::OpenAmsTestAccess::seed_override(backend, 1, ovr);
    for (int bay = 0; bay < 4; ++bay) {
        helix::test::file_override_as_lane_records(backend, bay, ovr);
    }

    std::vector<std::pair<ToastSeverity, std::string>> toasts;
    helix::ui::set_test_toast_hook([&](ToastSeverity severity, const std::string& msg, uint32_t) {
        toasts.emplace_back(severity, msg);
    });
    const auto feed = [&](const json& frame) {
        backend.feed(frame);
        helix::ui::UpdateQueue::instance().drain();
    };

    // The first frame is a baseline: bay 0 empty, bays 1-3 holding a spool.
    feed(manager());
    CHECK(toasts.empty());

    json emptied = manager();
    emptied["units"][0]["slots"][1]["ready"] = false;
    feed(emptied);
    CHECK(toasts.empty()); // a spool leaving is not an insert

    feed(manager());
    REQUIRE(toasts.size() == 1);
    CHECK(toasts[0].first == ToastSeverity::INFO);
    CHECK(helix::OpenAmsTestAccess::get_override(backend, 1).has_value());

    // Frames that keep the spool present never ask again.
    feed(manager());
    CHECK(toasts.size() == 1);

    REQUIRE(helix::ui::fire_last_toast_action());
    helix::ui::UpdateQueue::instance().drain();
    CHECK_FALSE(helix::OpenAmsTestAccess::get_override(backend, 1).has_value());
    CHECK(mock_printer.client.mock_db_get("lane_data", "lane2").is_null());

    // Empty readings from an offline unit or an unready manager judge nothing:
    // the bays come back as they were and nothing was inserted.
    for (const bool offline : {true, false}) {
        CAPTURE(offline);
        json unread = manager();
        for (auto& bay : unread["units"][0]["slots"]) {
            bay["ready"] = false;
        }
        if (offline) {
            unread["units"][0]["connected"] = false;
        } else {
            unread["ready"] = false;
        }
        feed(unread);
        feed(manager());
        CHECK(toasts.size() == 1);
    }

    // Bay 0 was last read empty, so a spool there now is still an insert.
    json inserted = manager();
    inserted["units"][0]["slots"][0]["ready"] = true;
    feed(inserted);
    CHECK(toasts.size() == 2);

    helix::ui::set_test_toast_hook(nullptr);
}

TEST_CASE_METHOD(HelixTestFixture, "OpenAMS only highlights a path error when an error is reported",
                 "[ams][openams]") {
    OpenAmsHarness backend;
    for (const char* state : {"idle", "loaded", "loading", "unloading"}) {
        CAPTURE(state);
        backend.feed(manager(json::array({lane(state, "T1", 2)})));
        CHECK(backend.infer_error_segment() == helix::PathSegment::NONE);
    }
    json errored = loaded_manager();
    errored["lanes"] = json::array({lane("error", "T1", 2)});
    backend.feed(errored);
    CHECK(backend.infer_error_segment() == helix::PathSegment::NOZZLE);
    backend.feed(loaded_manager());
    CHECK(backend.infer_error_segment() == helix::PathSegment::NONE);

    OpenAmsHarness pending;
    pending.feed(manager());
    REQUIRE(pending.load_filament(1).success());
    CHECK(pending.infer_error_segment() == helix::PathSegment::NONE);
    pending.feed(manager(json::array({lane("error", "T1", 2)})));
    CHECK(pending.infer_error_segment() == helix::PathSegment::OUTPUT);
}

// Two units on one lane: an AMS HT (slot 0) and an AMS 2 Pro (slots 1-4)

TEST_CASE_METHOD(HelixTestFixture, "OpenAMS units share a hub and its FPS only on one lane",
                 "[ams][openams][shared_hub]") {
    for (bool extras : {false, true}) {
        CAPTURE(extras);
        OpenAmsHarness backend;
        backend.feed(shared_manager(0, all_commands(), extras));
        const auto info = backend.get_system_info();
        REQUIRE(info.units.size() == 2);
        CHECK(info.units[0].hub_id == "fps");
        CHECK(info.units[1].hub_id == "fps");

        const auto layout = ams_draw::compute_system_tool_layout(info, &backend);
        CHECK(layout.total_physical_tools == 1);
        CHECK(layout.units[0].first_physical_tool == layout.units[1].first_physical_tool);

        // The whole-system view and each unit's own view.
        for (int unit : {-1, 0, 1}) {
            CAPTURE(unit);
            const auto box = helix::ui::ams_detail_buffer_box(info, unit);
            CHECK(box.present);
            CHECK(std::string(box.label) == "FPS");
        }
    }

    { // a manager that publishes no pressure draws no FPS
        OpenAmsHarness backend;
        json m = shared_manager(0);
        m["lanes"][0].erase("pressure");
        backend.feed(m);
        CHECK_FALSE(helix::ui::ams_detail_buffer_box(backend.get_system_info(), -1).present);
    }

    // Two lanes are two hubs and two toolheads, each badged by its extruder.
    OpenAmsHarness backend;
    json m = shared_manager(0, all_commands(), true);
    m["units"][1]["lane"] = "fps2";
    for (auto& g : m["groups"]) {
        if (g["name"] != "T0") {
            g["lane"] = "fps2";
        }
    }
    json second = lane("unloaded");
    second["id"] = "fps2";
    m["lanes"].push_back(second);
    m["lanes_by_fps"]["fps2"] = {{"op", "idle"}, {"extruder", "extruder1"}};
    backend.feed(m);

    const auto info = backend.get_system_info();
    REQUIRE(info.units.size() == 2);
    CHECK(info.units[0].hub_id != info.units[1].hub_id);
    CHECK(info.units[0].slots[0].extruder_name == "extruder");
    for (const auto& slot : info.units[1].slots) {
        CHECK(slot.extruder_name == "extruder1");
    }
    const auto layout = ams_draw::compute_system_tool_layout(info, &backend);
    CHECK(layout.total_physical_tools == 2);
    CHECK(layout.physical_to_extruder_name == std::vector<std::string>{"extruder", "extruder1"});

    OpenAmsHarness legacy; // a manager without lanes_by_fps names none
    legacy.feed(shared_manager(0));
    CHECK(legacy.get_system_info().units[0].slots[0].extruder_name.empty());
}
