// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_batch_filament_modal.h"
#include "ui_insert_notice.h"

#include "../helix_test_fixture.h"
#include "../test_helpers/backend_user_edit.h"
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
#include "filament_insert_watcher.h"
#include "filament_op_execute.h"
#include "filament_slot_override.h"
#include "filament_slot_override_store.h"
#include "lane_translation.h"
#include "lvgl.h"
#include "lvgl_ui_test_fixture.h"
#include "mock/moonraker_client_mock_impl.h"
#include "moonraker_api_mock.h"
#include "moonraker_client_mock.h"
#include "post_op_cooldown_manager.h"
#include "preflight_validator.h"
#include "printer_discovery.h"
#include "printer_state.h"
#include "snapmaker_nozzle_offset.h"
#include "spoolman_types.h" // SpoolInfo + apply_spool_to_slot (the picker-side writer)
#include "test_helpers/backend_harness.h"
#include "test_helpers/registered_backend.h"
#include "test_helpers/scoped_language.h"
#include "test_helpers/seeded_override.h"
#include "tool_state.h"
#include "translation_loader.h"

#include <chrono>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <unistd.h>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using namespace helix::printer;
using namespace helix;

using helix::test::answers;
using helix::test::any_script_contains;
using helix::test::blue_translucent_rgba;
using helix::test::CapturingSnapmakerBackend;
using helix::test::check_head_writes;
using helix::test::count_containing;
using helix::test::declare_head0_asa;
using helix::test::declare_heads_0_and_2;
using helix::test::edit_head0_unechoed;
using helix::test::fail_refeed_then_switch_present;
using helix::test::fed;
using helix::test::fed_head0;
using helix::test::feed_with_action;
using helix::test::feeder;
using helix::test::FilamentRecordHarness;
using helix::test::FileToolsProbe;
using helix::test::golden_extruder;
using helix::test::golden_feed;
using helix::test::golden_full_frame;
using helix::test::heads_0_and_2_cleared;
using helix::test::identity_map;
using helix::test::index_of_containing;
using helix::test::inland_pla;
using helix::test::json;
using helix::test::judge;
using helix::test::kGolden;
using helix::test::linked_to_spool_42;
using helix::test::LoadAnswers;
using helix::test::make_detect_card;
using helix::test::make_feed_status;
using helix::test::make_filament_detect_status;
using helix::test::make_head_record;
using helix::test::make_official_task;
using helix::test::make_rig_detect;
using helix::test::make_task_config;
using helix::test::make_task_filament;
using helix::test::make_task_routing;
using helix::test::make_written_entry;
using helix::test::merged;
using helix::test::pause_on_runout;
using helix::test::petg_blue;
using helix::test::petg_blue_translucent;
using helix::test::polymaker_asa;
using helix::test::resume_once;
using helix::test::ResumeRecoveryHarness;
using helix::test::seated_tag_frame;
using helix::test::slicer_print_ready;
using helix::test::SnapmakerFixture;
using helix::test::SnapmakerGoldenFixture;
using helix::test::SnapmakerInsertFixture;
using helix::test::SnapmakerLaneRig;
using helix::test::SnapmakerTmpCacheDir;
using helix::test::spool_42;
using helix::test::t0_switch_off;
using helix::test::t3_feed;
using helix::test::t3_picked;
using helix::test::t3_switch;
using helix::test::translucent_head_echoed;
using helix::test::u1_all_parked_frame;
using helix::test::untagged_frame;
using helix::test::used_heads;
using helix::test::Warnings;
using helix::test::writes_for_head;

TEST_CASE_METHOD(SnapmakerFixture, "Snapmaker detection via filament_detect", "[ams][snapmaker]") {
    PrinterDiscovery discovery;

    SECTION("filament_detect triggers SNAPMAKER detection") {
        nlohmann::json objects = nlohmann::json::array(
            {"extruder", "extruder1", "extruder2", "extruder3", "toolchanger", "filament_detect",
             "toolhead", "heater_bed", "print_task_config"});
        discovery.parse_objects(objects);
        REQUIRE(discovery.has_snapmaker());
        REQUIRE(discovery.mmu_type() == AmsType::SNAPMAKER);
    }

    SECTION("empty toolchanger without filament_detect is not SNAPMAKER") {
        nlohmann::json objects =
            nlohmann::json::array({"extruder", "toolchanger", "tool T0", "tool T1", "toolhead"});
        discovery.parse_objects(objects);
        REQUIRE_FALSE(discovery.has_snapmaker());
        REQUIRE(discovery.has_tool_changer());
    }
}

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

// The U1's own sequence homes and heats
//
// FEED_AUTO walks load_homing -> load_feeding -> load_heating -> ... and
// unload_homing -> unload_picking -> unload_heating -> ..., setting its own
// nozzle target from the lane's material. A UI preheat or G28 in front of it
// is a second wait the firmware repeats anyway.

TEST_CASE_METHOD(SnapmakerFixture, "The U1 homes and heats for its own loads",
                 "[ams][snapmaker][homing][preheat]") {
    helix::test::RegisteredBackend<AmsBackendSnapmaker> backend_reg(nullptr, nullptr);
    AmsBackendSnapmaker& backend = *backend_reg;

    helix::ui::FilamentOpPlan load;
    load.tier = helix::ui::FilamentTier::AmsBackend;
    load.ams_call = helix::ui::AmsCall::Load;
    load.ams_arg = 1;
    CHECK(helix::ui::preheat_skip_reason(load, StandardMacroSlot::LoadFilament, &backend) ==
          helix::ui::PreheatSkip::BackendSelfHeats);
    CHECK_FALSE(helix::ui::needs_prerequisite_home(load, StandardMacroSlot::LoadFilament, &backend,
                                                   /*toolhead_homed=*/false));

    helix::ui::FilamentOpPlan unload = load;
    unload.ams_call = helix::ui::AmsCall::Unload;
    CHECK_FALSE(helix::ui::needs_prerequisite_home(unload, StandardMacroSlot::UnloadFilament,
                                                   &backend, /*toolhead_homed=*/false));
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

TEST_CASE_METHOD(SnapmakerFixture, "Snapmaker never routes a load through a tool change",
                 "[ams][snapmaker][load][dispatch]") {
    // PARALLEL topology: four toolheads, each with its own extruder, sharing no
    // path to a nozzle. The base needs_unload_before_load() rule is SERIAL —
    // "clear the shared path first" — and is true here essentially always,
    // because current_slot is assigned from toolhead.extruder and a tool is
    // always picked up.
    //
    // Answering true routes a load through change_tool() -> `T{n}`, which seats
    // the carriage and feeds nothing. That is what AmsOperationSidebar has been
    // dispatching, and what plan_load() would make the filament panel dispatch
    // too. AUTO_FEEDING already targets an arbitrary extruder directly.
    helix::test::StartedBackend<CapturingSnapmakerBackend> backend;

    AmsSystemInfo seated = backend.get_system_info();
    seated.filament_loaded = true;
    seated.current_slot = 0;
    CHECK_FALSE(backend.needs_unload_before_load(seated, /*target_slot=*/1));

    // And the command that would have been sent instead is the known-bad one,
    // so this stays a real distinction rather than two spellings of one thing.
    backend.captured_gcodes.clear();
    REQUIRE(backend.change_tool(1).success());
    REQUIRE(backend.captured_gcodes.size() == 1);
    CHECK(backend.captured_gcodes[0] == "T1");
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

// Lane presence gates every presence-keyed affordance (Unload, the batch
// picker's pre-tick). filament_detect.state is the entrance/tag reader: with
// all four lanes loaded it reads [0,1,0,1] — 0 for exactly the heads whose
// filament has been fed THROUGH to the toolhead — while the port sensor
// (filament_feed .extruderN.filament_detected) reads true on all four and
// channel_state alternates load_finish/preload_finish. Presence must therefore
// resolve from the port sensor OR the loaded-at-toolhead latch, never from
// the tag reading.
TEST_CASE_METHOD(SnapmakerFixture,
                 "Snapmaker lane presence comes from the port sensor and load latch, not "
                 "filament_detect.state",
                 "[ams][snapmaker]") {
    helix::test::RegisteredWired<AmsBackendSnapmaker> backend_reg;
    auto& backend = *backend_reg;

    // Heads 0/2 fed to the toolhead (load_finish); heads 1/3 preloaded short
    // of the gear (preload_finish, latch clear). Port sensor sees filament on
    // 0-2; head 3 reads port=false so its presence rides the latch alone.
    json feed = json{
        {"filament_feed left",
         json{{"extruder0", json{{"filament_detected", true}, {"channel_state", "load_finish"}}},
              {"extruder1",
               json{{"filament_detected", true}, {"channel_state", "preload_finish"}}}}},
        {"filament_feed right",
         json{
             {"extruder2", json{{"filament_detected", true}, {"channel_state", "load_finish"}}},
             {"extruder3", json{{"filament_detected", false}, {"channel_state", "load_finish"}}}}}};
    backend.fire_status(feed);

    // The entrance/tag reading: 0 for the two heads fed through it.
    backend.fire_status(json{{"filament_detect", json{{"state", json::array({0, 1, 0, 1})}}}});

    SECTION("a head fed through to the toolhead (tag reading 0) still holds filament") {
        CHECK(backend.get_slot_info(0).is_present());
        CHECK(backend.get_slot_info(0).status != SlotStatus::EMPTY);
        CHECK(backend.get_slot_info(2).is_present());
        // The user-visible consequence: Unload is offered for a loaded head.
        CHECK(backend.can_unload_from_toolhead(0));
        CHECK(backend.can_unload_from_toolhead(3));
    }

    SECTION("a preloaded head (latch clear) rides the port sensor") {
        CHECK(backend.get_slot_info(1).is_present());
        CHECK(backend.get_slot_info(1).status != SlotStatus::EMPTY);
    }

    SECTION("a lane with neither signal present reads EMPTY") {
        backend.fire_status(make_feed_status(1, "wait_insert", false));
        CHECK_FALSE(backend.get_slot_info(1).is_present());
        CHECK(backend.get_slot_info(1).status == SlotStatus::EMPTY);
    }

    SECTION("a delta frame carrying no presence fields leaves the last reading standing") {
        backend.fire_status(json{{"toolhead", json{{"extruder", "extruder"}}}});
        CHECK(backend.get_slot_info(0).is_present());
        CHECK(backend.get_slot_info(0).status != SlotStatus::EMPTY);
    }
}

// The firmware reports channel_error "no_filament" for every lane sitting empty,
// including a lane left unloaded on purpose for a multi-colour print. That idle
// empty lane must not latch the backend into Error. A lane mid-load, or the
// active lane, still raises it.
TEST_CASE_METHOD(SnapmakerFixture, "Snapmaker channel_error raises Error only on a lane in use",
                 "[ams][snapmaker]") {
    const auto lane = [](bool detected, const char* state, const char* error) {
        return json{
            {"filament_detected", detected}, {"channel_state", state}, {"channel_error", error}};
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

TEST_CASE_METHOD(LVGLUITestFixture,
                 "Snapmaker a stale terminal on another lane does not end the op",
                 "[ams][snapmaker][action_state]") {
    helix::test::RegisteredWired<AmsBackendSnapmaker> backend_reg;
    auto& backend = *backend_reg;
    auto& cooldown = PostOpCooldownManager::instance();
    cooldown.init();
    cooldown.cancel();
    helix::ui::UpdateQueue::instance().drain();
    process_lvgl(10);
    REQUIRE_FALSE(cooldown.has_pending_timer());

    // One frame, two lanes: lane 1 mid-load, lane 4 resting at a terminal it
    // reached before this backend started watching.
    json frame = feed_with_action(0, "load_feeding", "load_feeding");
    frame.merge_patch(feed_with_action(3, "unload_finish", "unload_finish"));
    backend.fire_status(frame);
    helix::ui::UpdateQueue::instance().drain();
    process_lvgl(10);
    CHECK(backend.get_system_info().action == AmsAction::LOADING);
    CHECK_FALSE(cooldown.has_pending_timer());

    SECTION("the load's own terminal still ends it and arms the cooldown") {
        backend.fire_status(feed_with_action(0, "load_finish", "load_finish"));
        helix::ui::UpdateQueue::instance().drain();
        process_lvgl(10);
        CHECK(backend.get_system_info().action == AmsAction::IDLE);
        CHECK(cooldown.has_pending_timer());
    }
    SECTION("a real unload on lane 4 still ends and arms the cooldown") {
        backend.fire_status(feed_with_action(0, "load_finish", "load_finish"));
        cooldown.cancel();
        backend.fire_status(feed_with_action(3, "unload_doing", "unload_doing"));
        REQUIRE(backend.get_system_info().action == AmsAction::UNLOADING);
        backend.fire_status(feed_with_action(3, "unload_finish", "unload_finish"));
        helix::ui::UpdateQueue::instance().drain();
        process_lvgl(10);
        CHECK(backend.get_system_info().action == AmsAction::IDLE);
        CHECK(cooldown.has_pending_timer());
    }
    cooldown.cancel();
    helix::ui::UpdateQueue::instance().drain();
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

// The per-tool motion sensor does not drop after an unload on current firmware,
// so channel_state is the load signal: load_finish loads, and unload_finish,
// wait_insert and preload_finish (staged in the buffer) unload.
TEST_CASE_METHOD(SnapmakerFixture, "Snapmaker channel_state sets the loaded latch",
                 "[ams][snapmaker][channel_state]") {
    struct Row {
        const char* name;
        bool start_loaded;
        const char* state;
        bool detected;
        bool loaded;
        std::optional<SlotStatus> status;
    };
    const Row rows[] = {
        {"load_finish loads", false, "load_finish", true, true, std::nullopt},
        // Captured on a U1 (20260608): the toolhead switch still reads present.
        {"unload_finish unloads with the switch still present", true, "unload_finish", true, false,
         SlotStatus::AVAILABLE},
        {"wait_insert means the channel is empty", true, "wait_insert", false, false, std::nullopt},
        {"preload_finish is present but not loaded", true, "preload_finish", true, false,
         SlotStatus::AVAILABLE},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        helix::test::RegisteredWired<AmsBackendSnapmaker> backend_reg;
        auto& backend = *backend_reg;
        if (row.start_loaded) {
            backend.fire_status(make_feed_status(2, "load_finish"));
            REQUIRE(SnapmakerTestAccess::loaded_at_toolhead(backend, 2));
            SnapmakerTestAccess::set_sensor_present(backend, 2, true);
        }
        backend.fire_status(make_feed_status(2, row.state, row.detected));

        CHECK(SnapmakerTestAccess::loaded_at_toolhead(backend, 2) == row.loaded);
        CHECK(backend.slot_has_filament_at_toolhead(2) == row.loaded);
        CHECK(backend.can_unload_from_toolhead(2) == row.loaded);
        if (row.status)
            CHECK(backend.get_slot_info(2).status == *row.status);
    }
}

TEST_CASE_METHOD(SnapmakerFixture,
                 "Snapmaker unload_finish preserves current_slot for the picked-up tool",
                 "[ams][snapmaker][channel_state][unload]") {
    // Bart's U1 field report (Discord 2026-07-20): T3 picked up on the carriage,
    // channel_state=unload_finish (TPU loaded directly into the toolhead, bypassing
    // the feeder state machine). With current_slot=-1 reset on every unload_finish,
    // the Filament panel's Unload routed through the bare INNER_FILAMENT_UNLOAD
    // leaf macro (no tool specifier), and the firmware defaulted to T0.
    //
    // current_slot / current_tool track which toolhead is PICKED UP (authority:
    // toolhead.extruder, parsed at the top of handle_status). They are
    // independent of whether feeder filament is at the nozzle. Only
    // filament_loaded should flip on unload_finish.
    helix::test::RegisteredWired<AmsBackendSnapmaker> backend_reg;
    auto& backend = *backend_reg;

    // Simulate T2 picked up (toolhead.extruder = "extruder2").
    json picked_up = json{{"toolhead", json{{"extruder", "extruder2"}}}};
    backend.fire_status(picked_up);
    REQUIRE(backend.get_system_info().current_slot == 2);
    REQUIRE(backend.get_system_info().current_tool == 2);

    // T2's feeder channel reaches unload_finish (filament retracted from nozzle,
    // but toolhead still mounted). filament_loaded must clear; current_slot must NOT.
    backend.fire_status(make_feed_status(2, "unload_finish",
                                         /*filament_detected=*/true));

    CHECK(backend.get_system_info().current_slot == 2);
    CHECK(backend.get_system_info().current_tool == 2);
    CHECK_FALSE(backend.get_system_info().filament_loaded);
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

TEST_CASE_METHOD(SnapmakerFixture,
                 "Snapmaker only a finished unload clears the latch, not its steps or a failure",
                 "[ams][snapmaker][channel_state]") {
    // A failed unload leaves the filament at the toolhead, and every step of a
    // running unload keeps "loaded" until unload_finish lands.
    helix::test::RegisteredWired<AmsBackendSnapmaker> backend_reg;
    auto& backend = *backend_reg;
    backend.fire_status(make_feed_status(3, "load_finish"));
    REQUIRE(SnapmakerTestAccess::loaded_at_toolhead(backend, 3));

    for (const char* state : {"unload_fail", "unload_prepare", "unload_homing", "unload_picking",
                              "unload_heating", "unload_heat_finish", "unload_doing"}) {
        backend.fire_status(make_feed_status(3, state));
        INFO("state=" << state);
        CHECK(SnapmakerTestAccess::loaded_at_toolhead(backend, 3));
    }

    backend.fire_status(make_feed_status(3, "unload_finish"));
    CHECK_FALSE(SnapmakerTestAccess::loaded_at_toolhead(backend, 3));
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
    AmsState::instance().init_subjects(false);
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
