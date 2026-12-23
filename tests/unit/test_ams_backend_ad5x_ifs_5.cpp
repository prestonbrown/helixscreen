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
#include "printer_discovery.h"
#include "printer_state.h"
#include "test_helpers/ad5x_ifs_test_access.h"
#include "test_helpers/backend_harness.h"
#include "test_helpers/registered_backend.h"
#include "test_helpers/scoped_language.h"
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
using helix::AmsError;
using helix::AmsResult;
using helix::SlotInfo;
using helix::SlotStatus;

using helix::test::Ad5xIfsTmpCacheDir;
using helix::test::Ad5xIfsTmpJsonFile;
using helix::test::drain_queue;
using helix::test::json;
using helix::test::LiveAckAd5xIfsBackend;
using helix::test::macro_error;
using helix::test::make_save_variables;
using helix::test::RegisteredAd5xIfs;
using helix::test::RunningAd5xIfs;
using helix::test::seat_unrecorded_zmod;
using helix::test::TestableAd5xIfsBackend;
using json = nlohmann::json;

// Which console lines re-read the slots. With our own GET_ZCOLOR in flight,
// zmod echoes RUN_ZCOLOR/CHANGE_ZCOLOR tokens and its response rows: every line
// is buffered and nothing re-arms, or the listener loops on its own echo. With
// no query in flight, a RUN_ZCOLOR/CHANGE_ZCOLOR token, or zmod's bare,
// non-localized `Extruder: <N>` channel-commit line from _SET_EXTRUDER_SLOT
// (an unload through zmod's own macro carries no colour token), schedules one
// re-read. The bare form is strict: SILENT responses and prompts carry an
// " | IFS:" suffix, slot rows read "1: PLA/FFFFFF", and the unload dialog
// DEFINITION echoes IN_ZCOLOR when it renders, not when it runs.
TEST_CASE("AD5X IFS listener re-reads only on external colour or unload lines",
          "[ams][ad5x_ifs][zcolor]") {
    struct Row {
        const char* line;
        bool query_in_flight;
        bool buffered;
        uint32_t scheduled;
    };
    const Row rows[] = {
        {"// RUN_ZCOLOR slot=2 color=FF0000", true, true, 0},
        {"// CHANGE_ZCOLOR slot=3", true, true, 0},
        {"// Extruder: None (1) | IFS: True", true, true, 0},
        {"// 2: PLA/2750E0", true, true, 0},
        {"// CHANGE_ZCOLOR slot=1 color=00FF00", false, false, 1},
        // Captured live: AD5X, unloading lane 3 while lane 4 active
        {"Extruder: 3", false, false, 1},
        {"// Extruder: 2", false, false, 1},
        {"// Extruder: 1: PLA/FF0000 | IFS: True", false, false, 0},
        {"// Extruder: None (1) | IFS: True", false, false, 0},
        {"ok", false, false, 0},
        {"// 2: PETG/00FF00", false, false, 0},
        {"// action:prompt_button Unload|IN_ZCOLOR SLOT=3 NAPR=1|primary|", false, false, 0},
    };
    for (const Row& r : rows) {
        DYNAMIC_SECTION(r.line << (r.query_in_flight ? " (query in flight)" : "")) {
            helix::test::RegisteredBackend<AmsBackendAd5xIfs> backend_reg(nullptr, nullptr);
            AmsBackendAd5xIfs& backend = *backend_reg;
            Ad5xIfsTestAccess::set_zcolor_query_active(backend, r.query_in_flight);
            const uint32_t before = Ad5xIfsTestAccess::zcolor_schedule_count(backend);
            REQUIRE(Ad5xIfsTestAccess::zcolor_buffer_size(backend) == 0);

            CHECK(Ad5xIfsTestAccess::on_gcode_response_line(backend, r.line) == r.buffered);
            CHECK(Ad5xIfsTestAccess::zcolor_buffer_size(backend) == (r.buffered ? 1u : 0u));
            CHECK(Ad5xIfsTestAccess::zcolor_schedule_count(backend) == before + r.scheduled);
        }
    }
}

// A single user color edit makes zmod re-emit its "Select print materials"
// prompt, which echoes a burst of CHANGE_ZCOLOR tokens on the console (20+ in a
// 40ms window — bundle ACJRZBXJ, an old-zmod AD5X). schedule_zcolor_query must
// not submit one HttpExecutor::fast() worker per line, each holding a pool slot
// through its 500ms debounce sleep while only a single query ever fires. The
// zcolor_schedule_armed_ gate coalesces the burst into one in-flight worker.
TEST_CASE_METHOD(RegisteredAd5xIfs,
                 "AD5X IFS coalesces a burst of color-change triggers into one debounce worker",
                 "[ams][ad5x_ifs][zcolor]") {
    Ad5xIfsTestAccess::set_zcolor_query_active(backend, false);

    const uint32_t sched_before = Ad5xIfsTestAccess::zcolor_schedule_count(backend);
    const uint32_t submit_before = Ad5xIfsTestAccess::zcolor_worker_submit_count(backend);
    REQUIRE_FALSE(Ad5xIfsTestAccess::zcolor_schedule_armed(backend));

    constexpr int kBurst = 20;
    for (int i = 0; i < kBurst; ++i) {
        Ad5xIfsTestAccess::on_gcode_response_line(backend,
                                                  "// CHANGE_ZCOLOR SLOT=2 HEX=F72224 TYPE=PLA");
    }

    // Every trigger is seen (diagnostic counter rises by the full burst)...
    CHECK(Ad5xIfsTestAccess::zcolor_schedule_count(backend) == sched_before + kBurst);
    // ...but only ONE debounce worker was submitted; the rest hit the armed gate.
    CHECK(Ad5xIfsTestAccess::zcolor_worker_submit_count(backend) == submit_before + 1);
    CHECK(Ad5xIfsTestAccess::zcolor_schedule_armed(backend));
}

// JSON-content poll dedup
//
// poll_adventurer_json downloads Adventurer5M.json and only parses + fires
// GET_ZCOLOR when the body has changed vs. last seen. The comparison is
// content-equality on the raw JSON string. Tests drive the comparison
// helper directly so they don't depend on a live download path.

TEST_CASE_METHOD(RegisteredAd5xIfs,
                 "AD5X IFS note_json_content reports changed only on different bytes",
                 "[ams][ad5x_ifs][zcolor]") {
    const std::string a = R"({"FFMInfo":{"ffmColor1":"#FF0000","ffmType1":"PLA"}})";
    const std::string b = R"({"FFMInfo":{"ffmColor1":"#00FF00","ffmType1":"PETG"}})";

    // First-ever observation is "changed" (last_json_content_ starts empty).
    CHECK(Ad5xIfsTestAccess::note_json_content(backend, a));
    // Re-observing the same content is NOT changed.
    CHECK_FALSE(Ad5xIfsTestAccess::note_json_content(backend, a));
    CHECK_FALSE(Ad5xIfsTestAccess::note_json_content(backend, a));
    // A different body flips back to changed.
    CHECK(Ad5xIfsTestAccess::note_json_content(backend, b));
    // And steady-state again on b.
    CHECK_FALSE(Ad5xIfsTestAccess::note_json_content(backend, b));
}

// An empty file is the state that crashed Klipper, so the local write replaces
// it with a fresh FFMInfo block. With no path it fails, and the caller uploads
// through Moonraker.
TEST_CASE("AD5X IFS write_adventurer_json_local updates one lane of the file on disk",
          "[ams][ad5x_ifs][local_write]") {
    struct Row {
        const char* name;
        const char* before; // nullptr = no path configured
        int slot;
        const char* expected; // FFMInfo keys after, nullptr = refused
    };
    const Row rows[] = {
        {"four lanes",
         R"({"FFMInfo":{"ffmColor1":"#FF0000","ffmType1":"PLA","ffmColor2":"#00FF00",
             "ffmType2":"PETG","ffmColor3":"#0000FF","ffmType3":"ABS"}})",
         0,
         R"({"ffmColor1":"#AABBCC","ffmType1":"TPU","ffmColor2":"#00FF00","ffmType2":"PETG",
             "ffmColor3":"#0000FF","ffmType3":"ABS"})"},
        {"no FFMInfo", "{}", 1, R"({"ffmColor2":"#AABBCC","ffmType2":"TPU"})"},
        {"an empty file", "", 0, R"({"ffmColor1":"#AABBCC","ffmType1":"TPU"})"},
        {"no path", nullptr, 0, nullptr},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        helix::test::RegisteredBackend<AmsBackendAd5xIfs> backend_reg(nullptr, nullptr);
        AmsBackendAd5xIfs& backend = *backend_reg;
        Ad5xIfsTmpJsonFile tmp("local_write", row.before ? row.before : "");
        if (row.before) {
            std::ofstream(tmp.path) << row.before;
            Ad5xIfsTestAccess::set_local_adventurer_json_path(backend, tmp.path.string());
        }
        const auto err =
            Ad5xIfsTestAccess::write_adventurer_json_local(backend, row.slot, "AABBCC", "TPU");
        CHECK(err.success() == (row.expected != nullptr));
        if (!row.expected) {
            continue;
        }
        std::ifstream f(tmp.path);
        std::stringstream ss;
        ss << f.rdbuf();
        const auto doc = json::parse(ss.str());
        const json expected = json::parse(row.expected);
        for (const auto& [key, value] : expected.items()) {
            CAPTURE(key);
            CHECK(doc["FFMInfo"][key] == value);
        }
        CHECK(helix::test::staging_files_beside(tmp.path.string()) == 0);
    }
}

// #904: stale-plugin-data fallback + user-defined material types

// TMTYD's printer in #904 had bambufy_tools=[4,2,4,3,...] AND
// less_waste_tools=[2,1,3,4] left over from past plugin activations, with
// neither plugin currently driving state. Without the fallback, our prefix
// detection picks bambufy first and applies [4,2,4,3,...] — putting T0 on
// port 4 and breaking every per-port T-badge in the UI. The fallback rule:
// when both prefixes have _tools arrays AND they disagree, neither is
// authoritative; revert to the default 1:1 mapping.
// Which plugin's tool table wins (#904). One prefix with a custom table, or two
// that agree, is applied as written. Two non-default tables that disagree name
// no single routing, so the map falls back to 1:1 (T0->port 1 ... T3->port 4,
// the rest unmapped) and each port's T-badge follows it: with TMTYD's data,
// bambufy_tools[0]=4 would otherwise badge port 4 as T0.
TEST_CASE("AD5X IFS #904 picks the tool map from the plugin prefixes",
          "[ams][ad5x_ifs][issue_904]") {
    const auto same = json::array({2, 1, 4, 3, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5});
    struct Row {
        const char* name;
        json vars;
        std::vector<int> first_four;
    };
    const Row rows[] = {
        // TMTYD's exact data
        {"two disagreeing prefixes fall back to 1:1",
         {{"bambufy_tools", json::array({4, 2, 4, 3, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4})},
          {"bambufy_current_tool", -1},
          {"less_waste_tools", json::array({2, 1, 3, 4})},
          {"less_waste_current_tool", -1}},
         {1, 2, 3, 4}},
        {"one prefix with a custom table is honoured",
         {{"bambufy_tools", json::array({3, 2, 1, 0, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5})},
          {"bambufy_current_tool", -1}},
         {3, 2, 1, 0}},
        {"two agreeing prefixes are applied",
         {{"bambufy_tools", same}, {"less_waste_tools", same}},
         {2, 1, 4, 3}},
    };
    for (const Row& r : rows) {
        DYNAMIC_SECTION(r.name) {
            helix::test::RegisteredWired<AmsBackendAd5xIfs> backend_reg;
            auto& backend = *backend_reg;
            Ad5xIfsTestAccess::set_ifs_macro_confirmed_missing(backend, false);
            backend.fire_status(make_save_variables(r.vars));

            auto map = Ad5xIfsTestAccess::tool_map(backend);
            for (size_t i = 0; i < r.first_four.size(); ++i) {
                INFO("tool " << i);
                CHECK(map[i] == r.first_four[i]);
            }
        }
    }

    SECTION("the 1:1 fallback unmaps the rest and badges each port by it") {
        helix::test::RegisteredWired<AmsBackendAd5xIfs> backend_reg;
        auto& backend = *backend_reg;
        Ad5xIfsTestAccess::set_ifs_macro_confirmed_missing(backend, false);
        backend.fire_status(make_save_variables(rows[0].vars));
        auto map = Ad5xIfsTestAccess::tool_map(backend);
        for (size_t i = 4; i < map.size(); ++i) {
            CHECK(map[i] == AmsBackendAd5xIfs::kUnmappedPort);
        }
        CHECK(backend.get_slot_info(3).mapped_tool == 3);
    }
}

// bambufy_custom_types extend the firmware's whitelist, so saving a lane does
// not rewrite its PLA+ to PLA (#904).
TEST_CASE("AD5X IFS #904 custom types are offered and survive an edit",
          "[ams][ad5x_ifs][issue_904]") {
    Ad5xIfsTmpCacheDir tmp("issue_904_pla_plus");
    helix::test::RegisteredWired<AmsBackendAd5xIfs> backend_reg;
    auto& backend = *backend_reg;
    Ad5xIfsTestAccess::set_local_adventurer_json_path(backend,
                                                      (tmp.path / "Adventurer5M.json").string());
    backend.fire_status(make_save_variables(
        json{{"bambufy_custom_types", json::array({"PLA+", "rPLA", "PETG-Pro", "PLA-CF"})}}));

    const auto custom = Ad5xIfsTestAccess::custom_material_types(backend);
    REQUIRE(custom.size() == 4);
    const auto supported = backend.get_supported_materials();
    REQUIRE(supported.has_value());
    for (const char* material : {"PLA", "PETG-CF", "PLA+", "rPLA", "PETG-Pro", "PLA-CF"}) {
        CAPTURE(material);
        // Once each: PLA-CF is in both lists.
        CHECK(std::count(supported->begin(), supported->end(), material) == 1);
    }
    CHECK(backend.normalize_material("pla+") == "PLA+");

    SlotInfo edit;
    edit.color_rgb = 0x000DFF;
    edit.material = "PLA+";
    REQUIRE(helix::test::apply_edit(backend, 0, edit).success());
    CHECK(backend.get_slot_info(0).material == "PLA+");
    CHECK(backend.get_slot_info(0).color_rgb == 0x000DFF);
    edit.material = "rpla";
    REQUIRE(helix::test::apply_edit(backend, 1, edit).success());
    CHECK(backend.get_slot_info(1).material == "rPLA");
}

// A cold clamp, retract, unclamp on the lane's 1-based port, with the length and
// speed filament.json gives its material: no heat, no homing.
TEST_CASE("AD5X IFS eject_lane retracts its port by the material's length and speed",
          "[ams][ad5x_ifs]") {
    const char* file = R"({"default": {"filament_tube_length": 900, "filament_ifs_speed": 1100},
                           "PETG": {"filament_tube_length": 650}})";
    struct Row {
        const char* name;
        const char* filament_json; // nullptr = never fetched
        int slot;
        const char* material;
        const char* port;
        const char* motion; // nullptr = refused
    };
    const Row rows[] = {
        {"no file", nullptr, 0, "PLA", "1", "LEN=1000 SPEED=1200"},
        {"second lane", nullptr, 1, "", "2", "LEN=1000 SPEED=1200"},
        {"listed material", file, 2, "PETG", "3", "LEN=650 SPEED=1100"},
        {"unlisted material", file, 3, "TPU", "4", "LEN=900 SPEED=1100"},
        {"negative slot", nullptr, -1, "", "", nullptr},
        {"past the last port", nullptr, static_cast<int>(AmsBackendAd5xIfs::kDefaultPorts), "", "",
         nullptr},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        TestableAd5xIfsBackend backend;
        Ad5xIfsTestAccess::set_running(backend, true);
        if (row.filament_json) {
            Ad5xIfsTestAccess::parse_filament_json(backend, row.filament_json);
        }
        if (row.material[0] != '\0') {
            Ad5xIfsTestAccess::set_material(backend, row.slot, row.material);
        }
        CHECK(backend.eject_lane(row.slot).success() == (row.motion != nullptr));
        std::vector<std::string> sent;
        if (row.motion) {
            const std::string port = std::string(" PRUTOK=") + row.port;
            sent = {"IFS_F24" + port, "IFS_F11" + port + " " + row.motion, "IFS_F39" + port};
        }
        CHECK(backend.captured_gcodes == sent);
    }
}

TEST_CASE_METHOD(RunningAd5xIfs,
                 "AD5X IFS eject_lane optimistically clears the ejected lane's presence (#1065)",
                 "[ams][ad5x_ifs][1065]") {
    // Field repro: after ejecting a lane the multi-filament menu kept showing it
    // loaded and still offered Eject. eject_lane's only refresh is
    // schedule_zcolor_query, and that confirming GET_ZCOLOR/IFS_STATUS poll starves
    // behind the blocking eject gcode on the constrained AD5X, so presence never
    // updates. The eject physically retracts the filament clear of the port silk
    // sensor, so the lane IS empty — reflect that locally at once, without waiting
    // for the poll (SILENT disabled here to model the starved poll).
    Ad5xIfsTestAccess::set_zcolor_supported(backend, false); // confirming poll won't run

    // Lane 3 (slot 2) present with filament -> AVAILABLE (menu offers Eject).
    Ad5xIfsTestAccess::set_port_presence(backend, 2, true);
    Ad5xIfsTestAccess::set_color(backend, 2, "F72224");
    Ad5xIfsTestAccess::set_material(backend, 2, "PETG");
    REQUIRE(backend.get_slot_info(2).status == SlotStatus::AVAILABLE);

    REQUIRE(backend.eject_lane(2).success());

    // Menu must update immediately: the lane reads empty (offers Load, not Eject)
    // even though the confirming poll never ran.
    CHECK_FALSE(Ad5xIfsTestAccess::port_presence(backend, 2));
    CHECK(backend.get_slot_info(2).status == SlotStatus::EMPTY);
}

TEST_CASE_METHOD(RunningAd5xIfs, "AD5X IFS eject_lane refuses the slot loaded in toolhead",
                 "[ams][ad5x_ifs]") {
    // Slot 1 is the firmware's active slot AND filament is seated at the head:
    // ejecting it cold would fight the loaded filament, so refuse.
    Ad5xIfsTestAccess::set_current_slot(backend, 1, /*filament_loaded=*/true);
    Ad5xIfsTestAccess::set_head_filament(backend, true);

    AmsError err = backend.eject_lane(1);
    REQUIRE_FALSE(err.success());
    REQUIRE(err.result == AmsResult::WRONG_STATE);
    REQUIRE(backend.captured_gcodes.empty());

    // A DIFFERENT idle lane is still ejectable while slot 1 is loaded.
    REQUIRE(backend.eject_lane(2).success());
    REQUIRE(backend.has_gcode("IFS_F24 PRUTOK=3"));
    REQUIRE(backend.has_gcode("IFS_F11 PRUTOK=3 LEN=1000 SPEED=1200"));
    REQUIRE(backend.has_gcode("IFS_F39 PRUTOK=3"));
}

// unload_filament dispatch: a bare IFS_REMOVE_PRUTOK is a ZMOD no-op, so the
// printer would home and nothing would happen.
//
// Verified against an on-device cfg (bundle 7AC4SDEX) and ZMOD v1.7.1
// (../zmod, AD5X-zmod-1.7.1.tgz, mod/.shell/zmod_ifs.py):
//   * bare IFS_REMOVE_PRUTOK defaults PRUTOK=0 and returns at cmd_IFS_REMOVE_PRUTOK:1104
//     — a NO-OP. We homed (ensure_homed_then) and then did nothing.
//   * REMOVE_PRUTOK_IFS PRUTOK=N unloads the *current* channel regardless of N — it
//     never unloads "port N independently."
//   * IFS_REMOVE_CURRENT_PRUTOK (cmd_..._CURRENT_PRUTOK:1144) early-returns when the
//     extruder sensor reads EMPTY (zmod_ifs.py:1149) — so when nothing is seated at
// the nozzle it is *also* a no-op after homing.
//   * _IFS_REMOVE_CURRENT_PRUTOK is the firmware's own "Remove from extruder" button:
//     it self-homes, calls IFS_REMOVE_CURRENT_PRUTOK NEED_TRASH=1
//     BYPASS_TEMPERATURE_CHECK=1, resets the hotend, and refreshes color. This is what
//     we dispatch for a loaded toolhead, raw rather than via ensure_homed_then() so we
//     don't put a "Home printer first?" prompt in front of a home the macro's own
//     _G28 already covers. (_G28 is conditional on homed_axes, so ensure_homed_then()
//     would not have caused a DOUBLE home - see the load-path test below and #1248.)
// With a null client, execute_gcode() is overridden, so captured_gcodes holds exactly
// what unload_filament() sends.

TEST_CASE("AD5X IFS native ZMOD asks for the unrecorded lane and declares it before unloading",
          "[ams][ad5x_ifs][1324]") {
    TestableAd5xIfsBackend backend;

    SECTION("several lanes holding filament are picked from") {
        seat_unrecorded_zmod(backend, {true, false, true, false});
        const helix::UnloadLaneQuestion question = backend.unload_lane_question();
        CHECK(question.lanes == std::vector<int>{0, 2});
        CHECK_FALSE(question.confirm_clear_toolhead);
        // A slotless unload would run the macro with no lane: refused instead.
        CHECK_FALSE(backend.unload_filament(-1).success());
        CHECK(backend.captured_gcodes.empty());
    }
    SECTION("one lane holding filament is asked about too") {
        seat_unrecorded_zmod(backend, {false, true, false, false});
        CHECK(backend.unload_lane_question().lanes == std::vector<int>{1});
    }
    SECTION("the chosen lane is declared, then unloaded, when the file records 0") {
        seat_unrecorded_zmod(backend, {true, false, true, false});
        REQUIRE(backend.unload_filament(2).success());
        CHECK(backend.captured_gcodes ==
              std::vector<std::string>{"SET_EXTRUDER_SLOT SLOT=3\n_IFS_REMOVE_CURRENT_PRUTOK"});
    }
    SECTION("a channel already on record is left to the macro") {
        seat_unrecorded_zmod(backend, {true, false, true, false}, /*file_channel=*/3);
        CHECK_FALSE(backend.unload_lane_question().asks());
        REQUIRE(backend.unload_filament(-1).success());
        CHECK(backend.captured_gcodes == std::vector<std::string>{"_IFS_REMOVE_CURRENT_PRUTOK"});
    }
    SECTION("the extruder clear runs ZMOD's no-IFS unload at the clear temperature") {
        seat_unrecorded_zmod(backend, {true, false, true, false});
        REQUIRE(backend.unload_filament(helix::kClearToolheadSlot).success());
        CHECK(backend.captured_gcodes ==
              std::vector<std::string>{"_REMOVE_PRUTOK_IFS PRUTOK=0 TEMP=220"});
    }
    SECTION("no lane holding filament asks to confirm the clear first") {
        seat_unrecorded_zmod(backend, {false, false, false, false});
        CHECK(backend.unload_lane_question().confirm_clear_toolhead);
        CHECK_FALSE(backend.unload_filament(-1).success());
        CHECK(backend.captured_gcodes.empty());
    }
    SECTION("the clear is refused when the toolhead switch reads empty") {
        seat_unrecorded_zmod(backend, {false, false, false, false});
        Ad5xIfsTestAccess::set_head_switch(backend, true, false);
        Ad5xIfsTestAccess::set_head_filament(backend, false);
        CHECK_FALSE(backend.unload_filament(helix::kClearToolheadSlot).success());
        CHECK(backend.captured_gcodes.empty());
    }
}

TEST_CASE("AD5X IFS native ZMOD declares a lane only once the file says the record is 0",
          "[ams][ad5x_ifs][1324]") {
    TestableAd5xIfsBackend backend;

    SECTION("restarted, before Adventurer5M.json is read: ask, never the remembered lane") {
        seat_unrecorded_zmod(backend, {true, true, false, false}, /*file_channel=*/std::nullopt);
        Ad5xIfsTestAccess::set_persisted_seated_slot(backend, 1);
        CHECK(backend.unload_lane_question().lanes == std::vector<int>{0, 1});
        CHECK_FALSE(backend.unload_filament(-1).success());
        // Even an answered lane waits for the file: declaring could overwrite
        // a lane the firmware records.
        const helix::AmsError err = backend.unload_filament(1);
        CHECK_FALSE(err.success());
        CHECK(err.result == helix::AmsResult::WRONG_STATE);
        CHECK_FALSE(backend.has_gcode_containing("SET_EXTRUDER_SLOT"));
        CHECK_FALSE(backend.has_gcode_containing("_IFS_REMOVE_CURRENT_PRUTOK"));
    }
    SECTION("once the file says 0, the remembered lane is declared and unloaded") {
        seat_unrecorded_zmod(backend, {true, true, false, false}, /*file_channel=*/0);
        Ad5xIfsTestAccess::set_persisted_seated_slot(backend, 1);
        CHECK_FALSE(backend.unload_lane_question().asks());
        REQUIRE(backend.unload_filament(-1).success());
        CHECK(backend.captured_gcodes ==
              std::vector<std::string>{"SET_EXTRUDER_SLOT SLOT=2\n_IFS_REMOVE_CURRENT_PRUTOK"});
    }
    SECTION("after an eject the file still records the ejected lane") {
        // Lane 3 recorded, then ejected: Helix zeroes its own copy, the file
        // keeps 3, and a strand from another lane is at the head.
        seat_unrecorded_zmod(backend, {true, false, true, false}, /*file_channel=*/3);
        Ad5xIfsTestAccess::clear_seated_if_ejected(backend, 2);
        REQUIRE(Ad5xIfsTestAccess::ffm_channel(backend) == 0);
        CHECK(backend.unload_lane_question().lanes == std::vector<int>{0, 2});
        // The local zero is not the file's 0: lane 1 cannot be declared over 3.
        CHECK_FALSE(backend.unload_filament(0).success());
        CHECK(backend.captured_gcodes.empty());
        // The lane the file records is unloaded as recorded.
        REQUIRE(backend.unload_filament(2).success());
        CHECK(backend.captured_gcodes == std::vector<std::string>{"_IFS_REMOVE_CURRENT_PRUTOK"});
    }
}

TEST_CASE("AD5X IFS native ZMOD reads the lane record from Adventurer5M.json",
          "[ams][ad5x_ifs][1324]") {
    TestableAd5xIfsBackend backend;
    seat_unrecorded_zmod(backend, {true, false, true, false}, /*file_channel=*/std::nullopt);
    REQUIRE_FALSE(backend.unload_filament(2).success());
    backend.captured_gcodes.clear();

    SECTION("a file recording 0 lets the chosen lane be declared") {
        Ad5xIfsTestAccess::parse_adventurer_json(backend, R"({"FFMInfo": {"channel": 0}})");
        REQUIRE(backend.unload_filament(2).success());
        CHECK(backend.captured_gcodes ==
              std::vector<std::string>{"SET_EXTRUDER_SLOT SLOT=3\n_IFS_REMOVE_CURRENT_PRUTOK"});
    }
    SECTION("a file with no integer channel is read, with no record to name a lane by") {
        Ad5xIfsTestAccess::parse_adventurer_json(backend, R"({"FFMInfo": {"channel": "none"}})");
        const helix::UnloadLaneQuestion question = backend.unload_lane_question();
        CHECK(question.lanes.empty());
        CHECK(question.confirm_clear_toolhead);
        CHECK_FALSE(question.reason.empty());
        const helix::AmsError err = backend.unload_filament(2);
        CHECK_FALSE(err.success());
        CHECK(err.user_msg == question.reason);
        CHECK(backend.captured_gcodes.empty());
        REQUIRE(backend.unload_filament(helix::kClearToolheadSlot).success());
        CHECK(backend.captured_gcodes ==
              std::vector<std::string>{"_REMOVE_PRUTOK_IFS PRUTOK=0 TEMP=220"});
    }
    SECTION("a file with no FFMInfo section is read, with no record") {
        Ad5xIfsTestAccess::parse_adventurer_json(backend, R"({"other": 1})");
        CHECK(backend.unload_lane_question().confirm_clear_toolhead);
        CHECK_FALSE(backend.unload_filament(0).success());
        CHECK(backend.captured_gcodes.empty());
    }
}

// INSERT_PRUTOK_IFS homes only if needed, so one G28 of ours is the only home.
// Whether A_CHANGE_FILAMENT (FlashForge's config) self-homes is unverified, so a
// tool change homes first too (#1248).
TEST_CASE("AD5X IFS homes once before a load or tool change on an unhomed printer",
          "[ams][ad5x_ifs][homing][numbering][1248]") {
    struct Row {
        const char* name;
        bool change_tool;
        bool homed;
        int arg;
        std::vector<std::string> sent; // empty = refused
    };
    const Row rows[] = {
        {"load, unhomed", false, false, 2, {"G28", "INSERT_PRUTOK_IFS PRUTOK=3"}},
        {"load, homed", false, true, 2, {"INSERT_PRUTOK_IFS PRUTOK=3"}},
        {"tool change, unhomed", true, false, 1, {"G28", "A_CHANGE_FILAMENT CHANNEL=2"}},
        {"tool out of range", true, true, TestableAd5xIfsBackend::kToolMapSize, {}},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        TestableAd5xIfsBackend backend;
        Ad5xIfsTestAccess::set_running(backend, true);
        Ad5xIfsTestAccess::set_zcolor_supported(backend, false);
        REQUIRE(backend.set_tool_mapping(1, 1).success());
        backend.captured_gcodes.clear();
        backend.homed = row.homed;

        const AmsError err =
            row.change_tool ? backend.change_tool(row.arg) : backend.load_filament(row.arg);
        CHECK(err.success() == !row.sent.empty());
        CHECK(backend.captured_gcodes == row.sent);
        if (row.sent.empty()) {
            // A tool index is out of range, so the refusal names a tool.
            CHECK(err.result == AmsResult::INVALID_TOOL);
            CHECK(err.technical_msg.find(helix::ui::tool_label(row.arg)) != std::string::npos);
            CHECK(err.user_msg.find("slot") == std::string::npos);
            CHECK(err.suggestion.find("slot") == std::string::npos);
        } else if (!row.change_tool) {
            // The completion survives the homing detour.
            CHECK(backend.captured_completion != nullptr);
            CHECK(Ad5xIfsTestAccess::phase_active(backend));
        }
    }
}

TEST_CASE_METHOD(RunningAd5xIfs,
                 "AD5X IFS commanded unload clears head-loaded even with the lane still present "
                 "(park-in-lane, #1065)",
                 "[ams][ad5x][ifs][1065]") {
    // A normal toolhead unload retracts filament out of the hotend but parks it
    // in the lane, so the IFS silk sensor stays PRESENT. A COMMANDED unload is
    // unambiguous, so head-loaded must clear on completion regardless of lane
    // presence — otherwise the slot stays stuck LOADED (Unload offered on an
    // empty head, Load disabled). This is DISTINCT from a passive Extruder:None
    // (#995), which DOES require presence corroboration so it can't strand
    // still-seated filament — the presence guard in
    // derive_head_loaded_from_summary_locked() would leave this stuck without the
    // dedicated commanded-unload clear at finalize.
    Ad5xIfsTestAccess::set_zcolor_supported(backend, false); // no async debounce task
    Ad5xIfsTestAccess::set_current_slot(backend, 0, /*filament_loaded=*/true);
    Ad5xIfsTestAccess::set_head_filament(backend, true);
    Ad5xIfsTestAccess::set_port_presence(backend, 0, true); // lane 1 filament present

    REQUIRE(backend.unload_filament(0).success());
    REQUIRE(Ad5xIfsTestAccess::phase_active(backend));

    // Macro completes while the lane silk sensor still reads present.
    Ad5xIfsTestAccess::finalize_op_after_macro(backend, /*is_unload=*/true);

    CHECK(backend.get_system_info().action == AmsAction::IDLE);
    CHECK_FALSE(Ad5xIfsTestAccess::head_filament(backend)); // head cleared on unload
    CHECK(Ad5xIfsTestAccess::port_presence(backend, 0));    // lane still present
    CHECK(backend.get_slot_info(0).status != SlotStatus::LOADED);
}

// The load and unload macros end with no sensor event, and the confirming query
// can fail on native ZMOD, so the macro's own ack ends the op.
TEST_CASE("AD5X IFS load and unload finalize in the queue pass after the macro ack",
          "[ams][ad5x_ifs][threading][1761]") {
    using helix::ui::UpdateQueueTestAccess;
    const bool unload = GENERATE(false, true);
    CAPTURE(unload);
    LiveAckAd5xIfsBackend backend;
    auto idle = [&] { return backend.get_system_info().action == AmsAction::IDLE; };
    if (unload) {
        Ad5xIfsTestAccess::set_current_slot(backend, 0, /*filament_loaded=*/true);
        Ad5xIfsTestAccess::set_head_filament(backend, true);
        REQUIRE(backend.unload_filament(0).success());
    } else {
        REQUIRE(backend.load_filament(2).success());
    }
    REQUIRE_FALSE(idle());
    // The other direction's ack ends nothing.
    Ad5xIfsTestAccess::finalize_op_after_macro(backend, !unload);
    CHECK(Ad5xIfsTestAccess::phase_active(backend));
    CHECK(UpdateQueueTestAccess::passes_until(idle) == 1);
    CHECK_FALSE(Ad5xIfsTestAccess::phase_active(backend));
}

// An RPC timeout says nothing: the macro may still be running.
TEST_CASE("AD5X IFS a failed macro puts its own op in ERROR with the firmware's message",
          "[ams][ad5x_ifs][macro_failure]") {
    struct Row {
        const char* name;
        bool unload;
        MoonrakerErrorType type;
        bool other_direction; // the failure is for the op not in flight
        bool fails;
    };
    const Row rows[] = {
        {"load", false, MoonrakerErrorType::JSON_RPC_ERROR, false, true},
        {"unload", true, MoonrakerErrorType::JSON_RPC_ERROR, false, true},
        {"an RPC timeout", false, MoonrakerErrorType::TIMEOUT, false, false},
        {"an unload's failure during a load", false, MoonrakerErrorType::JSON_RPC_ERROR, true,
         false},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        TestableAd5xIfsBackend backend;
        Ad5xIfsTestAccess::set_running(backend, true);
        Ad5xIfsTestAccess::set_zcolor_supported(backend, false);
        if (row.unload) {
            Ad5xIfsTestAccess::set_current_slot(backend, 0, /*filament_loaded=*/true);
            Ad5xIfsTestAccess::set_head_filament(backend, true);
            REQUIRE(backend.unload_filament(0).success());
        } else {
            REQUIRE(backend.load_filament(1).success());
        }
        REQUIRE(Ad5xIfsTestAccess::phase_active(backend));
        const AmsAction in_flight = backend.get_system_info().action;
        const auto error = macro_error(row.type, "Cutter jammed");
        if (row.other_direction) {
            Ad5xIfsTestAccess::fail_op_after_macro(backend, !row.unload, error);
        } else {
            REQUIRE(backend.captured_error != nullptr);
            backend.captured_error(error);
            drain_queue();
        }
        CHECK(Ad5xIfsTestAccess::phase_active(backend) == !row.fails);
        CHECK(backend.get_system_info().action == (row.fails ? AmsAction::ERROR : in_flight));
        if (row.fails) {
            CHECK(backend.get_system_info().operation_detail == "Cutter jammed");
        }
    }
}

TEST_CASE_METHOD(RunningAd5xIfs, "AD5X IFS fault reads with the wording for ZMOD's message",
                 "[ams][ad5x_ifs][macro_failure][flashforge]") {
    // Discovery says ZMOD, as its zmod_* objects do on a real AD5X.
    helix::PrinterDiscovery hw;
    hw.parse_objects(nlohmann::json::array({"zmod_ifs", "zmod_color", "extruder"}));
    get_printer_state().set_hardware(hw);
    // Each set_hardware() republishes the sensor managers through the update
    // queue, so the restore drains it while their subjects are still alive.
    struct Restore {
        ~Restore() {
            get_printer_state().set_hardware(helix::PrinterDiscovery{});
            drain_queue();
        }
    } restore;

    Ad5xIfsTestAccess::set_zcolor_supported(backend, false);
    Ad5xIfsTestAccess::set_current_slot(backend, 0, /*filament_loaded=*/true);
    Ad5xIfsTestAccess::set_head_filament(backend, true);
    REQUIRE(backend.unload_filament(0).success());
    REQUIRE(backend.captured_error != nullptr);
    backend.captured_error(macro_error(MoonrakerErrorType::JSON_RPC_ERROR,
                                       "Failed to extract filament from extruder"));
    drain_queue();
    REQUIRE(backend.get_system_info().action == AmsAction::ERROR);

    const auto ev = backend.current_error();
    REQUIRE(ev.has_value());
    CHECK(ev->title != std::string("Filament System Error"));
    CHECK(ev->detail != "Failed to extract filament from extruder");
    CHECK_FALSE(ev->recovery_actions.empty());
}
