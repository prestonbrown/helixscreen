// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_insert_notice.h"

#include "../lvgl_test_fixture.h"
#include "../test_helpers/ad5x_ifs_test_fixtures.h"
#include "../test_helpers/backend_user_edit.h"
#include "../test_helpers/mock_printer.h"
#include "../test_helpers/print_state_test_drivers.h"
#include "../test_helpers/unique_temp_dir.h"
#include "../test_helpers/update_queue_test_access.h"
#include "../ui_test_utils.h"
#include "ams_backend_ad5x_ifs.h"
#include "ams_backend_afc.h"
#include "ams_state.h"
#include "ams_step_operation.h"
#include "ams_types.h"
#include "app_globals.h"
#include "core/http_executor.h"
#include "filament_database.h"
#include "filament_op_router.h"
#include "filament_slot_override.h"
#include "filament_slot_override_store.h"
#include "filament_variants.h"
#include "lane_resolver.h"
#include "lane_source_store.h"
#include "lane_translation.h"
#include "moonraker_api_mock.h"
#include "moonraker_client_mock.h"
#include "printer_discovery.h"
#include "printer_state.h"
#include "test_helpers/ad5x_ifs_test_access.h"
#include "test_helpers/backend_harness.h"
#include "test_helpers/registered_backend.h"
#include "test_helpers/scoped_language.h"
#include "test_helpers/scoped_material_flow.h"
#include "test_helpers/seeded_override.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <thread>
#include <unistd.h>
#include <vector>

#include "../catch_amalgamated.hpp"

using helix::Ad5xIfsTestAccess;
using helix::AmsAction;
using helix::AmsBackendAd5xIfs;
using helix::AmsBackendAfc;
using helix::AmsError;
using helix::AmsResult;
using helix::AmsState;

using helix::test::Ad5xHomingGuardFixture;
using helix::test::Ad5xIfsTmpJsonFile;
using helix::test::Ad5xRunoutFixture;
using helix::test::Ad5xRunoutOpFixture;
using helix::test::json;
using helix::test::make_extruder;
using helix::test::make_head_sensor;
using helix::test::make_ifs_vars_macro;
using helix::test::make_motion_sensor;
using helix::test::make_routing_backend;
using helix::test::make_zmod_head_sensor;
using helix::test::seed_standard_colors;
using helix::test::TestableAd5xIfsBackend;
using json = nlohmann::json;

// FIX 4: clear-spool persists firmware-native '?' / "" sentinels

// What a slot write puts in Adventurer5M.json. An empty material persists the
// firmware's own "no filament" pair (ffmColor "", ffmType "?"). A real material
// never persists an empty ffmColor: zmod builds the "Change type" button as
// `CHANGE_ZCOLOR SLOT=n HEX={zhex}`, which an empty colour turns into a command
// cmd_CHANGE_ZCOLOR rejects after it has closed the dialog, so the empty and the
// 808080 placeholder colours become zmod's default #161616.
TEST_CASE("AD5X IFS write_adventurer_json_local writes the firmware's slot encoding",
          "[ams][ad5x_ifs][local_write]") {
    struct Row {
        const char* name;
        const char* seed;
        int slot;
        const char* hex;
        const char* material;
        const char* expected_color;
        const char* expected_type;
    };
    const Row rows[] = {
        {"a cleared slot", R"({"FFMInfo":{"ffmColor1":"#FF0000","ffmType1":"PLA"}})", 0, "808080",
         "", "", "?"},
        {"an explicitly empty colour", R"({"FFMInfo":{"ffmColor2":"#00FF00","ffmType2":"PETG"}})",
         1, "", "", "", "?"},
        {"empty slot, empty hex", R"({"FFMInfo":{}})", 2, "", "", "", "?"},
        {"empty slot, placeholder hex", R"({"FFMInfo":{}})", 2, "808080", "", "", "?"},
        {"a normal slot", R"({"FFMInfo":{}})", 2, "AABBCC", "TPU", "#AABBCC", "TPU"},
        {"a fully-specified slot", R"({"FFMInfo":{}})", 3, "FF7700", "ABS", "#FF7700", "ABS"},
        {"material with an empty colour", R"({"FFMInfo":{}})", 0, "", "PLA", "#161616", "PLA"},
        {"material with the placeholder colour", R"({"FFMInfo":{}})", 1, "808080", "PETG",
         "#161616", "PETG"},
    };
    for (const Row& r : rows) {
        DYNAMIC_SECTION(r.name) {
            Ad5xIfsTmpJsonFile tmp("slot_encoding", r.seed);
            helix::test::RegisteredBackend<AmsBackendAd5xIfs> backend_reg(nullptr, nullptr);
            AmsBackendAd5xIfs& backend = *backend_reg;
            Ad5xIfsTestAccess::set_local_adventurer_json_path(backend, tmp.path.string());

            REQUIRE(
                Ad5xIfsTestAccess::write_adventurer_json_local(backend, r.slot, r.hex, r.material)
                    .success());

            std::ifstream f(tmp.path);
            const auto doc = json::parse(f);
            const std::string n = std::to_string(r.slot + 1);
            CHECK(doc["FFMInfo"]["ffmColor" + n] == r.expected_color);
            CHECK(doc["FFMInfo"]["ffmType" + n] == r.expected_type);
        }
    }
}

// HEATING detail must not assert a target the printer never reported.

// HEATING detail never asserts a target the printer has not reported: no frame
// at all, the live temperature with the heater off, or the real target once a
// pre-op extruder frame carries one (begin_phase seeds from it). The line, and
// its timed-out form, re-word on a language switch with no new frame.
TEST_CASE("AD5X IFS phase: HEATING detail names only what the printer reported",
          "[ams][ad5x_ifs][phase][i18n]") {
    struct Row {
        const char* name;
        bool extruder_frame;
        double temp;
        double target;
        const char* expected;
        const char* french;
    };
    const Row rows[] = {
        {"nothing known", false, 0, 0, "Heating nozzle", "Chauffe de la buse"},
        {"live temp, heater off", true, 62.0, 0.0, "Heating nozzle (62°C)",
         "Chauffe de la buse (62°C)"},
        {"a real target", true, 62.0, 220.0, "Heating nozzle to 220°C (62°C)",
         "Chauffe de la buse à 220°C (62°C)"},
    };
    for (const Row& r : rows) {
        DYNAMIC_SECTION(r.name) {
            helix::test::RegisteredWired<AmsBackendAd5xIfs> backend_reg;
            auto& backend = *backend_reg;
            Ad5xIfsTestAccess::set_head_filament(backend, true);
            if (r.extruder_frame) {
                backend.fire_status(make_extruder(r.temp, r.target));
            }
            Ad5xIfsTestAccess::begin_phase(backend, /*is_unload=*/true);
            REQUIRE(backend.get_current_action() == AmsAction::HEATING);
            const auto detail = [&] { return backend.get_system_info().operation_detail; };
            CHECK(detail() == r.expected);
            {
                helix::ScopedLanguage fr("fr");
                backend.refresh_translated_texts();
                CHECK(detail() == r.french);
                Ad5xIfsTestAccess::check_action_timeout(backend, std::chrono::seconds(600));
            }
            backend.refresh_translated_texts();
            CHECK(detail() == std::string(r.expected) + " (timed out)");

            // recover() and reset() retire the composed line: a later re-word leaves it gone.
            REQUIRE((r.extruder_frame ? backend.reset() : backend.recover()).success());
            backend.refresh_translated_texts();
            CHECK(detail().empty());
        }
    }
}

// The firmware-native unset sentinel '?' and an empty ffmType both read as no
// material, so the UI renders '--', even on a port whose colour is set.
TEST_CASE("AD5X IFS parse_adventurer_json maps '?' and empty ffmType to no material (FIX 4b)",
          "[ams][ad5x_ifs]") {
    for (const char* type : {"?", ""}) {
        DYNAMIC_SECTION("ffmType '" << type << "'") {
            helix::test::RegisteredBackend<AmsBackendAd5xIfs> backend_reg(nullptr, nullptr);
            AmsBackendAd5xIfs& backend = *backend_reg;
            Ad5xIfsTestAccess::parse_adventurer_json(
                backend, json{{"FFMInfo", {{"ffmColor1", "#FF5500"}, {"ffmType1", type}}}}.dump());
            CHECK(backend.get_slot_info(0).material.empty());
        }
    }
}

TEST_CASE("AD5X IFS unload: the motion false-negative arrives through the real sensor plumbing",
          "[ams][ad5x_ifs][unload]") {
    // Same case, but reached the way a device reaches it: a switch frame
    // says present, then a motion frame says absent and clobbers head_filament_
    // through parse_head_sensor(). Nothing here pokes head_filament_ directly -
    // if the conflation ever gets fixed at the source, this test stops proving
    // anything but must still pass.
    helix::test::StartedBackend<TestableAd5xIfsBackend> backend;
    Ad5xIfsTestAccess::set_zcolor_supported(backend, false);
    Ad5xIfsTestAccess::set_has_ifs_vars(backend, true);

    backend.fire_status(make_zmod_head_sensor(true));
    REQUIRE(Ad5xIfsTestAccess::head_filament(backend));
    backend.fire_status(make_motion_sensor(false));

    // The conflation is real: head_filament_ now lies, the switch pair does not.
    REQUIRE_FALSE(Ad5xIfsTestAccess::head_filament(backend));
    REQUIRE(Ad5xIfsTestAccess::head_switch_seen(backend));
    REQUIRE(Ad5xIfsTestAccess::head_switch_present(backend));

    // Pin the active slot AFTER the frames — handle_status() recomputes
    // current_slot from tool_map_/seated_chan_ on every sensor change.
    Ad5xIfsTestAccess::set_current_slot(backend, 2, /*filament_loaded=*/true);

    CHECK(backend.slot_unloads_to_toolhead(2, /*loaded_hint=*/true));
    REQUIRE(backend.unload_filament(2).success());
    CHECK(backend.has_gcode("_IFS_REMOVE_CURRENT_PRUTOK"));
    CHECK_FALSE(backend.has_gcode_containing("IFS_F11"));
}

// Eject is the router's answer to an empty head, so it must refuse on the same
// reading of "empty" or the two bounce the user between each other.
TEST_CASE("AD5X IFS eject_lane refuses the seated lane by the router's head reading",
          "[ams][ad5x_ifs][unload]") {
    struct Row {
        const char* name;
        bool head; // head_filament_
        bool switch_seen;
    };
    const Row rows[] = {{"switch present, motion empty", false, true},
                        {"no switch, head loaded", true, false}};
    for (const auto& row : rows) {
        INFO(row.name);
        auto backend = make_routing_backend(1, 0, row.head);
        Ad5xIfsTestAccess::set_head_switch(*backend, row.switch_seen, row.switch_seen);
        const AmsError err = backend->eject_lane(1);
        CHECK(err.result == AmsResult::WRONG_STATE);
        CHECK(err.user_msg == "Unload from toolhead first");
        CHECK(backend->captured_gcodes.empty());
    }
}

TEST_CASE("AMS base slot_unloads_to_toolhead defaults to the loaded hint (no AD5X override)",
          "[ams][ad5x_ifs]") {
    // Non-AD5X backends keep the legacy rule: toolhead unload iff the menu's
    // is_loaded snapshot says so. AD5X overrides; this guards the default.
    helix::test::RegisteredBackend<AmsBackendAfc> afc_reg(nullptr, nullptr);
    AmsBackendAfc& afc = *afc_reg;
    CHECK(afc.slot_unloads_to_toolhead(0, /*loaded_hint=*/true));
    CHECK_FALSE(afc.slot_unloads_to_toolhead(0, /*loaded_hint=*/false));
}

// A runout pause is where users reach for Load, so the paused refusal points at
// Resume: "while printing" reads as a bug there. Ops with no toolhead motion,
// like the cold lane eject, stay available.
TEST_CASE_METHOD(Ad5xHomingGuardFixture, "AD5X IFS refuses toolhead motion during a print",
                 "[ams][ad5x_ifs][homing_guard]") {
    struct Row {
        helix::PrintJobState state;
        const char* refusal; // nullptr = allowed
        const char* suggestion;
    };
    const Row rows[] = {
        {helix::PrintJobState::STANDBY, nullptr, ""},
        {helix::PrintJobState::COMPLETE, nullptr, ""},
        {helix::PrintJobState::PAUSED, "Can't move filament while the print is paused", "Resume"},
        {helix::PrintJobState::PRINTING, "Cannot run filament operation while printing", ""},
    };
    for (const auto& row : rows) {
        CAPTURE(static_cast<int>(row.state));
        set_print_state(row.state);
        const AmsError motion = backend->check_preconditions(/*requires_toolhead_motion=*/true);
        CHECK(motion.success() == (row.refusal == nullptr));
        if (row.refusal) {
            CHECK(motion.result == AmsResult::WRONG_STATE);
            CHECK(motion.user_msg == row.refusal);
            CHECK(motion.suggestion.find(row.suggestion) != std::string::npos);
        }
        CHECK(backend->check_preconditions(/*requires_toolhead_motion=*/false).success());
    }

    // The last row left the printer printing.
    CHECK(backend->unload_filament(0).result == AmsResult::WRONG_STATE);
    CHECK(backend->load_filament(0).result == AmsResult::WRONG_STATE);
    CHECK(backend->change_tool(0).result == AmsResult::WRONG_STATE);
    CHECK(backend->captured_gcodes.empty());
    Ad5xIfsTestAccess::set_zcolor_supported(*backend, false);
    CHECK(backend->eject_lane(0).user_msg != "Cannot run filament operation while printing");
}

TEST_CASE("AD5X IFS a firmware type change refreshes a non-locked override",
          "[ams][ad5x_ifs][override][981][1065]") {
    struct Row {
        const char* name;
        const char* saved;
        bool seeded;                    // colors and types already observed
        std::vector<const char*> types; // firmware type in turn, "" = lane empty
    };
    const Row rows[] = {
        {"type changes", "PETG", true, {"TPU"}},
        {"insert after an empty lane", "PLA", false, {"", "PETG"}},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        helix::test::RegisteredBackend<AmsBackendAd5xIfs> backend_reg(nullptr, nullptr);
        AmsBackendAd5xIfs& backend = *backend_reg;
        if (row.seeded) {
            seed_standard_colors(backend); // slot 1: PETG, #00FF00
        }
        helix::ams::FilamentSlotOverride ovr;
        ovr.material = row.saved;
        ovr.color_rgb = 0x00FF00;
        ovr.color_set = true;
        Ad5xIfsTestAccess::seed_override(backend, 1, ovr);
        Ad5xIfsTestAccess::set_color(backend, 1, "00FF00");

        for (const std::string type : row.types) {
            CAPTURE(type);
            Ad5xIfsTestAccess::set_port_presence(backend, 1, !type.empty());
            Ad5xIfsTestAccess::set_material(backend, 1, type);
            const std::string shown = type.empty() ? row.saved : type;
            CHECK(backend.get_slot_info(1).material == shown);
            const auto after = Ad5xIfsTestAccess::get_override(backend, 1);
            REQUIRE(after.has_value());
            CHECK(after->material == shown);
        }
    }
}

TEST_CASE("AD5X IFS execute_gcode dispatches silent with the AMS timeout ceiling",
          "[ams][mock][ad5x_ifs]") {
    MoonrakerClientMock client(MoonrakerClientMock::PrinterType::VORON_24);
    helix::PrinterState state;
    state.init_subjects(false);
    // execute_gcode()'s klippy-halted gate rejects everything until a real
    // state update arrives (subjects initialize to SHUTDOWN).
    state.set_klippy_state_sync(helix::KlippyState::READY);
    client.connect("ws://mock/websocket", []() {}, []() {});

    // Real MoonrakerAPI path: MoonrakerAPIMock does NOT override execute_gcode,
    // so the silent/timeout args reach the client mock's send capture.
    MoonrakerAPIMock api(client, state);
    helix::test::RegisteredBackend<AmsBackendAd5xIfs> backend_reg(&api, &client);
    AmsBackendAd5xIfs& backend = *backend_reg;

    SECTION("plain execute_gcode overload") {
        auto err = backend.execute_gcode("INSERT_PRUTOK_IFS PRUTOK=2");
        REQUIRE(err.success());

        REQUIRE(client.last_send_method() == "printer.gcode.script");
        // silent=true suppresses the false REQUEST_TIMEOUT toast.
        REQUIRE(client.last_send_silent() == true);
        // Ceiling unchanged — proves we did NOT alter kAmsOperationTimeoutMs.
        REQUIRE(client.last_send_timeout_ms() == 300000u);
        // The log-only error_cb must NOT claim the report, or the `!!` router
        // goes quiet for every AFC / Happy Hare / CFS / IFS macro rejection.
        REQUIRE(client.current_send_intent().silent == true);
        REQUIRE(client.current_send_intent().surfaces_errors == false);
    }

    SECTION("on_complete execute_gcode overload") {
        auto completed = std::make_shared<bool>(false);
        auto err = backend.execute_gcode("INSERT_PRUTOK_IFS PRUTOK=2",
                                         [completed]() { *completed = true; });
        REQUIRE(err.success());

        REQUIRE(client.last_send_method() == "printer.gcode.script");
        REQUIRE(client.last_send_silent() == true);
        REQUIRE(client.last_send_timeout_ms() == 300000u);
        REQUIRE(client.current_send_intent().silent == true);
        REQUIRE(client.current_send_intent().surfaces_errors == false);
        // The completion is queued; run it while `completed` is still in scope.
        helix::ui::UpdateQueue::instance().drain();
    }
}

// Adventurer5M.json freshness-poll cadence

// Printing slows the poll; a pause does not, as that is when spools get
// relabeled. The print ending polls at once (#965), so the firmware's post-print
// FFMInfo revert is not held back.
TEST_CASE("AD5X IFS JSON poll cadence follows the print state", "[ams][ad5x][ifs][poll][965]") {
    struct Row {
        bool printing;
        bool was_printing;
        int seconds;
        bool polls;
    };
    const Row rows[] = {
        {false, false, 4, false}, {false, false, 5, true}, {true, true, 5, false},
        {true, true, 29, false},  {true, true, 30, true},  {false, true, 0, true},
        {false, false, 0, false}, {true, false, 0, false},
    };
    for (const auto& row : rows) {
        CAPTURE(row.printing, row.was_printing, row.seconds);
        CHECK(AmsBackendAd5xIfs::should_poll_json(row.printing, row.was_printing,
                                                  std::chrono::seconds(row.seconds)) == row.polls);
    }
}

// A real runout drops the head mid-print and becomes a fault once Klipper's
// runout handling pauses the job. In any other state an empty head is a tool
// change or an idle printer, however long it lasts.
TEST_CASE_METHOD(Ad5xRunoutFixture,
                 "AD5X IFS runout: head drop while paused and idle raises the fault",
                 "[ams][ad5x_ifs][runout][1250]") {
    helix::test::RegisteredWired<AmsBackendAd5xIfs> backend_reg;
    auto& backend = *backend_reg;
    Ad5xIfsTestAccess::set_zcolor_supported(backend, false);

    for (auto state : {helix::PrintJobState::STANDBY, helix::PrintJobState::COMPLETE,
                       helix::PrintJobState::PRINTING}) {
        CAPTURE(static_cast<int>(state));
        set_print_state(state);
        seat_then_drop_head(backend);
        REQUIRE(Ad5xIfsTestAccess::head_empty_armed(backend));
        Ad5xIfsTestAccess::age_head_empty(backend, std::chrono::seconds(600));
        REQUIRE_FALSE(Ad5xIfsTestAccess::evaluate_runout(backend));
        REQUIRE_FALSE(backend.runout_active());
        REQUIRE(backend.get_current_action() == AmsAction::IDLE);
        REQUIRE_FALSE(Ad5xIfsTestAccess::filament_runout(backend));
    }

    set_print_state(helix::PrintJobState::PAUSED);
    REQUIRE(Ad5xIfsTestAccess::evaluate_runout(backend));
    REQUIRE(backend.runout_active());
    REQUIRE(Ad5xIfsTestAccess::filament_runout(backend));
    // AmsState reads the flag from the snapshot, not from the backend's fields.
    REQUIRE(backend.get_system_info().filament_runout);
    // ERROR is the only edge AmsErrorBridge watches, so it is the only route to
    // current_error() and the recovery modal.
    REQUIRE(backend.get_current_action() == AmsAction::ERROR);
    REQUIRE_FALSE(Ad5xIfsTestAccess::operation_detail(backend).empty());

    // Idempotent: re-evaluating must not report a second state change (which
    // would re-emit EVENT_STATE_CHANGED on every status frame).
    REQUIRE_FALSE(Ad5xIfsTestAccess::evaluate_runout(backend));
}

TEST_CASE_METHOD(Ad5xRunoutFixture,
                 "AD5X IFS runout: a motion-sensor-only drop is not an empty toolhead",
                 "[ams][ad5x_ifs][runout][1250]") {
    // The conflation trap: parse_head_sensor() writes head_filament_ from BOTH
    // the switch and ifs_motion_sensor, and the motion sensor is device-confirmed
    // to read filament_detected=false on a loaded-but-idle lane. Gating on
    // head_filament_ would fire a runout on a perfectly healthy paused print.
    helix::test::RegisteredWired<AmsBackendAd5xIfs> backend_reg;
    auto& backend = *backend_reg;
    Ad5xIfsTestAccess::set_zcolor_supported(backend, false);
    set_print_state(helix::PrintJobState::PAUSED);

    backend.fire_status(make_head_sensor(true));
    REQUIRE(Ad5xIfsTestAccess::head_switch_present(backend));

    backend.fire_status(make_motion_sensor(false));
    // head_filament_ IS now false - and that is exactly why it cannot be trusted.
    REQUIRE_FALSE(Ad5xIfsTestAccess::head_filament(backend));
    // The switch, the actual authority, still says loaded.
    REQUIRE(Ad5xIfsTestAccess::head_switch_present(backend));

    REQUIRE_FALSE(Ad5xIfsTestAccess::head_empty_armed(backend));
    REQUIRE_FALSE(Ad5xIfsTestAccess::evaluate_runout(backend));
    REQUIRE(backend.get_current_action() == AmsAction::IDLE);
}

TEST_CASE_METHOD(Ad5xRunoutFixture,
                 "AD5X IFS runout: a head drop during a tracked load/unload is not a runout",
                 "[ams][ad5x_ifs][runout][phase][1250]") {
    helix::test::RegisteredWired<AmsBackendAd5xIfs> backend_reg;
    auto& backend = *backend_reg;
    Ad5xIfsTestAccess::set_zcolor_supported(backend, false);
    set_print_state(helix::PrintJobState::PAUSED);

    backend.fire_status(make_head_sensor(true));
    Ad5xIfsTestAccess::begin_phase(backend, /*is_unload=*/true);
    backend.fire_status(make_extruder(230.0, 230.0));
    REQUIRE(backend.get_current_action() == AmsAction::CUTTING);

    // The cut drops the head sensor. That is progress, not a runout.
    backend.fire_status(make_head_sensor(false));
    REQUIRE_FALSE(Ad5xIfsTestAccess::head_empty_armed(backend));
    REQUIRE_FALSE(backend.runout_active());

    // Existing phase behaviour is untouched: CUTTING -> UNLOADING on the drop.
    REQUIRE(backend.get_current_action() == AmsAction::UNLOADING);
    REQUIRE(Ad5xIfsTestAccess::operation_detail(backend) == "Retracting filament from nozzle");
    REQUIRE(Ad5xIfsTestAccess::phase_active(backend));
}

TEST_CASE_METHOD(Ad5xRunoutOpFixture,
                 "AD5X IFS runout: a head drop during a tool-change swap is not a runout",
                 "[ams][ad5x_ifs][runout][1250]") {
    // The "operation in flight" gate exists because do_change_tool()
    // sets LOADING but never arms the phase tracker, so gating on
    // phase_tracker_.active alone would pop a runout modal on every multicolour
    // swap that happens to land on a paused job.
    REQUIRE(backend->set_tool_mapping(0, 1).success()); // T0 -> port 2

    backend->fire_status(make_head_sensor(true));
    REQUIRE(backend->change_tool(0).success());
    REQUIRE(backend->has_gcode_containing("A_CHANGE_FILAMENT CHANNEL=2"));
    REQUIRE(backend->get_current_action() == AmsAction::LOADING);

    // Mid-swap the head empties, and the job is paused.
    set_print_state(helix::PrintJobState::PAUSED);
    backend->fire_status(make_head_sensor(false));

    // Nothing armed: the action is LOADING, so an operation is in flight.
    REQUIRE_FALSE(Ad5xIfsTestAccess::head_empty_armed(*backend));
    REQUIRE_FALSE(Ad5xIfsTestAccess::evaluate_runout(*backend));
    REQUIRE_FALSE(backend->runout_active());
    REQUIRE(backend->get_current_action() == AmsAction::LOADING);

    // Even if the action snaps back to IDLE (the legacy head-rise finalize) the
    // dispatch stamp still attributes the window to the swap.
    Ad5xIfsTestAccess::set_action(*backend, AmsAction::IDLE);
    backend->fire_status(make_head_sensor(true));
    backend->fire_status(make_head_sensor(false));
    Ad5xIfsTestAccess::age_head_empty(*backend, std::chrono::seconds(600));
    REQUIRE_FALSE(Ad5xIfsTestAccess::evaluate_runout(*backend));
}

TEST_CASE_METHOD(Ad5xRunoutOpFixture,
                 "AD5X IFS runout: an eject-routed unload suppresses the fault window",
                 "[ams][ad5x_ifs][runout][1250]") {
    // do_unload_filament() has three early returns that hand off to eject_lane()
    // without touching phase_tracker_ or system_info_.action, so the backend
    // stays IDLE right through an operation that legitimately empties the head.
    // The dispatch stamp is the only thing standing between that and a false
    // runout.
    auto& op_backend = *backend;
    set_print_state(helix::PrintJobState::PRINTING);

    seat_then_drop_head(op_backend);
    REQUIRE(Ad5xIfsTestAccess::head_empty_armed(op_backend));
    set_print_state(helix::PrintJobState::PAUSED);

    // Empty head + a requested unload routes to the cold per-lane eject.
    Ad5xIfsTestAccess::set_current_slot(op_backend, 0, false);
    REQUIRE(op_backend.unload_filament(0).success());
    REQUIRE(op_backend.has_gcode_containing("IFS_F11 PRUTOK=1 LEN=1000 SPEED=1200"));
    REQUIRE_FALSE(op_backend.has_gcode_containing("REMOVE_CURRENT_PRUTOK"));

    // The dispatch disarmed the candidate outright.
    REQUIRE_FALSE(Ad5xIfsTestAccess::head_empty_armed(op_backend));
    REQUIRE_FALSE(Ad5xIfsTestAccess::evaluate_runout(op_backend));

    // And a candidate that re-arms inside the suppression window is still
    // attributed to that eject, not to a runout.
    seat_then_drop_head(op_backend);
    Ad5xIfsTestAccess::age_head_empty(op_backend, std::chrono::seconds(600));
    REQUIRE_FALSE(Ad5xIfsTestAccess::evaluate_runout(op_backend));

    // Once the window expires, the same state IS a runout.
    Ad5xIfsTestAccess::age_op_dispatch(op_backend, std::chrono::seconds(600));
    REQUIRE(Ad5xIfsTestAccess::evaluate_runout(op_backend));
    REQUIRE(op_backend.runout_active());
}

// The status line goes with the fault, or the panel keeps describing a runout
// that is over.
TEST_CASE_METHOD(Ad5xRunoutFixture,
                 "AD5X IFS runout: clears on refill, resume, recover and clear_fault",
                 "[ams][ad5x_ifs][runout][clear_fault][1250][2044]") {
    helix::test::StartedBackend<TestableAd5xIfsBackend> backend;
    Ad5xIfsTestAccess::set_zcolor_supported(backend, false);
    set_print_state(helix::PrintJobState::PAUSED);
    seat_then_drop_head(backend);
    REQUIRE(runs_out_after_dwell(backend));
    REQUIRE(backend.get_current_action() == AmsAction::ERROR);
    REQUIRE_FALSE(backend.get_system_info().operation_detail.empty());

    SECTION("filament back at the toolhead") {
        backend.fire_status(make_head_sensor(true));
    }
    SECTION("the print resumes (this is what dismisses the modal)") {
        set_print_state(helix::PrintJobState::PRINTING);
        REQUIRE(Ad5xIfsTestAccess::evaluate_runout(backend));
    }
    SECTION("recover()") {
        REQUIRE(backend.recover().success());
    }
    SECTION("clear_fault()") {
        backend.clear_fault(0);
    }

    CHECK_FALSE(backend.runout_active());
    CHECK_FALSE(Ad5xIfsTestAccess::filament_runout(backend));
    CHECK(backend.get_current_action() == AmsAction::IDLE);
    CHECK(backend.get_system_info().operation_detail.empty());
}

TEST_CASE_METHOD(Ad5xRunoutFixture,
                 "AD5X IFS runout: current_error distinguishes runout from an op timeout",
                 "[ams][ad5x_ifs][runout][error-center][1250]") {
    SECTION("runout on an unhomed toolhead: no Load, and Resume does not lead") {
        helix::test::StartedBackend<AmsBackendAd5xIfs> backend;
        Ad5xIfsTestAccess::set_zcolor_supported(backend, false);
        set_print_state(helix::PrintJobState::PAUSED);
        seat_then_drop_head(backend);
        REQUIRE(runs_out_after_dwell(backend));

        auto ev = backend.current_error();
        REQUIRE(ev.has_value());
        // The runout fault the hook raises is what the trait claims. It arrives
        // only while paused, so it is not owned during the job.
        REQUIRE(backend.traits().raises_runout_fault);
        REQUIRE_FALSE(backend.traits().raises_runout_fault_during_job);
        REQUIRE(ev->source == helix::ErrorSource::IFS);
        REQUIRE(ev->severity == helix::ErrorSeverity::CRITICAL);
        REQUIRE(ev->sticky);
        REQUIRE(ev->title == std::string("Filament runout"));
        CHECK(ev->detail.find("Load filament to the toolhead, then tap Resume.") !=
              std::string::npos);

        REQUIRE(ev->recovery_actions.size() == 3);
        // zMod's RESUME refuses while the head switch reads empty.
        REQUIRE(ev->recovery_actions[0].gcode == "RESUME");
        CHECK(ev->recovery_actions[0].style.empty());
        REQUIRE(ev->recovery_actions[0].needs_hot_nozzle);
        // A plain extruder move in place, no homing, so it cannot reach the
        // loadcell _G28 that shuts the AD5X down mid-job.
        REQUIRE(ev->recovery_actions[1].gcode == "M83\nG1 E50 F600");
        REQUIRE(ev->recovery_actions[1].needs_hot_nozzle);
        REQUIRE(ev->recovery_actions[2].gcode == "IFS_UNLOCK");
        REQUIRE_FALSE(ev->recovery_actions[2].needs_hot_nozzle);

        // Unhomed, INSERT_PRUTOK_IFS's _G28 would probe into the part.
        for (const auto& a : ev->recovery_actions) {
            CHECK(a.gcode.find("INSERT_PRUTOK_IFS") == std::string::npos);
            CHECK(a.gcode.find("A_CHANGE_FILAMENT") == std::string::npos);
        }

        // The same runout on zMod: over the bin with the stock purge, no _G28.
        helix::PrinterDiscovery zmod;
        zmod.parse_objects(json::array(
            {"gcode_macro _G28", "gcode_macro _GOTO_TRASH", "gcode_macro PURGE_FILAMENT"}));
        backend.set_discovery(zmod);
        CHECK(backend.current_error()->recovery_actions[1].gcode == "_GOTO_TRASH\nPURGE_FILAMENT");
    }

    SECTION("runout on a homed toolhead: Load of the lane that ran out leads") {
        helix::test::StartedBackend<AmsBackendAd5xIfs> backend;
        Ad5xIfsTestAccess::set_zcolor_supported(backend, false);
        set_print_state(helix::PrintJobState::PAUSED);
        set_homed_axes("xyz");
        seat_then_drop_head(backend);
        Ad5xIfsTestAccess::set_current_slot(backend, 2);
        REQUIRE(runs_out_after_dwell(backend));
        REQUIRE(Ad5xIfsTestAccess::runout_slot(backend) == 2);

        auto ev = backend.current_error();
        REQUIRE(ev.has_value());
        REQUIRE(ev->recovery_actions.size() == 4);
        const auto& load = ev->recovery_actions[0];
        CHECK(load.log_tag == "ifs::load");
        CHECK(load.gcode == "INSERT_PRUTOK_IFS PRUTOK=3");
        CHECK(load.style == "primary");
        CHECK(load.requires_homed);
        // The macro heats to the lane's own temperature.
        CHECK_FALSE(load.needs_hot_nozzle);
        CHECK(ev->recovery_actions[1].gcode == "RESUME");
        CHECK(ev->recovery_actions[1].style.empty());
        CHECK(ev->recovery_actions[3].gcode == "IFS_UNLOCK");
    }

    SECTION("operation timeout keeps the historical single Recover action") {
        helix::test::StartedBackend<AmsBackendAd5xIfs> backend;
        Ad5xIfsTestAccess::set_zcolor_supported(backend, false);
        Ad5xIfsTestAccess::set_head_filament(backend, true);
        Ad5xIfsTestAccess::begin_phase(backend, /*is_unload=*/true);
        Ad5xIfsTestAccess::check_action_timeout(backend, std::chrono::seconds(600));
        REQUIRE(backend.get_current_action() == AmsAction::ERROR);
        REQUIRE_FALSE(backend.runout_active());

        auto ev = backend.current_error();
        REQUIRE(ev.has_value());
        REQUIRE(ev->title == std::string("Filament System Error"));
        REQUIRE(ev->recovery_actions.size() == 1);
        REQUIRE(ev->recovery_actions[0].gcode == "IFS_UNLOCK");
        REQUIRE(ev->recovery_actions[0].style == "primary");
    }
}

TEST_CASE("AD5X IFS runout actions follow the toolhead switch", "[ams][ad5x_ifs][runout]") {
    AmsBackendAd5xIfs::RunoutRecoveryInputs in;
    in.load_gcode = "INSERT_PRUTOK_IFS PRUTOK=1";
    in.purge_gcode = "M83\nG1 E50 F600";
    in.unlock_gcode = "IFS_UNLOCK";
    in.head_has_filament = true;

    // Head loaded: Resume leads and Load is gone.
    auto actions = AmsBackendAd5xIfs::runout_recovery_actions(in);
    REQUIRE(actions.size() == 3);
    CHECK(actions[0].gcode == "RESUME");
    CHECK(actions[0].style == "primary");
    CHECK(actions[0].needs_hot_nozzle);
    for (const auto& a : actions) {
        CHECK(a.gcode.find("INSERT_PRUTOK_IFS") == std::string::npos);
    }

    // Recover reads as danger only where it resets the module's driver.
    CHECK(actions.back().log_tag == "ifs::unlock");
    CHECK(actions.back().style.empty());
    in.unlock_gcode = "IFS_RESET_DRIVER";
    actions = AmsBackendAd5xIfs::runout_recovery_actions(in);
    REQUIRE_FALSE(actions.empty());
    CHECK(actions.back().style == "danger");
}

// The matrix above only pins what runout_confirm_delay_locked() RETURNS. Nothing
// there reaches evaluate_runout_locked(), and every other runout test ages the
// candidate by 600s — past both thresholds — so a predicate that ignored
// runout_confirm_delay_locked() and hardcoded either constant would sail through
// the whole file. This drives the real predicate on both sides of each config's
// own dwell.
TEST_CASE_METHOD(Ad5xRunoutFixture,
                 "AD5X IFS runout: the predicate honours the per-config confirm delay",
                 "[ams][ad5x_ifs][runout][1250]") {
    // Probe ages are DERIVED from the backend's own runout_confirm_delay()
    // rather than written down, so this asserts the wiring rather than a
    // number: a predicate hardcoding the short constant fires early on a
    // long-dwell config, and one hardcoding the long constant never fires on a
    // short-dwell config. Either way a REQUIRE below goes red.
    constexpr auto kSlack = std::chrono::seconds(5);
    auto dwell_is_load_bearing = [this, kSlack](auto& b) {
        set_print_state(helix::PrintJobState::PAUSED);
        seat_then_drop_head(b);
        REQUIRE(Ad5xIfsTestAccess::head_empty_armed(b));

        const auto dwell = Ad5xIfsTestAccess::runout_confirm_delay(b);
        REQUIRE(dwell > kSlack); // the two probes have to straddle it

        // Just short of the dwell: armed, paused, idle — everything else holds.
        // A too-short threshold raises here.
        Ad5xIfsTestAccess::age_head_empty(b, dwell - kSlack);
        REQUIRE_FALSE(Ad5xIfsTestAccess::evaluate_runout(b));
        REQUIRE_FALSE(b.runout_active());
        REQUIRE(b.get_current_action() == AmsAction::IDLE);
        // The failed probe must leave the candidate armed, or the second probe
        // would be testing nothing.
        REQUIRE(Ad5xIfsTestAccess::head_empty_armed(b));

        // Just past it. A too-long threshold fails to raise here.
        Ad5xIfsTestAccess::age_head_empty(b, dwell + kSlack);
        REQUIRE(Ad5xIfsTestAccess::evaluate_runout(b));
        REQUIRE(b.runout_active());
        REQUIRE(b.get_current_action() == AmsAction::ERROR);
        return dwell;
    };

    // Stock zMod: no plugin, ANALOG_PRUTOK always-on -> the long dwell.
    helix::test::StartedBackend<AmsBackendAd5xIfs> stock;
    Ad5xIfsTestAccess::set_zcolor_supported(stock, false);
    const auto stock_dwell = dwell_is_load_bearing(stock);

    // Plugin installed with backup definitively OFF -> the short dwell. This is
    // the only config that still gets it.
    helix::test::StartedBackend<AmsBackendAd5xIfs> backup_off;
    Ad5xIfsTestAccess::set_zcolor_supported(backup_off, false);
    Ad5xIfsTestAccess::set_has_ifs_vars(backup_off, true);
    Ad5xIfsTestAccess::set_var_prefix(backup_off, "less_waste");
    backup_off.fire_status(make_ifs_vars_macro(json{{"variable_backup", 0}}));
    const auto backup_off_dwell = dwell_is_load_bearing(backup_off);

    // Plugin installed with backup ON -> back to the long dwell.
    helix::test::StartedBackend<AmsBackendAd5xIfs> backup_on;
    Ad5xIfsTestAccess::set_zcolor_supported(backup_on, false);
    Ad5xIfsTestAccess::set_has_ifs_vars(backup_on, true);
    Ad5xIfsTestAccess::set_var_prefix(backup_on, "bambufy");
    backup_on.fire_status(make_ifs_vars_macro(json{{"variable_backup", 1}}));
    const auto backup_on_dwell = dwell_is_load_bearing(backup_on);

    // Without this the three probes above could all be straddling one shared
    // number, and "honours the per-config delay" would mean nothing.
    CHECK(backup_off_dwell < stock_dwell);
    CHECK(backup_off_dwell < backup_on_dwell);
    CHECK(stock_dwell == backup_on_dwell);
}

TEST_CASE_METHOD(Ad5xRunoutFixture, "AD5X IFS runout: the Purge holds to the lane's flow limit",
                 "[ams][ad5x_ifs][runout][purge_flow]") {
    helix::test::ScopedMaterialFlow flow;
    helix::test::StartedBackend<AmsBackendAd5xIfs> backend;
    Ad5xIfsTestAccess::set_zcolor_supported(backend, false);
    set_print_state(helix::PrintJobState::PAUSED);
    seat_then_drop_head(backend);
    REQUIRE(runs_out_after_dwell(backend));
    Ad5xIfsTestAccess::set_runout_state(backend, 0, /*has_ifs_vars=*/false, std::nullopt);

    const auto purge = [&](const std::string& material, const std::string& catalog_id) {
        Ad5xIfsTestAccess::set_lane_filament(backend, 0, material, catalog_id);
        return backend.current_error()->recovery_actions[1].gcode;
    };
    CHECK(purge("PLA", "") == "M83\nG1 E50 F299");
    CHECK(purge("PLA", "bambu-lab-bambu-pla-basic") == "M83\nG1 E50 F523");
    flow.user_limit("PLA", 6.0f);
    CHECK(purge("PLA", "bambu-lab-bambu-pla-basic") == "M83\nG1 E50 F149");
    {
        helix::test::ScopedFilamentDiameter wide(2.85f);
        CHECK(purge("PLA", "bambu-lab-bambu-pla-basic") == "M83\nG1 E50 F56");
    }
    CHECK(purge("", "") == "M83\nG1 E50 F600");
}
