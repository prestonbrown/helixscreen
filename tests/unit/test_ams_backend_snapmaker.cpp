// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../test_helpers/mock_printer.h"
#include "../test_helpers/printer_state_test_access.h"
#include "../test_helpers/scoped_env.h"
#include "../test_helpers/snapmaker_test_access.h"
#include "../test_helpers/snapmaker_test_fixtures.h"
#include "../test_helpers/step_operation_helpers.h"
#include "../test_helpers/toast_log.h"
#include "../ui_test_utils.h"
#include "ams_backend_afc.h"
#include "ams_backend_mock.h"
#include "ams_backend_snapmaker.h"
#include "ams_bypass_policy.h"
#include "ams_state.h"
#include "ams_step_operation.h"
#include "ams_types.h"
#include "app_globals.h"
#include "core/update_queue.h"
#include "display_numbering.h"
#include "filament_op_execute.h"
#include "filament_slot_override_store.h"
#include "lvgl.h"
#include "lvgl_ui_test_fixture.h"
#include "mock/moonraker_client_mock_impl.h"
#include "moonraker_api_mock.h"
#include "moonraker_client_mock.h"
#include "post_op_cooldown_manager.h"
#include "printer_state.h"
#include "snapmaker_nozzle_offset.h"
#include "spoolman_types.h" // SpoolInfo + apply_spool_to_slot (the picker-side writer)
#include "test_helpers/backend_harness.h"
#include "test_helpers/registered_backend.h"
#include "test_helpers/scoped_language.h"
#include "test_helpers/seeded_override.h"
#include "tool_state.h"

#include <optional>
#include <string>
#include <unistd.h>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using namespace helix::printer;
using namespace helix;

using helix::test::answers;
using helix::test::CapturingSnapmakerBackend;
using helix::test::feed_with_action;
using helix::test::json;
using helix::test::LoadAnswers;
using helix::test::make_feed_status;
using helix::test::merged;
using helix::test::SnapmakerFixture;
using helix::test::t3_feed;
using helix::test::t3_picked;
using helix::test::t3_switch;

TEST_CASE_METHOD(SnapmakerFixture, "AmsBackendSnapmaker construction", "[ams][snapmaker]") {
    AmsBackendSnapmaker backend(nullptr, nullptr);
    CHECK(backend.get_type() == AmsType::SNAPMAKER);
    CHECK(backend.get_topology() == PathTopology::PARALLEL);
    const auto info = backend.get_system_info();
    CHECK(info.type_name == "Snapmaker SnapSwap");
    CHECK(info.total_slots == 4);
    REQUIRE(info.units.size() == 1);
    CHECK(info.units[0].slot_count == 4);
    // 1:1, which gates the 2D toolpath colors.
    CHECK(info.tool_to_slot_map == std::vector<int>{0, 1, 2, 3});
    // No cutter: the swap stepper omits the "Cut & retract" tip step.
    CHECK(info.tip_method == TipMethod::NONE);
    // Each head has its own path, so there is no bypass to offer.
    CHECK_FALSE(info.supports_bypass);
    CHECK_FALSE(helix::bypass_override_offered(info));
}

// Operation Step Model Tests

TEST_CASE_METHOD(SnapmakerFixture, "Snapmaker steps follow the firmware's per-direction sequence",
                 "[ams][snapmaker][stepmodel][coarse]") {
    helix::test::RegisteredBackend<AmsBackendSnapmaker> backend_reg(nullptr, nullptr);
    AmsBackendSnapmaker& backend = *backend_reg;
    constexpr auto L = AmsAction::LOADING;
    constexpr auto U = AmsAction::UNLOADING;
    constexpr auto H = AmsAction::HEATING;

    struct Row {
        const char* label;
        AmsAction action;
    };
    // filament_feed.py sets the load phases in this order.
    const std::vector<Row> load{{"Home", L},        {"Select", L},  {"Feed filament", L},
                                {"Heat nozzle", H}, {"Extrude", L}, {"Purge", AmsAction::PURGING}};
    const std::vector<Row> unload{{"Home", U}, {"Select", U}, {"Heat nozzle", H}, {"Retract", U}};
    for (auto op :
         {StepOperationType::LOAD_FRESH, StepOperationType::LOAD_SWAP, StepOperationType::UNLOAD}) {
        CAPTURE(static_cast<int>(op));
        const auto& rows = op == StepOperationType::UNLOAD ? unload : load;
        const auto model = operation_step_model(backend, op);
        REQUIRE(model.steps.size() == rows.size());
        const int count = static_cast<int>(rows.size());
        for (int i = 0; i < count; ++i) {
            CAPTURE(i);
            const auto& step = model.steps[static_cast<size_t>(i)];
            CHECK(std::string(step.label) == rows[static_cast<size_t>(i)].label);
            // The firmware operation_phase index the classifier emits.
            CHECK(step.phase_id == i);
            // Only the Heat step shows a live nozzle temperature.
            CHECK(step.live_temp == (rows[static_cast<size_t>(i)].action == H));
            CHECK(model.action_at(i) == rows[static_cast<size_t>(i)].action);
        }
        CHECK_FALSE(model.action_at(-1).has_value());
        CHECK_FALSE(model.action_at(count).has_value());
        // The current step comes from the firmware's phase subject.
        CHECK(operation_step_index_subject(backend, op) ==
              AmsState::instance().get_ams_operation_phase_subject());
    }
}

// Filament Operation Command Tests

// INNER_FILAMENT_UNLOAD is the leaf macro inside the firmware's feed state
// machine; emitting it directly skips the transitions aftermarket feeders hook
// (prestonbrown/helixscreen#974). FEED_AUTO with neither LOAD nor UNLOAD
// returns silently, and T<n> seats the carriage without feeding.
TEST_CASE_METHOD(SnapmakerFixture, "Snapmaker load and unload route through AUTO_FEEDING",
                 "[ams][snapmaker][load][unload]") {
    enum class Op { Load, Unload, UnloadActive };
    struct Row {
        const char* name;
        Op op;
        int slot; // asked for, or the loaded slot for UnloadActive (-1 = none)
        const char* sent;
    };
    for (const Row& row : {
             Row{"load", Op::Load, 2, "AUTO_FEEDING EXTRUDER=2 LOAD=1"},
             Row{"unload", Op::Unload, 2, "AUTO_FEEDING EXTRUDER=2 UNLOAD=1"},
             Row{"unload the loaded slot", Op::UnloadActive, 1, "AUTO_FEEDING EXTRUDER=1 UNLOAD=1"},
             // Never EXTRUDER=0 from a stale current slot (U1 field bug).
             Row{"unload with T3 loaded", Op::UnloadActive, 3, "AUTO_FEEDING EXTRUDER=3 UNLOAD=1"},
             Row{"nothing loaded leaves it to the firmware", Op::UnloadActive, -1,
                 "INNER_FILAMENT_UNLOAD"},
         }) {
        INFO(row.name);
        helix::test::StartedBackend<CapturingSnapmakerBackend> backend;
        if (row.op == Op::UnloadActive && row.slot >= 0) {
            backend.set_loaded_slot(row.slot);
        }
        const auto err = row.op == Op::Load     ? backend.load_filament(row.slot)
                         : row.op == Op::Unload ? backend.unload_filament(row.slot)
                                                : backend.unload_active_filament();
        REQUIRE(err.success());
        CHECK(backend.captured_gcodes == std::vector<std::string>{row.sent});
    }
}

TEST_CASE_METHOD(SnapmakerFixture,
                 "Snapmaker can_unload_from_toolhead offers unload for every loaded toolhead",
                 "[ams][snapmaker][unload]") {
    helix::test::RegisteredWired<AmsBackendSnapmaker> backend_reg;
    auto& backend = *backend_reg;

    // Slot 0 active, slots 1 and 3 loaded on their own heads, slot 2 empty.
    backend.fire_status(
        json{{"toolhead", {{"extruder", "extruder"}}},
             {"print_task_config", {{"filament_exist", json::array({true, true, false, true})}}}});
    for (int e = 0; e < 4; ++e) {
        backend.fire_status(make_feed_status(e, e == 2 ? "wait_insert" : "load_finish", e != 2));
    }
    REQUIRE(backend.get_slot_info(0).status == SlotStatus::LOADED);
    REQUIRE(backend.get_slot_info(1).status == SlotStatus::AVAILABLE);
    REQUIRE(backend.get_slot_info(2).status == SlotStatus::EMPTY);
    for (int e = 0; e < 4; ++e) {
        CAPTURE(e);
        CHECK(backend.can_unload_from_toolhead(e) == (e != 2));
    }
}

// The firmware reports channel_error "no_filament" for every lane sitting empty,
// including a lane left unloaded on purpose for a multi-colour print. That idle
// empty lane must not latch the backend into Error. A lane mid-load, or the
// active lane, still raises it.
TEST_CASE_METHOD(SnapmakerFixture, "Snapmaker channel_error raises Error only on a lane in use",
                 "[ams][snapmaker]") {
    const auto lane = [](bool detected, const char* state, const char* error) {
        return json{{"filament_detected", detected},
                    {"channel_state", state},
                    {"channel_error", error},
                    {"module_exist", true},
                    {"disable_auto", false}};
    };
    struct Row {
        const char* name;
        int active; // current slot (-1 = none)
        json feed;
        bool error;
        const char* detail; // exact; "" = empty; nullptr = contains "Feeder 2: No filament"
    };
    const Row rows[] = {
        {"an idle empty lane between two loaded ones", -1,
         json{{"extruder0", lane(true, "inited", "ok")},
              {"extruder1", lane(false, "wait_insert", "no_filament")},
              {"extruder2", lane(true, "inited", "ok")}},
         false, ""},
        // Mapped to authored copy spelled with lane_label() ("Feeder N").
        {"a lane mid-load", -1, json{{"extruder1", lane(false, "load_heating", "no_filament")}},
         true, nullptr},
        // An unknown token passes through so a novel error is never hidden.
        {"the active lane while idle", 0, json{{"extruder0", lane(false, "inited", "some_fault")}},
         true, "some_fault"},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        helix::test::RegisteredWired<AmsBackendSnapmaker> backend_reg;
        auto& backend = *backend_reg;
        if (row.active >= 0)
            SnapmakerTestAccess::set_current_slot(backend, row.active);
        backend.fire_status(json{{"filament_feed left", row.feed}});

        const auto info = backend.get_system_info();
        CHECK((info.action == AmsAction::ERROR) == row.error);
        CHECK(backend.live_fault_text({}).has_value() ==
              (row.error && row.detail != nullptr && *row.detail));
        if (row.detail == nullptr)
            CHECK(info.operation_detail.find("Feeder 2: No filament") != std::string::npos);
        else
            CHECK(info.operation_detail == row.detail);
        if (row.detail == nullptr) {
            // A standing fault re-words on a language switch with no new frame.
            ScopedLanguage fr("fr");
            backend.refresh_translated_texts();
            CHECK(backend.get_system_info().operation_detail.find("Pas de filament") !=
                  std::string::npos);
        }
    }

    // The live report ends with the fault: the action stays ERROR after the
    // channel reads ok again, and an empty active feeder is no fault at all.
    {
        helix::test::RegisteredWired<AmsBackendSnapmaker> live_reg;
        SnapmakerTestAccess::set_current_slot(*live_reg, 0);
        live_reg->fire_status(
            json{{"filament_feed left", json{{"extruder0", lane(true, "inited", "jam")}}}});
        CHECK(live_reg->live_fault_text({}).has_value());
        CHECK(live_reg->live_fault_text({0}).has_value());
        CHECK_FALSE(live_reg->live_fault_text({1, 2}).has_value()); // heads the print skips
        // A head whose feeder has Auto loading off is loaded by hand.
        live_reg->fire_status(
            json{{"filament_feed left", json{{"extruder0", {{"disable_auto", true}}}}}});
        CHECK_FALSE(live_reg->live_fault_text({}).has_value());
        live_reg->fire_status(
            json{{"filament_feed left", json{{"extruder0", {{"disable_auto", false}}}}}});
        live_reg->fire_status(
            json{{"filament_feed left", json{{"extruder0", lane(true, "inited", "ok")}}}});
        CHECK(live_reg->get_system_info().action == AmsAction::ERROR);
        CHECK_FALSE(live_reg->live_fault_text({}).has_value());
        live_reg->fire_status(json{
            {"filament_feed left", json{{"extruder0", lane(false, "inited", "no_filament")}}}});
        CHECK_FALSE(live_reg->live_fault_text({}).has_value());
    }

    // A failed preload on an idle, empty, inactive lane stays quiet.
    helix::test::RegisteredWired<AmsBackendSnapmaker> backend_reg;
    SnapmakerTestAccess::set_current_slot(*backend_reg, 0);
    backend_reg->fire_status(make_feed_status(2, "preload_fail", false));
    CHECK(backend_reg->get_system_info().action != AmsAction::ERROR);
}

TEST_CASE_METHOD(SnapmakerFixture, "Snapmaker ends an operation only on its own outcome",
                 "[ams][snapmaker][unload][action_state][klipper_restart_expiry]") {
    // Head 3's frames in order. A null channel is a Klipper restart, a null
    // outcome a delta that omits channel_action_state.
    struct Step {
        const char* channel;
        const char* outcome;
        bool detected;
        std::optional<AmsAction> action; // checked after this frame
    };
    struct Row {
        const char* name;
        bool current; // head 3 is the current slot and tool
        std::vector<Step> steps;
        int unloaded; // -1 unchecked, else was_slot_recently_unloaded(3)
    };
    constexpr auto Idle = AmsAction::IDLE;
    constexpr auto Unloading = AmsAction::UNLOADING;
    constexpr auto Loading = AmsAction::LOADING;
    constexpr auto Error = AmsAction::ERROR;
    const std::optional<AmsAction> any;
    const Step doing{"unload_doing", "unload_doing", true, Unloading};
    const Step restart{nullptr, nullptr, true, any};
    const Step finished{"unload_finish", "unload_finish", true, Idle};
    const std::vector<Row> rows{
        {"settles in one frame, spool out",
         false,
         {doing, {"wait_insert", "unload_finish", false, Idle}},
         1},
        {"settles in one frame, spool in",
         false,
         {doing, {"preload_finish", "unload_finish", true, Idle}},
         1},
        {"fails in one frame", true, {doing, {"preload_finish", "unload_fail", true, Error}}, -1},
        {"mid-heat at preload_finish",
         false,
         {{"unload_prepare", "unload_prepare", true, Unloading},
          {"preload_finish", "unload_heating", true, Unloading},
          {"preload_finish", "unload_heat_finish", true, Unloading},
          {"preload_finish", "unload_doing", true, Unloading},
          {"preload_finish", "unload_finish", true, Idle}},
         -1},
        {"a failed load from before startup",
         true,
         {{"preload_finish", "load_fail", true, Idle}},
         -1},
        {"an unload left over from before startup", false, {finished, finished}, 0},
        {"a real unload after a leftover one", false, {finished, doing, finished}, 1},
        {"a load left over from before startup",
         false,
         {{"load_finish", "load_finish", true, Idle}},
         0},
        {"first frame after a restart, finished",
         true,
         {doing, restart, {"preload_finish", "unload_finish", true, Idle}},
         0},
        {"first frame after a restart, failed",
         true,
         {doing, restart, {"preload_finish", "unload_fail", true, Idle}},
         -1},
        {"a previous op's outcome omitted",
         false,
         {{"preload_finish", "unload_finish", true, Idle},
          {"unload_doing", nullptr, true, Unloading},
          {"preload_finish", nullptr, true, Unloading}},
         0},
        {"a previous op's outcome repeated",
         false,
         {{"preload_finish", "unload_finish", true, Idle},
          {"unload_doing", nullptr, true, Unloading},
          {"preload_finish", "unload_finish", true, Unloading}},
         0},
        {"finish arrives before the channel settles",
         true,
         {doing,
          {"unload_doing", "unload_finish", true, Unloading},
          {"wait_insert", nullptr, false, Idle}},
         1},
        {"failure arrives before the channel settles",
         true,
         {doing,
          {"unload_doing", "unload_fail", true, Unloading},
          {"wait_insert", nullptr, true, Error}},
         -1},
        {"channel settles before its outcome",
         false,
         {doing,
          {"wait_insert", nullptr, false, Unloading},
          {"wait_insert", "unload_finish", false, Idle}},
         -1},
        {"a held outcome is dropped by a new op",
         false,
         {doing,
          {"unload_doing", "unload_finish", true, Unloading},
          {"load_prepare", "load_prepare", true, Loading},
          {"wait_insert", nullptr, true, Loading}},
         -1},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        AmsState::instance().clear_backends(); // forgets the last row's unload stamps
        helix::test::RegisteredWired<AmsBackendSnapmaker> backend_reg;
        auto& backend = *backend_reg;
        if (row.current) {
            SnapmakerTestAccess::set_current_slot(backend, 3);
            SnapmakerTestAccess::set_current_tool(backend, 3);
        }
        int frame = 0;
        for (const Step& step : row.steps) {
            CAPTURE(++frame);
            if (!step.channel) {
                backend.on_klipper_restarted();
                helix::ui::UpdateQueue::instance().drain_until_empty();
                continue;
            }
            backend.fire_status(step.outcome
                                    ? feed_with_action(3, step.channel, step.outcome, step.detected)
                                    : make_feed_status(3, step.channel, step.detected));
            if (step.action) {
                CHECK(backend.get_system_info().action == *step.action);
            }
        }
        if (backend.get_system_info().action == Idle) {
            CHECK(backend.get_system_info().operation_detail.empty());
        }
        if (row.unloaded >= 0) {
            CHECK(AmsState::instance().was_slot_recently_unloaded(3) == (row.unloaded == 1));
        }
    }

    // A restart does not clear a standing error.
    helix::test::StartedBackend<CapturingSnapmakerBackend> backend;
    backend.fire_status(make_feed_status(1, "load_feeding"));
    backend.fire_status(make_feed_status(1, "load_fail"));
    REQUIRE(backend.get_current_action() == Error);
    backend.on_klipper_restarted();
    CHECK(backend.get_current_action() == Error);
}

TEST_CASE_METHOD(SnapmakerFixture, "Snapmaker a spool-insert preload ends at preload_finish",
                 "[ams][snapmaker][action_state]") {
    helix::test::RegisteredWired<AmsBackendSnapmaker> backend_reg;
    auto& backend = *backend_reg;

    backend.fire_status(make_feed_status(1, "preload_prepare"));
    REQUIRE(backend.get_system_info().action == AmsAction::LOADING);

    SECTION("every step reported") {
        backend.fire_status(make_feed_status(1, "preload_feeding"));
        REQUIRE(backend.get_system_info().action == AmsAction::LOADING);
    }
    SECTION("preload_finish arrives straight from preload_prepare") {}

    backend.fire_status(make_feed_status(1, "preload_finish"));
    CHECK(backend.get_system_info().action == AmsAction::IDLE);
}

// NOZZLE is the channel_state load latch, one per head; a lane only its feeder
// port sensor sees draws down to that entry sensor.
TEST_CASE_METHOD(SnapmakerFixture, "Snapmaker draws each lane's path from its latch and sensors",
                 "[ams][snapmaker][path][entry_sensor][channel_state][parked]") {
    {
        helix::test::RegisteredWired<AmsBackendSnapmaker> backend_reg;
        auto& backend = *backend_reg;
        for (int i = 0; i < 4; i++)
            CHECK(backend.slot_has_prep_sensor(i));
        CHECK_FALSE(backend.slot_has_prep_sensor(4));
        CHECK_FALSE(backend.slot_has_prep_sensor(-1));
        CHECK(backend.get_filament_segment() == PathSegment::NONE); // no tool mounted

        for (int e : {0, 1, 3}) {
            backend.fire_status(make_feed_status(e, "load_finish"));
        }
        SnapmakerTestAccess::set_sensor_present(backend, 2, false);
        SnapmakerTestAccess::set_port_sensor_present(backend, 2, false);
        backend.fire_status(make_feed_status(2, "wait_insert", false));
        for (int e = 0; e < 4; ++e) {
            CAPTURE(e);
            CHECK(backend.get_slot_filament_segment(e) ==
                  (e == 2 ? PathSegment::NONE : PathSegment::NOZZLE));
        }

        // Retracted out of the toolhead but still in the feed tube, then gone.
        backend.fire_status(make_feed_status(1, "unload_finish"));
        SnapmakerTestAccess::set_sensor_present(backend, 1, false);
        SnapmakerTestAccess::set_port_sensor_present(backend, 1, true);
        CHECK(backend.get_slot_filament_segment(1) == PathSegment::PREP);
        SnapmakerTestAccess::set_port_sensor_present(backend, 1, false);
        CHECK(backend.get_slot_filament_segment(1) == PathSegment::NONE);
    }
    { // the mounted tool is the system path
        helix::test::RegisteredWired<AmsBackendSnapmaker> backend_reg;
        auto& backend = *backend_reg;
        backend.fire_status(merged({t3_picked(), t3_feed(), t3_switch(false)}));
        CHECK(backend.get_filament_segment() == PathSegment::PREP);
        backend.fire_status(t3_switch(true));
        CHECK(backend.get_system_info().filament_loaded);
        CHECK(backend.get_filament_segment() == PathSegment::NOZZLE);
        CHECK(backend.get_slot_filament_segment(3) == PathSegment::NOZZLE);
        backend.fire_status(t3_switch(false));
        CHECK(backend.get_slot_filament_segment(3) == PathSegment::PREP);
        backend.fire_status(make_feed_status(3, "wait_insert", false));
        SnapmakerTestAccess::set_port_sensor_present(backend, 3, false);
        CHECK(backend.get_slot_filament_segment(3) == PathSegment::NONE);
        CHECK(backend.get_filament_segment() == PathSegment::NONE);
    }
}

TEST_CASE_METHOD(SnapmakerFixture, "Snapmaker head frames decide what is loaded and offered",
                 "[ams][snapmaker][channel_state][unload][parked]") {
    const json loaded = make_feed_status(3, "load_finish", true);
    const json unloaded = make_feed_status(3, "unload_finish", true);
    const LoadAnswers parked{true, SlotStatus::AVAILABLE, false, false, true};
    const LoadAnswers empty{false, SlotStatus::AVAILABLE, false, false, false};
    const LoadAnswers at_nozzle{true, SlotStatus::LOADED, true, true, false};
    const LoadAnswers runout{false, SlotStatus::AVAILABLE, false, true, false};
    struct Row {
        const char* name;
        std::vector<json> frames;
        LoadAnswers head3;
    };
    const std::vector<Row> rows{
        {"parked, one frame", {merged({t3_picked(), t3_feed(), t3_switch(true)})}, parked},
        {"parked, pick first", {t3_picked(), t3_feed(), t3_switch(true)}, parked},
        {"parked, pick last", {t3_feed(), t3_switch(true), t3_picked()}, parked},
        {"parked, switch first", {t3_switch(true), t3_picked(), t3_feed()}, parked},
        {"pick with no switch reading, feed first", {t3_feed(), t3_picked()}, empty},
        {"pick with no switch reading, pick first", {t3_picked(), t3_feed()}, empty},
        {"load_finish, pick first", {t3_picked(), loaded, t3_switch(true)}, at_nozzle},
        {"load_finish, pick last", {loaded, t3_switch(true), t3_picked()}, at_nozzle},
        {"runout on a loaded head", {t3_picked(), loaded, t3_switch(false)}, runout},
        {"runout, pick last", {t3_switch(false), loaded, t3_picked()}, runout},
        {"unloaded, switch clear", {merged({t3_picked(), unloaded, t3_switch(false)})}, empty},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        helix::test::RegisteredWired<AmsBackendSnapmaker> backend_reg;
        for (const json& frame : row.frames) {
            backend_reg->fire_status(frame);
        }
        CHECK(answers(*backend_reg, 3) == row.head3);
    }

    const auto head3 = [](AmsBackendSnapmaker& b) {
        const auto view = helix::ui::read_filament_head_view(&b, get_printer_state());
        REQUIRE(view.heads.size() == 4);
        return view.heads[3];
    };
    { // parked: both directions, though the toolhead answer is no
        helix::test::RegisteredWired<AmsBackendSnapmaker> backend_reg;
        auto& backend = *backend_reg;
        backend.fire_status(merged({t3_picked(), t3_feed(), t3_switch(true)}));
        CHECK_FALSE(backend.can_unload_from_toolhead(3));
        // The single-slot executors resolve the unload target through this.
        CHECK(helix::ui::read_unload_target_loaded(&backend, backend.get_system_info(), 3));
        CHECK(helix::ui::head_can_unload(head3(backend)));
        CHECK(helix::ui::head_can_load(head3(backend)));

        backend.fire_status(merged({unloaded, t3_switch(false)}));
        CHECK_FALSE(helix::ui::head_can_unload(head3(backend)));
        CHECK(helix::ui::head_can_load(head3(backend)));
    }
    { // a load that failed partway may leave a stub only an unload clears
        helix::test::RegisteredWired<AmsBackendSnapmaker> backend_reg;
        auto& backend = *backend_reg;
        backend.fire_status(make_feed_status(3, "load_fail", true, "move_extrude"));
        CHECK(backend.slot_filament_parked_in_toolhead(3));
        CHECK_FALSE(backend.slot_has_filament_at_toolhead(3));
        CHECK(helix::ui::read_unload_target_loaded(&backend, backend.get_system_info(), 3));
        CHECK(helix::ui::head_can_unload(head3(backend)));
        backend.fire_status(unloaded);
        CHECK_FALSE(backend.slot_filament_parked_in_toolhead(3));

        backend.fire_status(make_feed_status(3, "load_fail", false));
        CHECK_FALSE(backend.slot_filament_parked_in_toolhead(3));
    }

    // The frame's active_pin names tool 1 while toolhead.extruder names tool 3,
    // and tool 1's latch is clear: tool 1 is not loaded.
    helix::test::RegisteredWired<AmsBackendSnapmaker> backend_reg;
    auto& backend = *backend_reg;
    backend.fire_status(
        merged({json{{"extruder1", json{{"active_pin", true}, {"park_pin", false}}}}, t3_picked(),
                make_feed_status(1, "preload_finish", true), t3_feed()}));
    REQUIRE(backend.get_system_info().current_tool == 3);
    CHECK(backend.get_slot_info(1).status != SlotStatus::LOADED);
    CHECK_FALSE(backend.slot_is_actively_loaded(1));
}

TEST_CASE_METHOD(SnapmakerFixture, "Snapmaker a head whose feeder ran empty reads empty",
                 "[ams][snapmaker][empty_port]") {
    // The mock U1's full frame after head 2's spool left its port, as the real
    // U1 reports it: filament_detected false at wait_insert, filament_exist false.
    helix::ScopedEnv ams{"HELIX_MOCK_AMS", nullptr};
    helix::ScopedEnv u1{"HELIX_MOCK_PRINTER", "snapmaker_u1"};
    helix::ScopedEnv empty{"HELIX_MOCK_U1_EMPTY_PORTS", "2"};
    MoonrakerClientMock u1_mock(MoonrakerClientMock::PrinterType::SNAPMAKER_U1, 100.0);
    const json status = u1_mock.impl().u1_snapswap_status_json();
    REQUIRE(status["filament_feed right"]["extruder2"]["channel_state"] == "wait_insert");
    REQUIRE(status["print_task_config"]["filament_exist"][2] == false);

    helix::test::RegisteredWired<AmsBackendSnapmaker> backend_reg;
    auto& backend = *backend_reg;
    backend.fire_status(status);
    CHECK(backend.get_slot_info(2).status == SlotStatus::EMPTY);
    CHECK(backend.get_slot_info(1).status != SlotStatus::EMPTY);
    // The head leaves the carriage and parks again (a tool change past it):
    // the port has not refilled, so the lane is still empty.
    backend.fire_status(json{{"extruder2", json{{"active_pin", true}, {"park_pin", false}}}});
    backend.fire_status(json{{"extruder2", json{{"active_pin", false}, {"park_pin", true}}}});
    CHECK(backend.get_slot_info(2).status == SlotStatus::EMPTY);
}

// Full 39-state channel_state coverage (action + operation_phase)
// Every firmware channel_state (filament_feed.py:34-72, firmware 20260608) maps
// to the correct AmsAction and step index. Driven off the single
// classify_channel_state() table in the backend.

TEST_CASE_METHOD(SnapmakerFixture,
                 "Snapmaker every channel_state maps to the right action and phase",
                 "[ams][snapmaker][channel_state]") {
    struct Case {
        const char* state;
        AmsAction action;
        int phase;
    };
    const Case cases[] = {
        // idle / init
        {"none", AmsAction::IDLE, -1},
        {"inited", AmsAction::IDLE, -1},
        {"wait_insert", AmsAction::IDLE, -1},
        {"test", AmsAction::IDLE, -1},
        // preload
        {"preload_prepare", AmsAction::LOADING, 0},
        {"preload_feeding", AmsAction::LOADING, 2},
        {"preload_finish", AmsAction::IDLE, -1},
        {"preload_fail", AmsAction::ERROR, -1},
        // load
        {"load_prepare", AmsAction::LOADING, 0},
        {"load_homing", AmsAction::LOADING, 0},
        {"load_picking", AmsAction::LOADING, 1},
        {"load_feeding", AmsAction::LOADING, 2},
        {"load_heating", AmsAction::HEATING, 3},
        {"load_extruding", AmsAction::LOADING, 4},
        {"load_flushing", AmsAction::PURGING, 5},
        {"load_finish", AmsAction::IDLE, -1},
        {"load_fail", AmsAction::ERROR, -1},
        // unload
        {"unload_prepare", AmsAction::UNLOADING, 0},
        {"unload_homing", AmsAction::UNLOADING, 0},
        {"unload_picking", AmsAction::UNLOADING, 1},
        {"unload_heating", AmsAction::HEATING, 2},
        {"unload_heat_finish", AmsAction::HEATING, 2},
        {"unload_doing", AmsAction::UNLOADING, 3},
        {"unload_finish", AmsAction::IDLE, -1},
        {"unload_fail", AmsAction::ERROR, -1},
        // manual feed
        {"manual_sta_prepare", AmsAction::LOADING, 0},
        {"manual_sta_homing", AmsAction::LOADING, 0},
        {"manual_sta_picking", AmsAction::LOADING, 1},
        {"manual_sta_prepare_finish", AmsAction::LOADING, 1},
        {"manual_sta_prepare_fail", AmsAction::ERROR, -1},
        {"manual_sta_heating", AmsAction::HEATING, 3},
        {"manual_sta_extruding", AmsAction::LOADING, 4},
        {"manual_sta_extrude_finish", AmsAction::LOADING, 4},
        {"manual_sta_extrude_fail", AmsAction::ERROR, -1},
        {"manual_sta_flushing", AmsAction::PURGING, 5},
        {"manual_sta_flush_finish", AmsAction::PURGING, 5},
        {"manual_sta_flush_fail", AmsAction::ERROR, -1},
        {"manual_sta_finish", AmsAction::IDLE, -1},
        {"manual_sta_fail", AmsAction::ERROR, -1},
    };

    for (const auto& c : cases) {
        helix::test::RegisteredWired<AmsBackendSnapmaker> backend_reg;
        auto& backend = *backend_reg;
        // Make extruder 0 the active lane so *_fail states surface as ERROR
        // (the false-alarm guard only suppresses errors on idle empty NON-active
        // lanes) and feed present filament.
        SnapmakerTestAccess::set_current_slot(backend, 0);
        SnapmakerTestAccess::set_current_tool(backend, 0);
        backend.fire_status(make_feed_status(0, c.state));
        INFO("channel_state=" << c.state);
        CHECK(backend.get_system_info().action == c.action);
        CHECK(backend.get_system_info().operation_phase == c.phase);

        // The same frame on lane 2 with no lane active: a present lane reads alike.
        helix::test::RegisteredWired<AmsBackendSnapmaker> idle_reg;
        idle_reg->fire_status(make_feed_status(2, c.state));
        INFO("on lane 2, none active");
        CHECK(idle_reg->get_system_info().action == c.action);
        CHECK(idle_reg->get_system_info().operation_phase == c.phase);
    }
}

TEST_CASE_METHOD(SnapmakerFixture,
                 "Snapmaker publishes whether the active head's port has filament",
                 "[ams][snapmaker][empty_port]") {
    lv_init_safe();
    AmsState::instance().init_subjects(true);
    helix::test::RegisteredWired<AmsBackendSnapmaker> backend;
    lv_subject_t* port = AmsState::instance().get_active_tool_port_present_subject();
    for (bool present : {true, false}) {
        SnapmakerTestAccess::set_current_tool(*backend, 2);
        SnapmakerTestAccess::set_port_sensor_present(*backend, 2, present);
        backend->fire_status(json{{"print_stats", {{"state", "paused"}}}});
        helix::ui::UpdateQueue::instance().drain_until_empty();
        CHECK(lv_subject_get_int(port) == (present ? 1 : 0));
    }
}
