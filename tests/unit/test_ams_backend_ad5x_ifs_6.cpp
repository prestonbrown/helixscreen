// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../lvgl_test_fixture.h"
#include "../test_helpers/ad5x_ifs_test_fixtures.h"
#include "ams_backend_ad5x_ifs.h"
#include "ams_backend_afc.h"
#include "ams_state.h"
#include "ams_step_operation.h"
#include "ams_types.h"
#include "filament_op_router.h"
#include "filament_slot_override.h"
#include "lane_source_store.h"
#include "lane_translation.h"
#include "moonraker_api_mock.h"
#include "printer_state.h"
#include "test_helpers/ad5x_ifs_test_access.h"
#include "test_helpers/backend_harness.h"
#include "test_helpers/gcode_recording_api.h"
#include "test_helpers/registered_backend.h"
#include "test_helpers/seeded_override.h"

#include <chrono>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using helix::Ad5xIfsTestAccess;
using helix::AmsAction;
using helix::AmsBackend;
using helix::AmsBackendAd5xIfs;
using helix::AmsError;
using helix::AmsResult;
using helix::SlotInfo;
using helix::StepOperationType;

using helix::test::Ad5xIfsTmpJsonFile;
using helix::test::json;
using helix::test::make_extruder;
using helix::test::QuietRunningAd5xIfs;
using helix::test::RegisteredAd5xIfs;
using helix::test::RunningAd5xIfs;
using helix::test::slot_row;
using helix::test::TestableAd5xIfsBackend;
using helix::test::WiredAd5xIfs;
using json = nlohmann::json;

// A load over another lane takes that one out first, and the console says so. It is still a load.
TEST_CASE("AD5X IFS the console's unload line turns only a load with no lane to swap",
          "[ams][ad5x_ifs][phase][1065]") {
    struct Row {
        const char* name;
        int seated; // IFS_STATUS Chan, 0 = none
        AmsAction shown;
    };
    for (const Row& row : {Row{"nothing seated", 0, AmsAction::CUTTING},
                           {"same lane", 2, AmsAction::CUTTING},
                           {"another lane", 4, AmsAction::LOADING}}) {
        INFO(row.name);
        TestableAd5xIfsBackend backend;
        Ad5xIfsTestAccess::set_running(backend, true);
        Ad5xIfsTestAccess::set_zcolor_supported(backend, false);
        if (row.seated) {
            AmsBackendAd5xIfs::ZColorSilentResult r;
            r.saw_valid_response = true;
            r.ifs_active = true;
            r.ifs_chan = row.seated;
            Ad5xIfsTestAccess::apply_zcolor_result(backend, r);
        }
        REQUIRE(backend.load_filament(1).success());
        Ad5xIfsTestAccess::on_gcode_response_line(backend, "// Unloading filament from IFS");
        Ad5xIfsTestAccess::status_frame(backend, helix::test::make_extruder(230.0, 230.0));
        CHECK(backend.get_current_action() == row.shown);
    }
}

TEST_CASE_METHOD(QuietRunningAd5xIfs,
                 "AD5X IFS unload_filament(-1) with empty toolhead and no known lane fails loudly",
                 "[ams][ad5x_ifs][unload]") {
    // Nothing at the head, no seated channel, no active slot: there is nothing
    // to unload. Return a real error (the sidebar toasts it) rather than
    // eject_lane(-1)'s invalid-slot, which callers swallow.
    Ad5xIfsTestAccess::set_current_slot(backend, -1, /*filament_loaded=*/false);
    Ad5xIfsTestAccess::set_head_filament(backend, false);

    AmsError err = backend.unload_filament(-1);
    REQUIRE_FALSE(err.success());
    REQUIRE(err.result == AmsResult::WRONG_STATE);
    REQUIRE_FALSE(err.user_msg.empty());
    REQUIRE(backend.captured_gcodes.empty());
}

// The release reaches BOTH stores that hold a lane's truth - #981, #1646
//
// overrides_ and the lane source store overlap. The override strip alone is
// not a release: the lane's LocalUser record outranks the vendor cache, so a
// colour left standing there goes on painting over the firmware truth the
// CHANGE_ZCOLOR just authored. These three pin the whole retraction - what it
// takes, what it keeps, and that it happens only on a real release.

TEST_CASE("AD5X IFS a firmware frame that releases nothing leaves the user's colour winning",
          "[ams][ad5x_ifs][981]") {
    // The counterweight to the two above. Only a deliberate CHANGE_ZCOLOR
    // releases the locks; an ordinary firmware reading is what the locks exist
    // to outrank, so the user's choice has to survive one intact.
    Ad5xIfsTmpJsonFile tmp("981_frame_releases_nothing",
                           R"({"FFMInfo":{"ffmColor1":"#898989","ffmType1":"PETG"}})");
    helix::test::RegisteredBackend<TestableAd5xIfsBackend> backend_reg;
    auto& backend = *backend_reg;
    Ad5xIfsTestAccess::set_running(backend, true);
    Ad5xIfsTestAccess::set_zcolor_supported(backend, false);
    Ad5xIfsTestAccess::set_local_adventurer_json_path(backend, tmp.path.string());

    Ad5xIfsTestAccess::set_port_presence(backend, 0, true);
    Ad5xIfsTestAccess::set_color(backend, 0, "898989");
    Ad5xIfsTestAccess::set_material(backend, 0, "PETG");

    SlotInfo edit = backend.get_slot_info(0);
    edit.color_rgb = 0xFFFFFF;
    edit.material = "SILK";
    edit.brand = "Sunlu";
    helix::test::edit_slot_as_user(backend, 0, edit);

    // Firmware states a different colour and type, with no CHANGE_ZCOLOR
    // behind it: the post-print FFMInfo revert this lock was added for.
    Ad5xIfsTestAccess::set_color(backend, 0, "FEF043");
    Ad5xIfsTestAccess::set_material(backend, 0, "PLA");

    const SlotInfo after = backend.get_slot_info(0);
    CHECK(after.color_rgb == 0xFFFFFF);
    CHECK(after.material == "SILK");
    CHECK(after.brand == "Sunlu");

    const helix::ams::LaneSources sources = helix::ams::lane_sources(backend_reg.lane(0));
    REQUIRE(sources.pending.has_value());
    CHECK(sources.pending->color_rgb == 0xFFFFFFu);
    CHECK(sources.pending->material == "SILK");
}

// CHANGE_ZCOLOR TYPE=/HEX= in-gcode parameter extraction (#1065).
//
// When zmod's COLOR macro is invoked (from Mainsail, the AD5X LCD, or — most
// commonly — HelixScreen's own ActionPromptModal rendering zmod's prompt), it
// emits `CHANGE_ZCOLOR SLOT=N [TYPE=X] [HEX=YYYYYY]` to the gcode stream.
// The TYPE=/HEX= parameters ARE the user's intent at the moment of emission,
// BEFORE any firmware propagation lag.
//
// Deferring entirely to a follow-up GET_ZCOLOR SILENT=1 query for the new
// color/material is too slow: that query queues on Klipper's serial gcode line
// behind any running IFS operation (INSERT_PRUTOK_IFS, IFS_F11 eject, even
// unrelated long macros), so it can take 1-3 minutes to return — or hit the 60s
// RPC timeout and miss entirely (bundle NJB2U558: GET_ZCOLOR timed out 1m after a
// ch4 type change while a load op was running; the display stayed stale for
// minutes).
//
// So TYPE=/HEX= are extracted from the gcode token itself and written straight
// to colors_/materials_ + baselines + update_slot_from_state. The follow-up
// GET_ZCOLOR is a confirming no-op rather than the only path to refresh.

// The CHANGE_ZCOLOR line carries the new TYPE/HEX, so the slot updates without
// waiting on a GET_ZCOLOR that can sit minutes behind a queued IFS op (#1065).
// The baselines move with it, so that later reply reads as unchanged. SILENT is
// off, so only the gcode line can have done it.
TEST_CASE("AD5X IFS CHANGE_ZCOLOR TYPE=/HEX= update get_slot_info immediately",
          "[ams][ad5x_ifs][1065]") {
    struct Row {
        const char* name;
        int slot;
        const char* color;
        const char* material;
        std::vector<std::string> lines;
        const char* expected_material;
        uint32_t expected_color;
        bool material_baseline;
        bool color_baseline;
    };
    const Row rows[] = {
        {"TYPE= alone",
         3,
         "FEF043",
         "PETG",
         {"CHANGE_ZCOLOR SLOT=4 TYPE=ABS"},
         "ABS",
         0xFEF043,
         true,
         false},
        {"HEX= alone",
         1,
         "FFFFFF",
         "PETG",
         {"CHANGE_ZCOLOR SLOT=2 HEX=2750E0"},
         "PETG",
         0x2750E0,
         false,
         true},
        {"TYPE= and HEX= together",
         0,
         "000000",
         "PLA",
         {"CHANGE_ZCOLOR SLOT=1 TYPE=PETG HEX=F95D73"},
         "PETG",
         0xF95D73,
         true,
         true},
        {"lower-case HEX=",
         0,
         "000000",
         "PLA",
         {"CHANGE_ZCOLOR SLOT=1 TYPE=PETG HEX=fef043"},
         "PETG",
         0xFEF043,
         true,
         true},
        {"one after the other",
         1,
         "FFFFFF",
         "PETG",
         {"CHANGE_ZCOLOR SLOT=2 HEX=2750E0", "CHANGE_ZCOLOR SLOT=2 TYPE=PLA"},
         "PLA",
         0x2750E0,
         true,
         true},
        {"HEX= that is not hex",
         0,
         "FF0000",
         "PLA",
         {"CHANGE_ZCOLOR SLOT=1 HEX=NOTHEX TYPE=PETG"},
         "PETG",
         0xFF0000,
         true,
         false},
        // The native screen echoes a button's |style|hex suffix right after TYPE=.
        {"TYPE= ends at '|'",
         3,
         "F72224",
         "SILK",
         {"RESPOND MSG=\"CHANGE_ZCOLOR SLOT=4 TYPE=SILK|primary|F72224\""},
         "SILK",
         0xF72224,
         true,
         false},
    };
    for (const Row& r : rows) {
        INFO(r.name);
        TestableAd5xIfsBackend backend;
        Ad5xIfsTestAccess::set_running(backend, true);
        Ad5xIfsTestAccess::set_zcolor_supported(backend, false);
        Ad5xIfsTestAccess::set_port_presence(backend, r.slot, true);
        Ad5xIfsTestAccess::set_color(backend, r.slot, r.color);
        Ad5xIfsTestAccess::set_material(backend, r.slot, r.material);

        for (const auto& line : r.lines) {
            REQUIRE_FALSE(Ad5xIfsTestAccess::on_gcode_response_line(backend, line));
        }

        const SlotInfo info = backend.get_slot_info(r.slot);
        CHECK(info.material == r.expected_material);
        CHECK(info.color_rgb == r.expected_color);
        // An external edit records nothing for a slot the user never edited.
        CHECK_FALSE(Ad5xIfsTestAccess::get_override(backend, r.slot).has_value());
        if (r.material_baseline) {
            CHECK(Ad5xIfsTestAccess::last_firmware_material(backend, r.slot).value_or("") ==
                  r.expected_material);
        }
        if (r.color_baseline) {
            CHECK(Ad5xIfsTestAccess::last_firmware_color(backend, r.slot).value_or(0) ==
                  r.expected_color);
        }
    }
}

// The root COLOR menu's "<n>: <type>" rows are what the firmware holds. After a
// tap we sent, its re-render is the only thing that says the value changed, so
// a row applies at once; an unchanged row writes nothing.
TEST_CASE_METHOD(QuietRunningAd5xIfs, "AD5X IFS COLOR-menu slot rows are firmware snapshots",
                 "[ams][ad5x_ifs][1065][1806]") {
    for (int slot = 0; slot < 2; ++slot) {
        Ad5xIfsTestAccess::set_port_presence(backend, slot, true);
        Ad5xIfsTestAccess::set_color(backend, slot, slot ? "FFFFFF" : "F330F9");
        Ad5xIfsTestAccess::set_material(backend, slot, "PETG");
    }
    auto feed = [this](const std::string& line) {
        REQUIRE_FALSE(Ad5xIfsTestAccess::on_gcode_response_line(backend, line));
    };
    const size_t before = Ad5xIfsTestAccess::external_sync_count(backend);

    feed(slot_row(1, "SILK", "F330F9"));
    CHECK(backend.get_slot_info(0).material == "SILK");
    CHECK(backend.get_slot_info(0).color_rgb == 0xF330F9);
    CHECK(Ad5xIfsTestAccess::last_firmware_material(backend, 0).value_or("") == "SILK");
    const size_t after_first = Ad5xIfsTestAccess::external_sync_count(backend);
    CHECK(after_first > before);

    feed(slot_row(2, "PETG", "FFFFFF"));
    for (int i = 0; i < 3; ++i) {
        feed(slot_row(1, "SILK", "F330F9"));
    }
    CHECK(Ad5xIfsTestAccess::external_sync_count(backend) == after_first);
    CHECK(backend.get_slot_info(1).material == "PETG");
    CHECK(backend.get_slot_info(1).color_rgb == 0xFFFFFF);
    CHECK_FALSE(Ad5xIfsTestAccess::get_override(backend, 1).has_value());

    // Current Z-Mod puts the button color in the third field and drops the
    // fourth (#1806).
    feed("// action:prompt_button 1: SILK|RUN_ZCOLOR SLOT=1 HEX=21CC3D TYPE=SILK|21CC3D");
    CHECK(backend.get_slot_info(0).color_rgb == 0x21CC3D);
}

// Z-Mod reports a freshly inserted lane's type as "?", its "nothing assigned"
// marker. Taken in as a material it reaches lane_data and makes an unlabelled
// lane look like it holds a spool (prestonbrown/helixscreen#2086).
TEST_CASE("AD5X IFS GET_ZCOLOR reads Z-Mod's ? type as no material", "[ams][ad5x_ifs][2086]") {
    std::vector<std::string> lines = {
        "// Extruder: None (1) | IFS: True",
        "// 1: PLA/FFFFFF",
        "// 2: ?/",
        "// 4: ?",
    };
    auto r = helix::ad5x::parse_zcolor_silent(lines);
    REQUIRE(r.slots[0].has_value());
    CHECK(r.slots[0]->material == "PLA");
    REQUIRE(r.slots[1].has_value());
    CHECK(r.slots[1]->material.empty());
    REQUIRE(r.slots[3].has_value());
    CHECK(r.slots[3]->material.empty());
}

TEST_CASE_METHOD(QuietRunningAd5xIfs, "AD5X IFS load and unload publish the busy state on dispatch",
                 "[ams][ad5x_ifs][load][unload]") {
    const bool unload = GENERATE(false, true);
    CAPTURE(unload);
    if (unload) {
        // Head loaded with no active slot: FFMInfo.channel names the lane.
        Ad5xIfsTestAccess::set_head_filament(backend, true);
        Ad5xIfsTestAccess::set_current_slot(backend, -1, true);
        Ad5xIfsTestAccess::set_ffm_channel(backend, 2);
        Ad5xIfsTestAccess::set_ffm_file_channel(backend, 2);
    }
    int state_changed_events = 0;
    backend.set_event_callback([&](const std::string& event, const std::string&) {
        if (event == AmsBackend::EVENT_STATE_CHANGED) {
            ++state_changed_events;
        }
    });

    REQUIRE((unload ? backend.unload_filament(-1) : backend.load_filament(0)).success());
    CHECK(backend.get_current_action() != AmsAction::IDLE);
    CHECK(Ad5xIfsTestAccess::job_running(backend));
    CHECK(state_changed_events >= 1);

    // Cancel waits behind the script, and is the way out of a screen its answer never frees.
    const auto first_failed = backend.captured_error;
    REQUIRE(backend.can_cancel_operation());
    REQUIRE(backend.cancel().success());
    CHECK(backend.captured_gcodes.back() == "IFS_UNLOCK");
    CHECK(backend.get_current_action() == AmsAction::IDLE);
    CHECK(backend.get_system_info().operation_phase == -1);

    const bool another = GENERATE(false, true);
    if (another) {
        REQUIRE(backend.load_filament(1).success());
    }
    first_failed(helix::test::macro_error(MoonrakerErrorType::JSON_RPC_ERROR, "Cutter jammed"));
    helix::test::drain_queue();
    // The canceled script's answer still counts, but never for a newer operation.
    CHECK(Ad5xIfsTestAccess::job_running(backend) == another);
    CHECK((backend.get_current_action() == AmsAction::ERROR) == !another);
}

TEST_CASE("AD5X IFS Cancel while the toolhead homes keeps the load from going out",
          "[ams][ad5x_ifs][load]") {
    struct Unhomed : helix::test::LiveAckAd5xIfsBackend {
        helix::test::GcodeRecordingApi held{printer.client, get_printer_state()};
        Unhomed() {
            api_ = &held;
        }
        bool toolhead_homed() const override {
            return false;
        }
    } backend;
    backend.held.hold_acks = true;
    REQUIRE(backend.load_filament(0).success());
    REQUIRE(backend.cancel().success());
    backend.held.ack_held();
    helix::test::drain_queue();
    CHECK(backend.held.sent == std::vector<std::string>{"G28", "IFS_UNLOCK"});
    CHECK(backend.get_current_action() == AmsAction::IDLE);
}

// Granular step tracker (mirror Snapmaker): the AD5X synthesizes 3 phases for
// load/unload from extruder temp + head sensor; expose them as a backend step
// model + the operation_phase subject so the right-side vertical tracker shows
// "Heat nozzle -> Cut filament -> Retract" (unload) and
// "Heat nozzle -> Feed filament -> Purge" (load).

TEST_CASE_METHOD(RegisteredAd5xIfs, "AD5X IFS steps project the action its phase machine assigns",
                 "[ams][ad5x_ifs][coarse]") {
    const auto unload = backend.get_operation_step_model(StepOperationType::UNLOAD);
    CHECK(unload.action_at(0) == AmsAction::HEATING);
    CHECK(unload.action_at(1) == AmsAction::CUTTING);
    CHECK(unload.action_at(2) == AmsAction::UNLOADING);

    for (auto op : {StepOperationType::LOAD_FRESH, StepOperationType::LOAD_SWAP}) {
        const auto load = backend.get_operation_step_model(op);
        CHECK(load.action_at(0) == AmsAction::HEATING);
        CHECK(load.action_at(1) == AmsAction::LOADING);
        CHECK(load.action_at(2) == AmsAction::PURGING);
    }
}

// A refused operation raises a sticky CRITICAL IFS event whose first recovery is IFS_UNLOCK.
TEST_CASE_METHOD(QuietRunningAd5xIfs,
                 "AD5X IFS error-center: a refused op raises a recoverable CRITICAL event",
                 "[ams][ad5x_ifs][error-center]") {
    REQUIRE(backend.load_filament(1).success());
    REQUIRE_FALSE(backend.current_error().has_value());
    helix::test::answer(backend, "Cutter jammed");

    auto ev = backend.current_error();
    REQUIRE(ev.has_value());
    CHECK(ev->severity == helix::ErrorSeverity::CRITICAL);
    CHECK(ev->source == helix::ErrorSource::IFS);
    CHECK(ev->sticky);
    REQUIRE_FALSE(ev->recovery_actions.empty());
    CHECK(ev->recovery_actions[0].gcode == "IFS_UNLOCK");

    REQUIRE(backend.recover().success());
    helix::test::answer(backend);
    CHECK_FALSE(backend.current_error().has_value());
}

// Firmware-dropped-pointer wrong-lane unload cut (bundle 5HR3HHS6)
//
// current_slot < 0 (firmware dropped its active pointer) while IFS_STATUS
// "Chan" still reports a physically seated port. A tap on a NON-seated slot
// must cold-eject that lane, NOT toolhead-cut the seated one. A tap ON the
// seated slot must still take the heated toolhead unload.

TEST_CASE_METHOD(RunningAd5xIfs,
                 "AD5X IFS eject_lane schedules a status re-read on success (FIX 2)",
                 "[ams][ad5x_ifs]") {
    // Leave zcolor_silent_supported_ at its default (true) so schedule_zcolor_query
    // passes its gate and bumps the diagnostic schedule counter synchronously.
    REQUIRE(Ad5xIfsTestAccess::zcolor_silent_supported(backend));

    const uint32_t before = Ad5xIfsTestAccess::zcolor_schedule_count(backend);
    REQUIRE(backend.eject_lane(1).success());

    // The successful eject must request a fresh status read so the UI refreshes.
    REQUIRE(Ad5xIfsTestAccess::zcolor_schedule_count(backend) == before + 1);
}
