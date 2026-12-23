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
using helix::AmsBackend;
using helix::AmsBackendAd5xIfs;
using helix::AmsError;
using helix::AmsResult;
using helix::AmsSystemInfo;
using helix::SlotInfo;
using helix::StepOperationType;

using helix::test::Ad5xIfsTmpJsonFile;
using helix::test::json;
using helix::test::kZmodMaterials;
using helix::test::kZmodPalette;
using helix::test::make_extruder;
using helix::test::make_locked_override;
using helix::test::make_routing_backend;
using helix::test::material_button;
using helix::test::palette_button;
using helix::test::QuietRunningAd5xIfs;
using helix::test::RegisteredAd5xIfs;
using helix::test::RunningAd5xIfs;
using helix::test::slot_row;
using helix::test::TestableAd5xIfsBackend;
using helix::test::WiredAd5xIfs;
using json = nlohmann::json;

// The longer swap budget applies only when the load has another lane to unload
// first; anywhere else it would mask a stuck load.
TEST_CASE("AD5X IFS load_filament sets swap_expected only when another lane is seated",
          "[ams][ad5x_ifs][phase][1065]") {
    struct Row {
        const char* name;
        int seated; // IFS_STATUS Chan, 0 = none
        bool swap;
    };
    for (const Row& row :
         {Row{"nothing seated", 0, false}, {"same lane", 2, false}, {"another lane", 4, true}}) {
        INFO(row.name);
        TestableAd5xIfsBackend backend;
        Ad5xIfsTestAccess::set_running(backend, true);
        Ad5xIfsTestAccess::set_zcolor_supported(backend, false);
        Ad5xIfsTestAccess::set_has_ifs_vars(backend, true);
        if (row.seated) {
            AmsBackendAd5xIfs::ZColorSilentResult r;
            r.saw_valid_response = true;
            r.ifs_active = true;
            r.ifs_chan = row.seated;
            Ad5xIfsTestAccess::apply_zcolor_result(backend, r);
        }
        REQUIRE(Ad5xIfsTestAccess::seated_chan(backend) == row.seated);
        REQUIRE(backend.load_filament(1).success());
        CHECK(Ad5xIfsTestAccess::swap_expected(backend) == row.swap);
        CHECK(Ad5xIfsTestAccess::phase_active(backend));
    }
}

// Unload is either the firmware's heated toolhead macro (cut and retract) or a
// cold lane retract. A cold retract against seated, un-cut filament grinds it
// (#981), and the toolhead macro unloads whatever lane FFMInfo.channel names, so
// it must never run for a lane that is not seated.
//
// The toolhead SWITCH decides whether the head is empty. head_filament_ also
// takes ifs_motion_sensor readings, and that sensor reads empty on a loaded but
// idle lane; only firmware with no switch falls back on it.
TEST_CASE("AD5X IFS unload takes the hot cut or the cold eject the evidence names",
          "[ams][ad5x_ifs][unload]") {
    const char* cut = "_IFS_REMOVE_CURRENT_PRUTOK";
    struct Row {
        const char* name;
        int current; // -1 = firmware names no active slot
        int seated;  // IFS_STATUS Chan, 1-based; 0 = none
        bool head;   // head_filament_
        bool loaded;
        int sw;                  // toolhead switch: -1 never seen, 0 empty, 1 present
        int tap;                 // -1 = unload whatever is active
        int eject_port;          // 0 = hot cut
        const char* cut_command; // hot cut only
    };
    const Row rows[] = {
        // With no active slot the lane is declared first, or the macro finds none
        // (#1324).
        {"empty toolhead", 2, 0, false, false, -1, 2, 3, ""},
        {"empty toolhead, unload active", 1, 0, false, false, -1, -1, 2, ""},
        {"pointer dropped, head loaded (#995)", -1, 0, true, false, -1, 2, 0,
         "SET_EXTRUDER_SLOT SLOT=3\n_IFS_REMOVE_CURRENT_PRUTOK"},
        {"tap the active lane", 2, 0, true, true, -1, 2, 0, cut},
        {"tap another lane (HKHZFYB2)", 2, 0, true, true, -1, 0, 1, ""},
        {"tap the seated lane past a stale pointer", 0, 4, true, true, -1, 3, 0, cut},
        {"pointer lost, tap the seated lane (5HR3HHS6)", -1, 2, true, true, -1, 1, 0,
         "SET_EXTRUDER_SLOT SLOT=2\n_IFS_REMOVE_CURRENT_PRUTOK"},
        {"pointer lost, tap another lane (5HR3HHS6)", -1, 2, true, true, -1, 3, 4, ""},
        {"unload active", 2, 0, true, true, -1, -1, 0, cut},
        {"switch present, motion empty", 2, 0, false, false, 1, 2, 0, cut},
        {"switch empty, motion present (7AC4SDEX)", 2, 0, true, true, 0, 2, 3, ""},
        {"switch present, tap another lane", 2, 0, true, true, 1, 0, 1, ""},
        {"switch present, pointer lost, not seated", -1, 2, true, true, 1, 3, 4, ""},
        {"switch present, origin unknown", -1, 0, false, false, 1, 2, 0,
         "SET_EXTRUDER_SLOT SLOT=3\n_IFS_REMOVE_CURRENT_PRUTOK"},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        auto backend = make_routing_backend(row.current, row.seated, row.head);
        Ad5xIfsTestAccess::set_current_slot(*backend, row.current, row.loaded);
        if (row.sw >= 0) {
            Ad5xIfsTestAccess::set_head_switch(*backend, /*seen=*/true, row.sw == 1);
        }
        if (row.tap >= 0) {
            // What the menu labels is what runs, whatever the loaded hint says.
            for (const bool hint : {false, true}) {
                CHECK(backend->slot_unloads_to_toolhead(row.tap, hint) == (row.eject_port == 0));
            }
        }
        REQUIRE(backend->unload_filament(row.tap).success());
        std::vector<std::string> sent{row.cut_command};
        if (row.eject_port) {
            const std::string port = " PRUTOK=" + std::to_string(row.eject_port);
            sent = {"IFS_F24" + port, "IFS_F11" + port + " LEN=1000 SPEED=1200", "IFS_F39" + port};
        }
        CHECK(backend->captured_gcodes == sent);
    }
}

// INSERT_PRUTOK_IFS unloads the seated lane and heats by itself, so a load is
// dispatched directly, with no unload or preheat of ours in front.
TEST_CASE("AD5X IFS leaves unload-before-load and preheat to the load macro",
          "[ams][ad5x_ifs][load]") {
    TestableAd5xIfsBackend backend;
    CHECK(backend.supports_auto_heat_on_load());
    for (const int seated : {0, -1}) {
        CAPTURE(seated);
        AmsSystemInfo info;
        info.filament_loaded = seated >= 0;
        info.current_slot = seated;
        CHECK_FALSE(backend.needs_unload_before_load(info, /*target_slot=*/1));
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

TEST_CASE_METHOD(QuietRunningAd5xIfs,
                 "AD5X IFS RUN_ZCOLOR (display-only) leaves a locked override intact (#981)",
                 "[ams][ad5x_ifs]") {
    // RUN_ZCOLOR only renders the material menu; it is NOT an edit, so a
    // user-locked override must survive it — only CHANGE_ZCOLOR is a real change.

    Ad5xIfsTestAccess::seed_override(backend, 0, make_locked_override(0xFFFFFF, "PETG"));

    REQUIRE_FALSE(Ad5xIfsTestAccess::on_gcode_response_line(
        backend, "RUN_ZCOLOR SLOT=1 HEX=46328E TYPE=PETG"));

    REQUIRE(Ad5xIfsTestAccess::get_override(backend, 0).has_value());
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

// External CHANGE_ZCOLOR must NOT wipe the user's BRAND override (#981).
//
// The #981 clear-on-external-edit path (clear_override_locked) erases the
// ENTIRE per-slot override — color, material AND brand/spool_name/spoolman_id.
// That is correct for the firmware-carried fields (color/type): an external
// CHANGE_ZCOLOR is a deliberate edit and firmware truth should win. But brand
// is metadata the firmware CANNOT carry, and the AD5X native LCD emits a bare
// `CHANGE_ZCOLOR SLOT=N TYPE=<material>` (no brand) on every load/insert. So a
// routine physical load silently resets the user's saved vendor to empty.
//
// The #1071 insert/eject presence paths already retain the override across a
// physical spool event; this external-clear path must retain brand the same
// way. Uses the persist-capable setup (real MoonrakerAPIMock + injected
// FilamentSlotOverrideStore, as in the "stores override" test) so the
// user edit runs through the PRODUCTION apply_user_edit() path — which
// stages a user-locked override the #981 external-clear then fires on — instead
// of seeding the override directly. Then feeds the bare firmware CHANGE_ZCOLOR
// and asserts the brand survives.
//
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

TEST_CASE_METHOD(QuietRunningAd5xIfs, "AD5X IFS echoed menu buttons are offers, not edits",
                 "[ams][ad5x_ifs][1065][regression]") {
    Ad5xIfsTestAccess::set_port_presence(backend, 0, true);
    Ad5xIfsTestAccess::set_color(backend, 0, "898989");
    Ad5xIfsTestAccess::set_material(backend, 0, "PETG");
    const size_t syncs_before = Ad5xIfsTestAccess::external_sync_count(backend);
    REQUIRE(Ad5xIfsTestAccess::menu_render_burst_count(backend) == 0);
    REQUIRE(Ad5xIfsTestAccess::external_change_burst_count(backend) == 0);

    auto offer = [this](const std::string& line) {
        CAPTURE(line);
        REQUIRE_FALSE(Ad5xIfsTestAccess::on_gcode_response_line(backend, line));
        REQUIRE(backend.get_slot_info(0).color_rgb == 0x898989);
        REQUIRE(backend.get_slot_info(0).material == "PETG");
    };
    for (const auto& hex : kZmodPalette) {
        offer(palette_button(1, "PETG", hex));
    }
    for (const auto& type : kZmodMaterials) {
        offer(material_button(1, type, "898989"));
    }
    // Menu renders have their own count: the log line must not report them as
    // color changes somebody made.
    CHECK(Ad5xIfsTestAccess::menu_render_burst_count(backend) ==
          static_cast<int>(std::size(kZmodPalette) + std::size(kZmodMaterials)));
    // These disagree with the slot, so an applied one would show.
    for (const char* button :
         {"// action:prompt_button Change color|CHANGE_ZCOLOR SLOT=1 TYPE=SILK|primary|F330F9",
          "// action:prompt_button Change type|CHANGE_ZCOLOR SLOT=1 HEX=F330F9|primary",
          "// action:prompt_button Load|IN_ZCOLOR SLOT=1 NAPR=0|primary",
          "// action:prompt_button Unload|IN_ZCOLOR SLOT=1 NAPR=1|primary",
          "// action:prompt_footer_button Reset colors|RESET_ZCOLOR"}) {
        offer(button);
    }

    CHECK(Ad5xIfsTestAccess::external_change_burst_count(backend) == 0);
    CHECK(Ad5xIfsTestAccess::last_firmware_color(backend, 0).value_or(0) == 0x898989);
    CHECK(Ad5xIfsTestAccess::last_firmware_material(backend, 0).value_or("") == "PETG");
    CHECK(Ad5xIfsTestAccess::external_sync_count(backend) == syncs_before);
    CHECK_FALSE(Ad5xIfsTestAccess::get_override(backend, 0).has_value());

    // A bare CHANGE_ZCOLOR is an edit, not a render.
    const auto renders = Ad5xIfsTestAccess::menu_render_burst_count(backend);
    Ad5xIfsTestAccess::on_gcode_response_line(backend,
                                              "// CHANGE_ZCOLOR SLOT=1 TYPE=PETG HEX=BCBCBC");
    CHECK(Ad5xIfsTestAccess::external_change_burst_count(backend) == 1);
    CHECK(Ad5xIfsTestAccess::menu_render_burst_count(backend) == renders);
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

TEST_CASE("AD5X IFS COLOR-menu row with Z-Mod's ? type leaves the lane unlabelled",
          "[ams][ad5x_ifs][2086]") {
    TestableAd5xIfsBackend backend;
    Ad5xIfsTestAccess::set_running(backend, true);
    Ad5xIfsTestAccess::set_zcolor_supported(backend, false);
    Ad5xIfsTestAccess::set_port_presence(backend, 3, true);
    REQUIRE_FALSE(backend.get_slot_info(3).has_filament_info());

    // The root menu's row for a lane just inserted, verbatim from bundle KHACGM8W.
    Ad5xIfsTestAccess::on_gcode_response_line(
        backend, "// action:prompt_button 4: ?|RUN_ZCOLOR SLOT=4 HEX= TYPE=?|primary|");
    // A CHANGE_ZCOLOR carrying the placeholder is no edit either.
    Ad5xIfsTestAccess::on_gcode_response_line(backend, "CHANGE_ZCOLOR SLOT=4 TYPE=?");

    const SlotInfo info = backend.get_slot_info(3);
    CHECK(info.material.empty());
    // has_filament_info() is what the "Same spool?" offer keys on.
    CHECK_FALSE(info.has_filament_info());
    CHECK(Ad5xIfsTestAccess::last_firmware_material(backend, 3).value_or("") != "?");
    CHECK_FALSE(Ad5xIfsTestAccess::get_override(backend, 3).has_value());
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
    CHECK(Ad5xIfsTestAccess::phase_active(backend));
    CHECK(state_changed_events >= 1);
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

// Error-center bridge: IFS surfaces ERROR on timeout, current_error(), recover

// An operation that times out lands on ERROR, never IDLE, and surfaces a sticky
// CRITICAL IFS event whose first recovery is IFS_UNLOCK; recover() clears both.
TEST_CASE_METHOD(WiredAd5xIfs,
                 "AD5X IFS error-center: a timed-out op raises a recoverable CRITICAL event",
                 "[ams][ad5x_ifs][error-center]") {
    REQUIRE(backend.get_current_action() == AmsAction::IDLE);
    REQUIRE_FALSE(backend.current_error().has_value());

    Ad5xIfsTestAccess::set_head_filament(backend, true);
    Ad5xIfsTestAccess::begin_phase(backend, /*is_unload=*/true);
    backend.fire_status(make_extruder(230.0, 230.0));
    REQUIRE(backend.get_current_action() == AmsAction::CUTTING);

    Ad5xIfsTestAccess::check_action_timeout(backend, std::chrono::seconds(120));
    REQUIRE(backend.get_current_action() == AmsAction::ERROR);

    auto ev = backend.current_error();
    REQUIRE(ev.has_value());
    CHECK(ev->severity == helix::ErrorSeverity::CRITICAL);
    CHECK(ev->source == helix::ErrorSource::IFS);
    CHECK(ev->sticky);
    REQUIRE_FALSE(ev->recovery_actions.empty());
    CHECK(ev->recovery_actions[0].gcode == "IFS_UNLOCK");

    backend.recover();
    CHECK(backend.get_system_info().action != AmsAction::ERROR);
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

// FIX 3: live RS-485 authority blocks stale JSON color/type for present slots

// Adventurer5M.json is a cache: it supplies color and type only while no live
// source (IFS_STATUS Ports, SILENT) has spoken.
TEST_CASE_METHOD(RegisteredAd5xIfs, "AD5X IFS live readings outrank the file's color and type",
                 "[ams][ad5x_ifs]") {
    const bool live = GENERATE(true, false);
    CAPTURE(live);
    if (live) {
        AmsBackendAd5xIfs::ZColorSilentResult r;
        r.saw_valid_response = true;
        r.ifs_active = true;
        r.ifs_chan = 1;
        r.ifs_ports = std::vector<bool>{true, false, false, false};
        r.slots[0] = AmsBackendAd5xIfs::ZColorSlot{"PLA", "00FF00"};
        Ad5xIfsTestAccess::apply_zcolor_result(backend, r);
        Ad5xIfsTestAccess::set_color(backend, 0, "00FF00");
        Ad5xIfsTestAccess::set_material(backend, 0, "PLA");
        REQUIRE(Ad5xIfsTestAccess::port_presence(backend, 0));
    } else {
        Ad5xIfsTestAccess::set_zcolor_supported(backend, false);
    }

    Ad5xIfsTestAccess::parse_adventurer_json(
        backend, R"({"FFMInfo":{"ffmColor1":"#FFA500","ffmType1":"ABS"}})");

    CHECK(backend.get_slot_info(0).color_rgb == (live ? 0x00FF00u : 0xFFA500u));
    CHECK(backend.get_slot_info(0).material == (live ? "PLA" : "ABS"));
}
