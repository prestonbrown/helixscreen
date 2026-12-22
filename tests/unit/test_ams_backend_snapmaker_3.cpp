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
#include "moonraker_api_mock.h"
#include "post_op_cooldown_manager.h"
#include "preflight_validator.h"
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

TEST_CASE_METHOD(SnapmakerFixture,
                 "Snapmaker prepare_for_resume drives AUTO_FEEDING load before RESUME",
                 "[ams][snapmaker][resume]") {
    lv_init_safe();
    helix::ui::UpdateQueue::instance().init();

    ResumeRecoveryHarness h;
    helix::test::ToastLog toasts;

    bool callback_fired = false;
    AmsError captured{AmsResult::RESUME_REQUIRES_RESTART}; // poison
    h.backend.prepare_for_resume(/*slot_index=*/0, [&](const AmsError& err) {
        callback_fired = true;
        captured = err;
    });
    toasts.expect_one(ToastSeverity::INFO, "Refeeding filament — this may take a minute", 8000);
    // The feeder reports the load before the command's answer is handled.
    h.backend.fire_status(make_feed_status(0, "load_finish"));
    ResumeRecoveryHarness::drain();

    const auto& hist = h.client.gcode_script_history();

    // (a) The single firmware load call was issued: AUTO_FEEDING with LOAD=1
    // PRINTING=1 (#991) — homes, switches tool, feeds, heats, extrudes, flushes.
    REQUIRE(any_script_contains(hist, "AUTO_FEEDING EXTRUDER=0 LOAD=1 PRINTING=1"));

    // (b) None of the old hand-rolled chain pieces survive — the sensor is NOT
    // disabled (that silently neutered FEED_AUTO), config is NOT re-asserted
    // (INNER_RESUME restores it), and there is no manual M109 heat (AUTO_FEEDING
    // does the heat itself).
    REQUIRE_FALSE(any_script_contains(hist, "SET_FILAMENT_SENSOR"));
    REQUIRE_FALSE(any_script_contains(hist, "SET_PRINT_FILAMENT_CONFIG"));
    REQUIRE_FALSE(any_script_contains(hist, "M109"));

    // Recovery succeeded => on_ready(success). RESUME will be dispatched by caller.
    REQUIRE(callback_fired);
    REQUIRE(captured.success());
}

TEST_CASE_METHOD(SnapmakerFixture,
                 "Snapmaker prepare_for_resume: a failed load refuses the resume in authored copy",
                 "[ams][snapmaker][resume]") {
    lv_init_safe();
    helix::ui::UpdateQueue::instance().init();
    // The second message is firmware's own wording, naming a 0-based extruder
    // ("e0_filament") the user never sees; the failure names the feeder.
    for (const char* firmware_error :
         {"simulated AMS load failure", "Filament Sensor e0_filament: Runout Detected"}) {
        INFO(firmware_error);
        ResumeRecoveryHarness h;
        h.client.force_next_gcode_error(MoonrakerErrorType::JSON_RPC_ERROR, firmware_error,
                                        "AUTO_FEEDING");

        std::optional<AmsError> captured;
        h.backend.prepare_for_resume(/*slot_index=*/0,
                                     [&](const AmsError& err) { captured = err; });
        ResumeRecoveryHarness::drain();

        REQUIRE(captured.has_value());
        CHECK(captured->result == AmsResult::COMMAND_FAILED);
        CHECK(captured->user_msg.find("e0_filament") == std::string::npos);
        CHECK(captured->user_msg == "Toolhead 1 (T0) didn't load. Check that its hotend is "
                                    "seated and do a test extrude before resuming.");
        CHECK(captured->suggestion.find("Feeder 1") != std::string::npos);
    }
}

TEST_CASE_METHOD(SnapmakerFixture, "Snapmaker holds Resume after a failed load until one confirms",
                 "[ams][snapmaker][resume][load_unconfirmed]") {
    lv_init_safe();
    helix::ui::UpdateQueue::instance().init();
    struct Row {
        const char* name;
        const char* channel; // head 0's state after the failure, nullptr for none
        const char* error;
        const char* print; // print_stats after the failure, nullptr for none
        bool reconnect;    // the link drops while paused
        bool resumes;
        size_t feeds;
    };
    // The switch reads present after the failure, so only the feeder's word or
    // the print ending releases Resume.
    for (const Row& row : {
             Row{"nothing since", nullptr, "ok", nullptr, false, false, 1},
             Row{"load_finish", "load_finish", "ok", nullptr, false, true, 0},
             Row{"load_finish with an error", "load_finish", "no_filament", nullptr, false, false,
                 1},
             Row{"loaded by hand", "manual_sta_finish", "ok", nullptr, false, true, 0},
             Row{"reconnect, still paused", nullptr, "ok", "paused", true, false, 1},
             Row{"reconnect, print ended", nullptr, "ok", "standby", true, true, 0},
             Row{"print cancelled", nullptr, "ok", "cancelled", false, true, 0},
             Row{"print complete", nullptr, "ok", "complete", false, true, 0},
         }) {
        INFO(row.name);
        ResumeRecoveryHarness h;
        h.backend.fire_status(json{{"print_stats", {{"state", "paused"}}}});
        fail_refeed_then_switch_present(h);
        if (row.reconnect) {
            h.backend.before_disconnect();
            SnapmakerTestAccess::forget_print_state(h.backend);
        }
        if (row.print) {
            h.backend.fire_status(json{{"print_stats", {{"state", row.print}}}});
        }
        if (row.channel) {
            h.backend.fire_status(make_feed_status(0, row.channel, true, row.error));
        }
        const AmsError err = resume_once(h, 0);
        CHECK(err.success() == row.resumes);
        CHECK(count_containing(h.client.gcode_script_history(), "AUTO_FEEDING") == row.feeds);
        if (std::string(row.name) == "nothing since") {
            // The retry's OK alone, the feeder never at load_finish, is no load.
            CHECK(err.user_msg ==
                  "Toolhead 1 (T0) didn't load. Check that its hotend is seated and do a test "
                  "extrude before resuming.");
        }
    }

    // A retried load that reaches load_finish resumes.
    ResumeRecoveryHarness retried;
    fail_refeed_then_switch_present(retried);
    bool ok = false;
    retried.backend.prepare_for_resume(0, [&](const AmsError& err) { ok = err.success(); });
    retried.backend.fire_status(make_feed_status(0, "load_finish"));
    ResumeRecoveryHarness::drain();
    CHECK(ok);
    CHECK(count_containing(retried.client.gcode_script_history(), "AUTO_FEEDING") == 1);

    // A subscription's first frame names every field, the failure included.
    // Resuming on head 2, which reports nothing wrong, is held by the failed
    // head the print uses.
    ResumeRecoveryHarness met;
    SnapmakerTestAccess::set_sensor_present(met.backend, 0, true);
    SnapmakerTestAccess::set_current_slot(met.backend, 2);
    json first = fed_head0("load_fail");
    first["print_stats"] = {{"state", "paused"}};
    first["print_task_config"] = {{"extruders_used", {true, false, true, false}}};
    met.backend.fire_status(first);
    const AmsError err = resume_once(met, 2);
    CHECK_FALSE(err.success());
    CHECK(err.user_msg.find("Toolhead 1 (T0)") == 0);
}

TEST_CASE_METHOD(SnapmakerFixture, "Snapmaker resume on another head waits for the failed head",
                 "[ams][snapmaker][resume][load_unconfirmed]") {
    lv_init_safe();
    helix::ui::UpdateQueue::instance().init();
    ResumeRecoveryHarness h;
    fail_refeed_then_switch_present(h);
    SnapmakerTestAccess::set_current_slot(h.backend, 2);

    SECTION("a head the print uses: refused, nothing sent") {
        // Loading head 0 now would leave it picked up when RESUME runs on
        // head 2, so the answer is a refusal naming head 0.
        h.backend.fire_status(
            json{{"print_task_config", {{"extruders_used", {true, false, true, false}}}}});
        const AmsError err = resume_once(h, 2);
        CHECK_FALSE(err.success());
        CHECK(err.user_msg ==
              "Toolhead 1 (T0) didn't load. Check that its hotend is seated and do a test "
              "extrude before resuming.");
        CHECK(h.client.gcode_script_history().empty());
    }
    SECTION("a head the print does not use holds nothing") {
        h.backend.fire_status(
            json{{"print_task_config", {{"extruders_used", {false, false, true, false}}}}});
        CHECK(resume_once(h, 2).success());
    }
}

TEST_CASE_METHOD(SnapmakerFixture, "Snapmaker judges a refeed on the frame that trails its OK",
                 "[ams][snapmaker][resume][load_unconfirmed]") {
    lv_init_safe();
    helix::ui::UpdateQueue::instance().init();
    ResumeRecoveryHarness h; // head 0 ran out

    std::optional<AmsError> answer;
    h.backend.prepare_for_resume(0, [&](const AmsError& err) { answer = err; });
    ResumeRecoveryHarness::drain();
    // AUTO_FEEDING answered OK before the feeder's frame named its outcome.
    REQUIRE_FALSE(answer.has_value());

    SECTION("load_finish arrives: RESUME may go") {
        h.backend.fire_status(make_feed_status(0, "load_finish"));
        ResumeRecoveryHarness::drain();
        REQUIRE(answer.has_value());
        CHECK(answer->success());
    }
    SECTION("an in-progress frame keeps waiting, then load_finish") {
        h.backend.fire_status(make_feed_status(0, "load_flushing"));
        ResumeRecoveryHarness::drain();
        CHECK_FALSE(answer.has_value());
        h.backend.fire_status(make_feed_status(0, "load_finish"));
        ResumeRecoveryHarness::drain();
        REQUIRE(answer.has_value());
        CHECK(answer->success());
    }
    SECTION("no frame before the wait ends: not loaded") {
        SnapmakerTestAccess::expire_refeed_wait(h.backend);
        ResumeRecoveryHarness::drain();
        REQUIRE(answer.has_value());
        CHECK_FALSE(answer->success());
    }
    SECTION("load_finish a frame before its error reads ok waits for that frame") {
        h.backend.fire_status(make_feed_status(0, "load_finish", true, "none"));
        ResumeRecoveryHarness::drain();
        CHECK_FALSE(answer.has_value());
        h.backend.fire_status(
            json{{"filament_feed left", {{"extruder0", {{"channel_error", "ok"}}}}}});
        ResumeRecoveryHarness::drain();
        REQUIRE(answer.has_value());
        CHECK(answer->success());
    }
    SECTION("a second Resume while the refeed runs is refused, the first still answered") {
        std::optional<AmsError> second;
        h.backend.prepare_for_resume(0, [&](const AmsError& err) { second = err; });
        ResumeRecoveryHarness::drain();
        REQUIRE(second.has_value());
        CHECK(second->result == AmsResult::BUSY);
        CHECK(count_containing(h.client.gcode_script_history(), "AUTO_FEEDING") == 1);
        h.backend.fire_status(make_feed_status(0, "load_finish"));
        ResumeRecoveryHarness::drain();
        REQUIRE(answer.has_value());
        CHECK(answer->success());
    }
}

TEST_CASE_METHOD(SnapmakerFixture, "Snapmaker resumes a head loaded by hand past its feeder",
                 "[ams][snapmaker][resume][load_unconfirmed]") {
    lv_init_safe();
    helix::ui::UpdateQueue::instance().init();
    ResumeRecoveryHarness h;
    const json switch_on{{"filament_motion_sensor e0_filament", {{"filament_detected", true}}}};
    const json switch_off{{"filament_motion_sensor e0_filament", {{"filament_detected", false}}}};
    h.backend.fire_status(make_feed_status(0, "wait_insert", /*filament_detected=*/false));

    SECTION("pushed in after a refeed found nothing to feed") {
        fail_refeed_then_switch_present(h);
        h.backend.fire_status(switch_on);
        CHECK(resume_once(h, 0).success());
        CHECK(count_containing(h.client.gcode_script_history(), "AUTO_FEEDING") == 0);
    }
    SECTION("ran out: Resume asks for a hand load instead of a refeed") {
        h.backend.fire_status(switch_on);
        h.backend.fire_status(switch_off);
        const AmsError err = resume_once(h, 0);
        CHECK_FALSE(err.success());
        CHECK(err.suggestion == "Push filament into the toolhead by hand, then tap Resume.");
        CHECK(count_containing(h.client.gcode_script_history(), "AUTO_FEEDING") == 0);
    }
    SECTION("a feeder spool's tail passing the port is no hand push: Resume refeeds") {
        h.backend.fire_status(make_feed_status(0, "load_finish"));
        h.backend.fire_status(switch_on);
        h.backend.fire_status(make_feed_status(0, "wait_insert", /*filament_detected=*/false));
        h.backend.fire_status(switch_off);
        (void)resume_once(h, 0);
        CHECK(count_containing(h.client.gcode_script_history(), "AUTO_FEEDING") == 1);
    }
}

TEST_CASE_METHOD(SnapmakerFixture,
                 "Snapmaker refuses RESUME into a head its feeder is still loading",
                 "[ams][snapmaker][resume][load_unconfirmed]") {
    lv_init_safe();
    helix::ui::UpdateQueue::instance().init();
    ResumeRecoveryHarness h;
    SnapmakerTestAccess::set_sensor_present(h.backend, 0, true);
    const std::string state =
        GENERATE(std::string("load_heating"), std::string("manual_sta_extruding"));
    h.backend.fire_status(json{{"filament_feed left",
                                {{"extruder0",
                                  {{"filament_detected", true},
                                   {"channel_state", state},
                                   {"channel_error", "ok"},
                                   {"module_exist", true},
                                   {"disable_auto", false}}}}}});
    const AmsError err = resume_once(h, 0);
    CHECK(err.result == AmsResult::BUSY);
    CHECK(h.client.gcode_script_history().empty());
}

TEST_CASE_METHOD(SnapmakerFixture,
                 "Snapmaker resume with the head reading present stops on a feeder failure",
                 "[ams][snapmaker][resume][load_unconfirmed]") {
    lv_init_safe();
    helix::ui::UpdateQueue::instance().init();
    struct Row {
        const char* state;
        const char* error;
        bool feeder_off; // automatic feeding disabled: the sensor answers
        bool resumes;
        size_t feeds;
    };
    for (const Row& row : {
             Row{"load_finish", "ok", false, true, 0},
             // An empty feeder's no_filament is no fault.
             Row{"load_finish", "no_filament", false, true, 0},
             Row{"unload_finish", "ok", false, true, 0},
             Row{"manual_sta_finish", "ok", false, true, 0},
             // A failed load, or a live feed fault, loads first and must confirm.
             Row{"load_fail", "ok", false, false, 1},
             Row{"load_finish", "feed_timeout", false, false, 1},
             Row{"preload_finish", "ok", true, true, 0},
         }) {
        INFO(row.state << " " << row.error);
        ResumeRecoveryHarness h;
        SnapmakerTestAccess::set_sensor_present(h.backend, 0, true);
        h.backend.fire_status(fed_head0(row.state, row.error));
        if (row.feeder_off) {
            h.backend.fire_status(
                json{{"filament_feed left", {{"extruder0", {{"disable_auto", true}}}}}});
        }
        CHECK(resume_once(h, 0).success() == row.resumes);
        CHECK(count_containing(h.client.gcode_script_history(), "AUTO_FEEDING") == row.feeds);
        if (row.feeds > 0) {
            CHECK(count_containing(h.client.gcode_script_history(),
                                   "AUTO_FEEDING EXTRUDER=0 LOAD=1 PRINTING=1") == row.feeds);
        }
    }
}

TEST_CASE_METHOD(SnapmakerFixture, "Snapmaker resume after a paused manual load that failed",
                 "[ams][snapmaker][resume][load_unconfirmed]") {
    lv_init_safe();
    helix::ui::UpdateQueue::instance().init();
    ResumeRecoveryHarness h;
    SnapmakerTestAccess::set_sensor_present(h.backend, 0, true);
    h.backend.fire_status(json{{"print_stats", {{"state", "paused"}}}});
    h.backend.fire_status(json{
        {"filament_feed left",
         {{"extruder0",
           {{"filament_detected", true},
            {"channel_state", "wait_insert"},
            {"channel_error", "ok"},
            {"module_exist", true},
            {"disable_auto", false}}}}},
        {"filament_motion_sensor e0_filament", {{"enabled", true}, {"filament_detected", true}}}});

    h.client.force_next_gcode_error(MoonrakerErrorType::JSON_RPC_ERROR,
                                    "extruder[0]: state: none, error: ok!", "AUTO_FEEDING");
    SnapmakerTestAccess::set_running(h.backend, true);
    const AmsError load = h.backend.load_filament(0);
    INFO(load.technical_msg << " / " << load.user_msg);
    REQUIRE(load.success());
    ResumeRecoveryHarness::drain();
    CHECK(SnapmakerTestAccess::load_unconfirmed(h.backend, 0));
    h.client.clear_gcode_script_history();

    CHECK_FALSE(resume_once(h, 0).success());
    CHECK(count_containing(h.client.gcode_script_history(),
                           "AUTO_FEEDING EXTRUDER=0 LOAD=1 PRINTING=1") == 1);
}

TEST_CASE_METHOD(SnapmakerFixture, "Snapmaker records the routing a configured task ran with",
                 "[ams][snapmaker][reprint]") {
    helix::test::RegisteredWired<AmsBackendSnapmaker> backend_reg;
    auto& backend = *backend_reg;

    // T0 crosses over to head 2, T2 to head 0: the file that cannot be
    // reprinted without its routing.
    std::vector<int> crossover = identity_map();
    crossover[0] = 2;
    crossover[2] = 0;

    // extruders_used can land before the table on an incremental update.
    backend.fire_status(json{
        {"print_task_config", {{"extruders_used", json::array({true, false, false, false})}}}});
    CHECK(backend.last_print_tool_mapping().empty());

    // Idle, the firmware reports its default table with no task, which must
    // not be taken for a print's routing.
    backend.fire_status(make_task_config(identity_map(), {false, false, false, false}));
    CHECK(backend.get_tool_mapping().empty());
    CHECK(backend.last_print_tool_mapping().empty());

    backend.fire_status(make_task_config(crossover, {true, false, true, false}));
    CHECK(backend.get_tool_mapping() == crossover);
    CHECK(backend.last_print_tool_mapping() == crossover);

    // The print ends: the firmware clears extruders_used and resets its table,
    // and the record is what the reprint replays.
    backend.fire_status(make_task_config(identity_map(), {false, false, false, false}));
    CHECK(backend.get_tool_mapping().empty());
    CHECK(backend.last_print_tool_mapping() == crossover);

    // A later task replaces the record.
    std::vector<int> other = identity_map();
    other[1] = 3;
    backend.fire_status(make_task_config(other, {false, false, false, true}));
    CHECK(backend.last_print_tool_mapping() == other);
}

// The U1 refuses RESUME while a used extruder has no material, and says so only
// on the `!!` channel: print_stats.exception keeps whatever paused the print.
// The generic classifier would offer Resume, which the firmware refuses again.
TEST_CASE_METHOD(SnapmakerFixture, "Snapmaker claims the not-edit-filament resume refusal",
                 "[ams][snapmaker][error-center]") {
    AmsBackendSnapmaker backend(nullptr, nullptr);
    helix::ClassifyContext paused;
    paused.is_paused = true;

    const auto ev = backend.classify_error("!! e2 not edit filament", paused);
    REQUIRE(ev.has_value());
    CHECK(ev->source == helix::ErrorSource::SNAPMAKER);
    CHECK(ev->severity == helix::ErrorSeverity::CRITICAL);
    CHECK(ev->sticky);
    CHECK(ev->command_refusal);
    CHECK(ev->raw_detail == "e2 not edit filament"); // cross-channel dedup
    CHECK(ev->detail.find("e2") == std::string::npos);
    REQUIRE_FALSE(ev->recovery_actions.empty());
    for (const auto& action : ev->recovery_actions) {
        CHECK(action.gcode.find("RESUME") == std::string::npos);
    }

    // Firmware counts extruders from 0; every slot the user reads is 1-based.
    struct Row {
        const char* line;
        char slot;
    };
    for (const Row& row :
         {Row{"!! e0 not edit filament", '1'}, Row{"!! e1 not edit filament", '2'},
          Row{"!! e2 not edit filament", '3'}, Row{"!! e3 not edit filament", '4'}}) {
        const auto named = backend.classify_error(row.line, paused);
        REQUIRE(named.has_value());
        CHECK(named->detail.find(row.slot) != std::string::npos);
    }

    // The digit run is the firmware's, so one past the parse range is refused.
    CHECK_FALSE(
        backend.classify_error("!! e99999999999999999999 not edit filament", paused).has_value());
    CHECK_FALSE(backend.classify_error("!! e2 not edit filament", {}).has_value()); // idle
    CHECK_FALSE(backend.classify_error("!! Probe triggered prior to movement", paused).has_value());
    CHECK_FALSE(backend.classify_error("// e2 not edit filament", paused).has_value());
}

TEST_CASE_METHOD(SnapmakerInsertFixture,
                 "Snapmaker an insert asks about the stored record only when no tag vouches for it",
                 "[ams][snapmaker][1710]") {
    const json empty = make_feed_status(0, "wait_insert", false);
    const json in = make_feed_status(0, "wait_insert", true);
    const json tag = make_filament_detect_status(0, "PLA", 0xFF00AA00u, "Polymaker",
                                                 json::array({144, 32, 196, 2}));
    const json no_tag = make_filament_detect_status(0, "NONE", 0u, "NONE", json::array());
    struct Row {
        const char* name;
        std::vector<json> frames;
        size_t quiet_through; // no notice up to and including this frame
        bool asks;            // exactly one notice by the last frame
    };
    std::vector<Row> rows = {
        // The first port reading is a baseline; presence rises before the
        // reader speaks, and the read's UID vouches for the spool.
        {"a tagged insert", {empty, in, tag}, 2, false},
        // Judging the second edge on the first spool's evidence would stay
        // silent; the reader's own answer for the new spool is what asks.
        {"an untagged insert after a tagged one",
         {empty, in, tag, empty, no_tag, in, no_tag},
         5,
         true},
        // A tool change drives the channel's own unload and load: the firmware
        // moving filament, not a spool change, so no verdict is held even past
        // the pass-count fallback.
        {"a feed-port edge during a firmware feed",
         {empty, make_feed_status(0, "unload_doing", false),
          make_feed_status(0, "load_feeding", true)},
         0,
         false},
        // With no filament_detect.info ever arriving, the verdict falls back
        // after a bounded number of parses.
        {"an insert whose read never lands", {empty, in}, 1, true},
    };
    for (int i = 0; i < 12; ++i)
        rows[2].frames.push_back(make_feed_status(0, "load_finish", true));
    rows[2].quiet_through = rows[2].frames.size() - 1;
    for (int i = 0; i < 20; ++i)
        rows[3].frames.push_back(in);

    for (const auto& row : rows) {
        DYNAMIC_SECTION(row.name) {
            for (size_t i = 0; i < row.frames.size(); ++i) {
                backend.fire_status(row.frames[i]);
                drain();
                if (i <= row.quiet_through) {
                    INFO("frame " << i);
                    CHECK(toasts.empty());
                }
            }
            if (row.asks) {
                REQUIRE(toasts.size() == 1);
                CHECK(toasts[0].first == ToastSeverity::INFO);
            } else {
                CHECK(toasts.empty());
            }
            CHECK(SnapmakerTestAccess::get_override(backend, 0).has_value());
        }
    }
}

TEST_CASE_METHOD(SnapmakerInsertFixture,
                 "Snapmaker an insert's identity and editor wait on the tag",
                 "[ams][snapmaker][insert_watcher][1710][entry_sensor]") {
    enum class Read { Tagged, Untagged, NeverLands, SpoolLeaves };
    struct Row {
        const char* name;
        Read read;
        InsertIdentity identity;
        std::optional<int> editor; // what the watcher offers, -1 for nothing
    };
    const std::vector<Row> rows{
        {"a tagged spool", Read::Tagged, InsertIdentity::FromTag, -1},
        {"an untagged spool", Read::Untagged, InsertIdentity::NoTag, 0},
        {"a read that never lands", Read::NeverLands, InsertIdentity::NoTag, std::nullopt},
        {"the spool leaves before any read", Read::SpoolLeaves, InsertIdentity::NotRead,
         std::nullopt},
    };
    for (const auto& row : rows) {
        DYNAMIC_SECTION(row.name) {
            helix::ui::reset_insert_offers_for_test();
            FilamentInsertWatcher watcher(nullptr);
            backend.fire_status(make_feed_status(0, "wait_insert", false));
            CHECK(backend.slot_insert_identity(0) == InsertIdentity::NotRead);
            REQUIRE(judge(watcher, backend) == -1);

            // The port sensor sees the spool; the reader has not answered.
            backend.fire_status(make_feed_status(0, "wait_insert", true));
            REQUIRE(backend.slot_insert_identity(0) == InsertIdentity::Pending);
            CHECK(judge(watcher, backend) == -1);

            if (row.read == Read::Tagged) {
                backend.fire_status(make_filament_detect_status(0, "PLA", 0xFF00AA00u, "Polymaker",
                                                                json::array({144, 32, 196, 2})));
            } else if (row.read == Read::Untagged) {
                backend.fire_status(
                    make_filament_detect_status(0, "NONE", 0u, "NONE", json::array()));
            } else if (row.read == Read::NeverLands) {
                for (int i = 0; i < 20; ++i)
                    backend.fire_status(make_feed_status(0, "wait_insert", true));
            } else {
                backend.fire_status(make_feed_status(0, "wait_insert", false));
            }
            drain();

            CHECK(backend.slot_insert_identity(0) == row.identity);
            CHECK(backend.slot_insert_identity(1) == InsertIdentity::NotRead);
            if (row.editor) {
                CHECK(judge(watcher, backend) == *row.editor);
                CHECK(toasts.empty()); // the editor is the insert's one prompt
                if (*row.editor == -1) {
                    CHECK_FALSE(helix::ui::insert_prompt_claimed(0));
                }
            }
        }
    }
}

TEST_CASE_METHOD(SnapmakerInsertFixture,
                 "A backend without insert signals judges the slot status of a prep sensor lane",
                 "[ams][insert_watcher]") {
    helix::ui::reset_insert_offers_for_test();
    FilamentInsertWatcher watcher(nullptr);
    AmsBackendMock mock(4);
    mock.force_slot_status(1, SlotStatus::EMPTY);
    REQUIRE(judge(watcher, mock) == -1);
    mock.force_slot_status(1, SlotStatus::AVAILABLE);
    CHECK(judge(watcher, mock) == 1);
}

TEST_CASE_METHOD(SnapmakerInsertFixture,
                 "Snapmaker an idle tool parking an empty lane is no insert",
                 "[ams][snapmaker][insert_watcher]") {
    helix::ui::reset_insert_offers_for_test();
    FilamentInsertWatcher watcher(nullptr);
    backend.fire_status(make_feed_status(1, "wait_insert", false));
    REQUIRE(judge(watcher, backend) == -1);

    // T1 parks and the task config claims filament: both move the slot
    // status, but no spool went in.
    backend.fire_status(json{{"extruder1", json{{"park_pin", true}, {"active_pin", false}}}});
    CHECK(judge(watcher, backend) == -1);
    backend.fire_status(json{
        {"print_task_config", json{{"filament_exist", json::array({false, true, false, false})}}}});
    CHECK(backend.slot_insert_presence(1).value_or(true) == false);
    CHECK(judge(watcher, backend) == -1);
}

TEST_CASE_METHOD(SnapmakerInsertFixture, "Snapmaker an insert prompt is claimed only by its prompt",
                 "[ams][snapmaker][insert_watcher]") {
    helix::ui::reset_insert_offers_for_test();
    FilamentInsertWatcher watcher(nullptr);
    for (int lane : {0, 1})
        backend.fire_status(make_feed_status(lane, "wait_insert", false));
    REQUIRE(judge(watcher, backend) == -1);
    for (int lane : {0, 1})
        backend.fire_status(make_feed_status(lane, "wait_insert", true));
    REQUIRE(judge(watcher, backend) == -1);
    REQUIRE(helix::ui::insert_prompt_claimed(0));
    REQUIRE(helix::ui::insert_prompt_claimed(1));

    SECTION("a lane the editor does not open for holds no claim") {
        for (int lane : {0, 1})
            backend.fire_status(
                make_filament_detect_status(lane, "NONE", 0u, "NONE", json::array()));
        CHECK(judge(watcher, backend) == 0);
        CHECK(helix::ui::insert_prompt_claimed(0));
        CHECK_FALSE(helix::ui::insert_prompt_claimed(1));
    }
    SECTION("a held insert a guard now blocks gives its claim back") {
        backend.fire_status(make_filament_detect_status(0, "NONE", 0u, "NONE", json::array()));
        FilamentInsertContext ctx;
        ctx.setting_enabled = true;
        ctx.editor_open = true;
        CHECK(watcher.judge_lanes(backend, ctx) == -1);
        CHECK_FALSE(helix::ui::insert_prompt_claimed(0));
    }
    SECTION("a reconnect forgets every claim") {
        watcher.reseed();
        CHECK_FALSE(helix::ui::insert_prompt_claimed(0));
        CHECK_FALSE(helix::ui::insert_prompt_claimed(1));
    }
}

TEST_CASE_METHOD(SnapmakerFixture, "Snapmaker extruder delta frames keep the fields they omit",
                 "[ams][snapmaker][extruder][delta]") {
    helix::test::RegisteredWired<AmsBackendSnapmaker> backend_reg;
    auto& backend = *backend_reg;

    backend.fire_status(json{{"extruder1", json{{"state", "PARKED"},
                                                {"park_pin", true},
                                                {"active_pin", false},
                                                {"switch_count", 7}}}});
    REQUIRE(SnapmakerTestAccess::extruder_state(backend, 1).park_pin);

    // A temperature-only update names none of the tool-changer fields.
    backend.fire_status(json{{"extruder1", json{{"temperature", 215.5}}}});
    auto held = SnapmakerTestAccess::extruder_state(backend, 1);
    CHECK(held.state == "PARKED");
    CHECK(held.park_pin);
    CHECK(held.switch_count == 7);

    // A frame that does name a field overwrites only that field.
    backend.fire_status(json{{"extruder1", json{{"state", "ACTIVE"}, {"park_pin", false}}}});
    held = SnapmakerTestAccess::extruder_state(backend, 1);
    CHECK(held.state == "ACTIVE");
    CHECK_FALSE(held.park_pin);
    CHECK(held.switch_count == 7);
}

TEST_CASE_METHOD(SnapmakerFixture, "Snapmaker reads the mounted head from the heads' states",
                 "[ams][snapmaker][tool_switcher][1784]") {
    const json t2 = json{{"toolhead", json{{"extruder", "extruder2"}}}};
    json no_state_for_2 = u1_all_parked_frame();
    no_state_for_2.erase("extruder2");
    struct Step {
        json frame;
        int tool; // current_tool and current_slot after the frame
    };
    struct Row {
        const char* name;
        std::vector<Step> steps;
    };
    const Row rows[] = {
        {"all heads parked is an empty carriage", {{t2, 2}, {u1_all_parked_frame(), -1}}},
        {"a head with no reported state follows toolhead.extruder", {{no_state_for_2, 2}}},
        {"mounting a head after an empty carriage reads it",
         {{u1_all_parked_frame(), -1},
          {json{{"extruder1", json{{"state", "ACTIVE"}, {"active_pin", true}}},
                {"toolhead", json{{"extruder", "extruder1"}}}},
           1}}},
        // Parking leaves toolhead.extruder alone, so the park is a delta naming
        // only the head's own state.
        {"parking the mounted head empties the carriage",
         {{t2, 2}, {json{{"extruder2", json{{"state", "PARKED"}}}}, -1}}},
        // A head can read PARKED before its pin drops, and the frame dropping
        // the pin repeats no state.
        {"a park split across two frames empties the carriage",
         {{json{{"extruder2", json{{"state", "ACTIVE"}, {"active_pin", true}}},
                {"toolhead", json{{"extruder", "extruder2"}}}},
           2},
          {json{{"extruder2", json{{"state", "PARKED"}, {"active_pin", true}}}}, 2},
          {json{{"extruder2", json{{"active_pin", false}}}}, -1}}},
        {"parking another head leaves the mounted one",
         {{t2, 2}, {json{{"extruder1", json{{"state", "PARKED"}}}}, 2}}},
    };
    for (const auto& row : rows) {
        helix::test::RegisteredWired<AmsBackendSnapmaker> backend_reg;
        auto& backend = *backend_reg;
        for (size_t i = 0; i < row.steps.size(); ++i) {
            INFO(row.name << ", frame " << i);
            backend.fire_status(row.steps[i].frame);
            CHECK(backend.get_system_info().current_tool == row.steps[i].tool);
            CHECK(backend.get_system_info().current_slot == row.steps[i].tool);
        }
    }
}

TEST_CASE_METHOD(SnapmakerFixture, "Snapmaker does not read a tool change in flight as a park",
                 "[ams][snapmaker][tool_switcher][1784]") {
    // The old head docks before the new one reports, so for a frame every head
    // reads PARKED.
    helix::test::RegisteredWired<CapturingSnapmakerBackend> backend_reg;
    auto& backend = *backend_reg;

    backend.fire_status(json{{"extruder1", json{{"state", "ACTIVE"}, {"active_pin", true}}},
                             {"toolhead", json{{"extruder", "extruder1"}}}});
    REQUIRE(backend.get_system_info().current_tool == 1);

    SECTION("T<n> sent, nothing has left a dock yet") {
        REQUIRE(backend.change_tool(2).success());
        backend.fire_status(json{{"extruder1", json{{"state", "PARKED"}, {"active_pin", false}}}});
        CHECK(backend.get_system_info().current_tool == 1);

        backend.fire_status(json{{"extruder2", json{{"state", "ACTIVE"}, {"active_pin", true}}},
                                 {"toolhead", json{{"extruder", "extruder2"}}}});
        CHECK(backend.get_system_info().current_tool == 2);

        // The change landed: parking the new head empties the carriage again.
        backend.fire_status(json{{"extruder2", json{{"state", "PARKED"}, {"active_pin", false}}}});
        CHECK(backend.get_system_info().current_tool == -1);
    }
    SECTION("the new head is in its activating move") {
        backend.fire_status(
            json{{"extruder2", json{{"state", "PARKED"}, {"activating_move", true}}}});
        backend.fire_status(json{{"extruder1", json{{"state", "PARKED"}, {"active_pin", false}}}});
        CHECK(backend.get_system_info().current_tool == 1);
    }
    SECTION("a park with no change in flight still empties the carriage") {
        backend.fire_status(json{{"extruder1", json{{"state", "PARKED"}, {"active_pin", false}}}});
        CHECK(backend.get_system_info().current_tool == -1);
    }
}

// A reconnect starts from no verdict, whether or not a store loads: a frame
// arriving while the load runs must not be judged against the last session.
TEST_CASE_METHOD(SnapmakerFixture, "Snapmaker forgets channel silence as a start begins",
                 "[ams][snapmaker][filament_slot_override][spool_name]") {
    helix::test::RegisteredWired<AmsBackendSnapmaker> backend;
    helix::ams::FilamentSlotOverride record;
    record.brand = "Snapmaker";
    record.material = "PLA";
    record.spool_name = "SnapSpeed";
    SnapmakerTestAccess::seed_override(*backend, 0, record);

    json info = json::array({json{{"MAIN_TYPE", "NONE"}, {"SUB_TYPE", "NONE"}}});
    backend->fire_status(json{{"filament_detect", json{{"info", info}}}});
    REQUIRE(backend->get_slot_info(0).spool_name == "SnapSpeed");

    SnapmakerTestAccess::call_on_started(*backend);
    backend->fire_status(
        json{{"print_task_config",
              json{{"filament_vendor", json::array({"NONE", "NONE", "NONE", "NONE"})},
                   {"filament_official", json::array({false, false, false, false})}}}});

    CHECK(backend->get_slot_info(0).spool_name == "SnapSpeed");
}

TEST_CASE("Snapmaker filament config gcode sends a translucent filament's alpha",
          "[ams][snapmaker][filament_record][translucent]") {
    SlotInfo s;
    s.material = "PETG";
    s.color_rgb = 0xD32F2F;
    s.translucent = true;
    CHECK(AmsBackendSnapmaker::build_filament_config_gcode(
              2, s, false, AmsBackendSnapmaker::RecordLines::Colour) ==
          "SET_PRINT_FILAMENT_CONFIG CONFIG_EXTRUDER=2 FILAMENT_COLOR_RGBA=D32F2F80");
    s.translucent = false;
    CHECK(AmsBackendSnapmaker::build_filament_config_gcode(
              2, s, false, AmsBackendSnapmaker::RecordLines::Colour) ==
          "SET_PRINT_FILAMENT_CONFIG CONFIG_EXTRUDER=2 FILAMENT_COLOR_RGBA=D32F2FFF");
}

TEST_CASE_METHOD(SnapmakerFixture, "Snapmaker print_task_config's alpha makes a lane translucent",
                 "[ams][snapmaker][translucent]") {
    helix::test::RegisteredWired<AmsBackendSnapmaker> backend_reg;
    auto& backend = *backend_reg;
    backend.fire_status(
        json{{"print_task_config",
              json{{"filament_type", json::array({"PETG", "PLA", "PLA", "PLA"})},
                   {"filament_color_rgba",
                    json::array({"E8E8FF80", "AA0000FF", "AA0000FF", "AA0000FF"})}}}});
    CHECK(backend.get_slot_info(0).color_rgb == 0xE8E8FFu);
    CHECK(backend.get_slot_info(0).translucent);
    CHECK_FALSE(backend.get_slot_info(1).translucent);
    // The lane's firmware reading states it, for every reader of the lane.
    const auto fw = helix::ams::lane_sources(backend.lane_id(0)).firmware;
    REQUIRE(fw.has_value());
    CHECK(fw->translucent == std::optional<bool>(true));

    // A record written back opaque is opaque again.
    backend.fire_status(
        json{{"print_task_config",
              json{{"filament_color_rgba",
                    json::array({"E8E8FFFF", "AA0000FF", "AA0000FF", "AA0000FF"})}}}});
    CHECK_FALSE(backend.get_slot_info(0).translucent);
}

TEST_CASE("Snapmaker filament config gcode maps vendor and subtype to firmware values",
          "[ams][snapmaker][filament_record]") {
    const auto gcode = [](int head, const char* material, uint32_t color, const char* brand = "",
                          const char* spool = "", bool force = false) {
        SlotInfo s;
        s.brand = brand;
        s.spool_name = spool;
        s.material = material;
        s.color_rgb = color;
        return AmsBackendSnapmaker::build_filament_config_gcode(head, s, force);
    };
    CHECK(gcode(1, "PLA", 0xFF5500, "Inland", "My Custom Spool") ==
          "SET_PRINT_FILAMENT_CONFIG CONFIG_EXTRUDER=1 VENDOR=Generic FILAMENT_TYPE=PLA "
          "FILAMENT_SUBTYPE=Basic\n"
          "SET_PRINT_FILAMENT_CONFIG CONFIG_EXTRUDER=1 FILAMENT_COLOR_RGBA=FF5500FF");
    CHECK(gcode(3, "TPU", 0x00000A, "snapmaker", "95A HF") ==
          "SET_PRINT_FILAMENT_CONFIG CONFIG_EXTRUDER=3 VENDOR=Snapmaker FILAMENT_TYPE=TPU "
          "FILAMENT_SUBTYPE=\"95A HF\" SOFT=1\n"
          "SET_PRINT_FILAMENT_CONFIG CONFIG_EXTRUDER=3 FILAMENT_COLOR_RGBA=00000AFF");
    // The firmware looks soft up by the exact FILAMENT_TYPE; TPU-85A has no row
    // there, so without SOFT=1 it would store the head as rigid.
    CHECK(gcode(1, "TPU-85A", 0x1A1A1A, "", "", true) ==
          "SET_PRINT_FILAMENT_CONFIG CONFIG_EXTRUDER=1 VENDOR=Generic FILAMENT_TYPE=TPU-85A "
          "FILAMENT_SUBTYPE=Basic SOFT=1 FORCE=1\n"
          "SET_PRINT_FILAMENT_CONFIG CONFIG_EXTRUDER=1 FILAMENT_COLOR_RGBA=1A1A1AFF FORCE=1");
    for (const char* soft : {"TPE", "PEBA", "PVA", "tpu 95a"}) {
        CAPTURE(soft);
        CHECK(gcode(1, soft, 0).find(" SOFT=1") != std::string::npos);
    }
    for (const char* rigid : {"PLA", "PETG", "PA-CF", "TPUX"}) {
        CAPTURE(rigid);
        CHECK(gcode(1, rigid, 0).find("SOFT") == std::string::npos);
    }
    CHECK(gcode(0, "Silk PLA", 0).find("FILAMENT_TYPE=\"Silk PLA\" ") != std::string::npos);
    // Nothing to write: no material, none left after cleaning, or one the
    // allowlist refuses.
    for (const char* none : {"", "NONE", " ;# ", "PLA\"; M112"}) {
        CAPTURE(none);
        CHECK(gcode(0, none, 0).empty());
    }
}

TEST_CASE_METHOD(SnapmakerFixture,
                 "Snapmaker a material edit on stock firmware writes the head's filament record",
                 "[ams][snapmaker][filament_record]") {
    lv_init_safe();
    FilamentRecordHarness h("record_write_stock");
    h.frame(make_task_filament({"NONE", "NONE", "NONE", "NONE"}));
    h.printer.client.clear_gcode_script_history();

    REQUIRE(helix::test::apply_edit(h.backend, 1, inland_pla()).success());
    FilamentRecordHarness::drain();

    const auto writes = h.config_writes();
    REQUIRE(writes.size() == 2);
    CHECK(writes[0] == "SET_PRINT_FILAMENT_CONFIG CONFIG_EXTRUDER=1 VENDOR=Generic "
                       "FILAMENT_TYPE=PLA FILAMENT_SUBTYPE=Basic");
    CHECK(writes[1] == "SET_PRINT_FILAMENT_CONFIG CONFIG_EXTRUDER=1 FILAMENT_COLOR_RGBA=FF5500FF");
    CHECK(writes[0].find("FORCE") == std::string::npos);
    // Nothing goes to the Extended Firmware's endpoint, which would flag the
    // head official.
    CHECK(h.printer.api.rest_mock().mock_get_post_history().empty());
}

TEST_CASE_METHOD(SnapmakerFixture, "Snapmaker a save sends only the record lines that differ",
                 "[ams][snapmaker][filament_record]") {
    // SET_PRINT_FILAMENT_CONFIG runs FLOW_RESET_K, so a line the record
    // already agrees with must not be sent.
    lv_init_safe();
    FilamentRecordHarness h("record_write_lines");
    json ptc = make_task_filament({"NONE", "pla", "NONE", "NONE"});
    ptc["print_task_config"]["filament_vendor"] = json::array({"NONE", "Generic", "NONE", "NONE"});
    ptc["print_task_config"]["filament_sub_type"] = json::array({"NONE", "Basic", "NONE", "NONE"});
    ptc["print_task_config"]["filament_color_rgba"] =
        json::array({"FFFFFFFF", "FF5500FF", "FFFFFFFF", "FFFFFFFF"});
    h.frame(ptc);
    h.printer.client.clear_gcode_script_history();

    SECTION("a re-save of what the record holds sends nothing") {
        REQUIRE(helix::test::apply_edit(h.backend, 1, inland_pla()).success());
        FilamentRecordHarness::drain();
        CHECK(h.config_writes().empty());
    }
    SECTION("a material change over another firmware type rewrites both lines") {
        h.frame(make_task_filament({"PETG", "PETG", "PETG", "PETG"}));
        h.printer.client.clear_gcode_script_history();
        REQUIRE(helix::test::apply_edit(h.backend, 2, inland_pla()).success());
        FilamentRecordHarness::drain();
        const auto writes = h.config_writes();
        REQUIRE(writes.size() == 2);
        CHECK(writes[0].rfind("SET_PRINT_FILAMENT_CONFIG CONFIG_EXTRUDER=2 VENDOR=Generic "
                              "FILAMENT_TYPE=PLA",
                              0) == 0);
    }
    SECTION("a colour change sends the colour line alone") {
        SlotInfo edit = inland_pla();
        edit.color_rgb = 0x123456;
        REQUIRE(helix::test::apply_edit(h.backend, 1, edit).success());
        FilamentRecordHarness::drain();
        const auto writes = h.config_writes();
        REQUIRE(writes.size() == 1);
        CHECK(writes[0] ==
              "SET_PRINT_FILAMENT_CONFIG CONFIG_EXTRUDER=1 FILAMENT_COLOR_RGBA=123456FF");
    }
    SECTION("a translucency change alone sends the colour line alone") {
        SlotInfo edit = inland_pla();
        edit.translucent = true;
        REQUIRE(helix::test::apply_edit(h.backend, 1, edit).success());
        FilamentRecordHarness::drain();
        const auto writes = h.config_writes();
        REQUIRE(writes.size() == 1);
        CHECK(writes[0] ==
              fmt::format(
                  "SET_PRINT_FILAMENT_CONFIG CONFIG_EXTRUDER=1 FILAMENT_COLOR_RGBA=FF5500{:02X}",
                  helix::filament_alpha(true)));
    }
    SECTION("a product-line change sends the identity line alone") {
        SlotInfo edit = inland_pla();
        edit.brand = "Snapmaker";
        edit.spool_name = "Matte";
        REQUIRE(helix::test::apply_edit(h.backend, 1, edit).success());
        FilamentRecordHarness::drain();
        const auto writes = h.config_writes();
        REQUIRE(writes.size() == 1);
        CHECK(writes[0] == "SET_PRINT_FILAMENT_CONFIG CONFIG_EXTRUDER=1 VENDOR=Snapmaker "
                           "FILAMENT_TYPE=PLA FILAMENT_SUBTYPE=Matte");
    }
}

TEST_CASE_METHOD(SnapmakerFixture,
                 "Snapmaker an unseen firmware record is written only for a declared material",
                 "[ams][snapmaker][filament_record]") {
    lv_init_safe();
    FilamentRecordHarness h("record_write_unseen");
    h.printer.client.clear_gcode_script_history();

    REQUIRE(helix::test::apply_edit(h.backend, 0, inland_pla()).success());
    FilamentRecordHarness::drain();
    CHECK(h.config_writes().size() == 2);

    // The same material again, colour moved: the user declared no material.
    h.printer.client.clear_gcode_script_history();
    SlotInfo recolour = h.backend.get_slot_info(0);
    recolour.color_rgb = 0x00FF00;
    REQUIRE(helix::test::apply_edit(h.backend, 0, recolour).success());
    FilamentRecordHarness::drain();
    CHECK(h.config_writes().empty());
}

TEST_CASE("Snapmaker CARD_UID shapes decide whether a real card is present",
          "[ams][snapmaker][filament_record]") {
    const auto card = [](const json& uid) {
        return helix::snapmaker::parse_rfid_info(json{{"MAIN_TYPE", "NONE"}, {"CARD_UID", uid}})
            .has_card;
    };
    CHECK(card(0) == std::optional<bool>(false));
    CHECK(card(2953842434LL) == std::optional<bool>(true));
    CHECK(card(json::array({0, 0, 0, 0})) == std::optional<bool>(false));
    CHECK(card(json::array({144, 32, 196, 2})) == std::optional<bool>(true));
    CHECK_FALSE(helix::snapmaker::parse_rfid_info(json{{"MAIN_TYPE", "NONE"}}).has_card);
}

TEST_CASE_METHOD(SnapmakerFixture, "Snapmaker record writes against a live U1 rig",
                 "[ams][snapmaker][filament_record]") {
    // The rig's frames: reader off, every CARD_UID a scalar 0. Head 1 is
    // official from an endpoint write; head 3 is official in print_task_config
    // with no card behind it.
    lv_init_safe();
    FilamentRecordHarness h("record_write_live_frame");
    h.frame(make_rig_detect({0, 0, 0, 0}, {false, true, false, false}));
    h.frame(make_task_filament({"NONE", "NONE", "ASA", "ASA"}, {false, true, false, true},
                               std::vector<bool>{false, false, false, false}));
    h.printer.client.clear_gcode_script_history();

    SlotInfo asa = inland_pla();
    asa.material = "ASA";
    // Head 2 already records ASA: nothing to write.
    REQUIRE(helix::test::apply_edit(h.backend, 2, asa).success());
    FilamentRecordHarness::drain();
    CHECK(h.config_writes().empty());

    // Head 0, not official: a plain write.
    REQUIRE(helix::test::apply_edit(h.backend, 0, asa).success());
    FilamentRecordHarness::drain();
    auto writes = h.config_writes();
    REQUIRE(writes.size() == 2);
    CHECK(writes[0] == "SET_PRINT_FILAMENT_CONFIG CONFIG_EXTRUDER=0 VENDOR=Generic "
                       "FILAMENT_TYPE=ASA FILAMENT_SUBTYPE=Basic");

    // Head 3, official with CARD_UID 0: forced.
    h.printer.client.clear_gcode_script_history();
    REQUIRE(helix::test::apply_edit(h.backend, 3, inland_pla()).success());
    FilamentRecordHarness::drain();
    writes = h.config_writes();
    REQUIRE(writes.size() == 2);
    CHECK(writes[0] == "SET_PRINT_FILAMENT_CONFIG CONFIG_EXTRUDER=3 VENDOR=Generic "
                       "FILAMENT_TYPE=PLA FILAMENT_SUBTYPE=Basic FORCE=1");

    // A real card on head 3 (a nonzero scalar UID) is the tag's to keep.
    h.frame(make_rig_detect({0, 0, 0, 2953842434LL}, {false, true, false, true}));
    h.printer.client.clear_gcode_script_history();
    SlotInfo petg = inland_pla();
    petg.material = "PETG";
    REQUIRE(helix::test::apply_edit(h.backend, 3, petg).success());
    FilamentRecordHarness::drain();
    CHECK(h.config_writes().empty());
}

TEST_CASE_METHOD(SnapmakerFixture,
                 "Snapmaker an official RFID head's record is never written or forced",
                 "[ams][snapmaker][filament_record]") {
    lv_init_safe();
    FilamentRecordHarness h("record_write_official");
    h.frame(
        make_rig_detect({0, json::array({144, 32, 196, 2}), 0, 0}, {false, true, false, false}));
    h.frame(make_task_filament({"PETG", "PETG", "PETG", "PETG"}, {false, true, false, false}));
    h.printer.client.clear_gcode_script_history();

    REQUIRE(helix::test::apply_edit(h.backend, 1, inland_pla()).success());
    FilamentRecordHarness::drain();

    CHECK(h.config_writes().empty());
}

TEST_CASE_METHOD(SnapmakerFixture, "Snapmaker resume after a runout refeeds and repairs nothing",
                 "[ams][snapmaker][filament_record][resume]") {
    // After a runout the user may have loaded a different spool, so the
    // material remembered for the old one is not recorded against it.
    lv_init_safe();
    helix::ui::UpdateQueue::instance().init();
    pause_on_runout();
    FilamentRecordHarness h("resume_repair_runout");
    helix::test::edit_slot_as_user(h.backend, 1, inland_pla());
    h.frame(make_task_filament({"NONE", "", "NONE", "NONE"}, {false, false, false, false},
                               std::vector<bool>{false, true, false, false}));
    SnapmakerTestAccess::set_current_slot(h.backend, 1);
    SnapmakerTestAccess::set_sensor_present(h.backend, 1, false);
    h.printer.client.clear_gcode_script_history();

    bool fired = false;
    h.backend.prepare_for_resume(1, [&](const AmsError&) { fired = true; });
    FilamentRecordHarness::drain();
    SnapmakerTestAccess::expire_refeed_wait(h.backend); // no feeder frame follows here
    FilamentRecordHarness::drain();

    const auto hist = h.history();
    CHECK(index_of_containing(hist, "AUTO_FEEDING EXTRUDER=1 LOAD=1") < hist.size());
    CHECK(h.config_writes().empty());
    CHECK(fired);
}
