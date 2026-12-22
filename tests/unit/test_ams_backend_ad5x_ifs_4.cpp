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
using helix::AmsBackendAd5xIfs;
using helix::SlotInfo;
using helix::SlotStatus;

using helix::test::Ad5xIfsTmpCacheDir;
using helix::test::GcodeCapturingBackend;
using helix::test::json;
using helix::test::make_save_variables;
using helix::test::RegisteredAd5xIfs;
using helix::test::seed_standard_colors;
using json = nlohmann::json;

// A record supplies what firmware cannot carry (the brand) on every parse; where
// firmware states a field too, the current frame wins.
TEST_CASE_METHOD(RegisteredAd5xIfs, "AD5X IFS layers each lane's own record over every parse",
                 "[ams][ad5x_ifs][filament_slot_override]") {
    helix::ams::FilamentSlotOverride brand_only;
    brand_only.brand = "Polymaker";
    Ad5xIfsTestAccess::seed_override(backend, 0, brand_only);
    helix::ams::FilamentSlotOverride with_color;
    with_color.brand = "eSUN";
    with_color.material = "PETG";
    with_color.color_rgb = 0x123456;
    with_color.color_set = true;
    Ad5xIfsTestAccess::seed_override(backend, 2, with_color);

    for (const char* material : {"PLA", "ABS"}) {
        CAPTURE(material);
        const std::string type = material;
        Ad5xIfsTestAccess::parse_adventurer_json(backend, json{{"FFMInfo",
                                                                {{"ffmColor1", "#FF0000"},
                                                                 {"ffmColor2", "#00FF00"},
                                                                 {"ffmColor3", "#0000FF"},
                                                                 {"ffmType1", type},
                                                                 {"ffmType2", type},
                                                                 {"ffmType3", type}}}}
                                                              .dump());
        const std::array<const char*, 3> brands{"Polymaker", "", "eSUN"};
        const std::array<uint32_t, 3> colors{0xFF0000, 0x00FF00, 0x0000FF};
        for (int i = 0; i < 3; ++i) {
            const auto info = backend.get_slot_info(i);
            CHECK(info.brand == brands[static_cast<size_t>(i)]);
            CHECK(info.color_rgb == colors[static_cast<size_t>(i)]);
            CHECK(info.material == material);
        }
    }
    // An unset field of the record replaces nothing.
    const auto partial = backend.get_slot_info(0);
    CHECK(partial.spool_name.empty());
    CHECK(partial.spoolman_id == 0);
    CHECK(partial.remaining_weight_g == -1.0f);
    CHECK(partial.total_weight_g == -1.0f);

    // A lane with no record takes a whole edit.
    SlotInfo edit;
    edit.color_rgb = 0xAABBCC;
    edit.material = "PETG";
    edit.brand = "UserBrand";
    edit.spool_name = "UserSpool";
    edit.spoolman_id = 99;
    helix::test::apply_edit(backend, 3, edit);
    const auto info = backend.get_slot_info(3);
    CHECK(info.color_rgb == 0xAABBCCu);
    CHECK(info.material == "PETG");
    CHECK(info.brand == "UserBrand");
    CHECK(info.spool_name == "UserSpool");
    CHECK(info.spoolman_id == 99);
}

TEST_CASE("AD5X IFS an edit's translucency outlasts its colour's echo; a later colour clears it",
          "[ams][ad5x_ifs][filament_slot_override][translucent]") {
    Ad5xIfsTmpCacheDir tmp("translucent_echo");
    MockPrinter mock_printer;
    auto& api = mock_printer.api;
    helix::test::RegisteredBackend<AmsBackendAd5xIfs> backend_reg(&api, nullptr);
    AmsBackendAd5xIfs& backend = *backend_reg;
    Ad5xIfsTestAccess::inject_override_store(
        backend, std::make_unique<helix::ams::FilamentSlotOverrideStore>(&api, "ifs"));
    Ad5xIfsTestAccess::parse_adventurer_json(backend, R"({
        "FFMInfo": {"ffmColor1": "#FF5500", "ffmType1": "PLA"}
    })");

    SlotInfo edit = backend.get_slot_info(0);
    edit.material = "PETG";
    edit.color_rgb = 0xE8E8FF;
    edit.translucent = true;
    helix::test::edit_slot_as_user(backend, 0, edit);
    // The firmware's echo of the new colour states no alpha.
    Ad5xIfsTestAccess::parse_adventurer_json(backend, R"({
        "FFMInfo": {"ffmColor1": "#E8E8FF", "ffmType1": "PETG"}
    })");
    auto record = Ad5xIfsTestAccess::get_override(backend, 0);
    REQUIRE(record.has_value());
    CHECK(record->color_rgb == 0xE8E8FFu);
    CHECK(record->translucent == std::optional<bool>(true));

    // A colour set on the printer's screen, no edit of ours behind it.
    Ad5xIfsTestAccess::parse_adventurer_json(backend, R"({
        "FFMInfo": {"ffmColor1": "#0055FF", "ffmType1": "PETG"}
    })");
    record = Ad5xIfsTestAccess::get_override(backend, 0);
    REQUIRE(record.has_value());
    CHECK(record->color_rgb == 0x0055FFu);
    CHECK_FALSE(record->translucent.value_or(false));
}

// Color and type are the firmware's: the record takes them from its echo, never
// from the edit.
TEST_CASE("AD5X IFS an edit is staged, saved, kept through its echo and replaced by a re-bind",
          "[ams][ad5x_ifs][filament_slot_override]") {
    Ad5xIfsTmpCacheDir tmp("edit_job");
    MockPrinter mock_printer;
    auto& api = mock_printer.api;
    helix::test::RegisteredBackend<AmsBackendAd5xIfs> backend_reg(&api, nullptr);
    AmsBackendAd5xIfs& backend = *backend_reg;
    Ad5xIfsTestAccess::set_has_ifs_vars(backend, true);
    Ad5xIfsTestAccess::inject_override_store(
        backend, std::make_unique<helix::ams::FilamentSlotOverrideStore>(&api, "ifs"));

    SlotInfo edit;
    edit.brand = "Polymaker";
    edit.spool_name = "PolyLite PLA Orange";
    edit.spoolman_id = 42;
    edit.spoolman_filament_id = 55;
    edit.remaining_weight_g = 850.0f;
    edit.material = "PLA";
    edit.color_rgb = 0xFF5500;
    REQUIRE(helix::test::apply_edit(backend, 0, edit).success());

    auto info = backend.get_slot_info(0);
    CHECK(info.brand == "Polymaker");
    CHECK(info.spool_name == "PolyLite PLA Orange");
    CHECK(info.spoolman_id == 42);
    CHECK(info.spoolman_filament_id == 55);
    CHECK(info.remaining_weight_g == 850.0f);
    CHECK(info.material == "PLA");
    CHECK(info.color_rgb == 0xFF5500u);
    auto staged = Ad5xIfsTestAccess::get_override(backend, 0);
    REQUIRE(staged.has_value());
    CHECK(staged->brand == "Polymaker");
    CHECK(staged->spoolman_id == 42);
    CHECK(staged->spoolman_filament_id == 55);
    const auto stored = mock_printer.client.mock_db_get("lane_data", "lane1");
    REQUIRE_FALSE(stored.is_null());
    CHECK(stored["vendor_name"] == "Polymaker");
    CHECK(stored["spool_id"] == 42);
    CHECK(stored["material"].is_null());
    CHECK(stored["color"].is_null());

    Ad5xIfsTestAccess::parse_adventurer_json(backend, R"({
        "FFMInfo": {"ffmColor1": "#FF5500", "ffmType1": "PLA"}
    })");
    info = backend.get_slot_info(0);
    CHECK(info.brand == "Polymaker");
    CHECK(info.material == "PLA");
    CHECK(info.color_rgb == 0xFF5500u);

    // Re-bound to another spool: the picker has resolved it before the save.
    edit = backend.get_slot_info(0);
    edit.brand = "NewBrand";
    edit.spool_name = "NewSpool";
    edit.spoolman_id = 99;
    edit.color_rgb = 0xAABBCC;
    SpoolInfo spool;
    spool.id = 99;
    spool.vendor = "NewBrand";
    spool.filament_name = "NewSpool";
    spool.material = "PLA";
    spool.color_hex = "AABBCC";
    helix::test::spool_states(backend, 0, spool);
    helix::test::edit_slot_as_user(backend, 0, edit);
    info = backend.get_slot_info(0);
    CHECK(info.brand == "NewBrand");
    CHECK(info.spool_name == "NewSpool");
    CHECK(info.spoolman_id == 99);
    staged = Ad5xIfsTestAccess::get_override(backend, 0);
    REQUIRE(staged.has_value());
    CHECK(staged->brand == "NewBrand");
    CHECK(staged->spoolman_id == 99);

    // With no API and no store, the edit is still staged for this session.
    helix::test::RegisteredBackend<AmsBackendAd5xIfs> bare(nullptr, nullptr);
    helix::test::apply_edit(*bare, 0, edit);
    staged = Ad5xIfsTestAccess::get_override(*bare, 0);
    REQUIRE(staged.has_value());
    CHECK(staged->brand == "NewBrand");
    CHECK(staged->material.empty());
    CHECK_FALSE(staged->color_set);
}

// #981: update_slot_weight() is the consumption-sink's weight-only persist.
// It MUST update weight without re-asserting filament identity (material/
// color/locks) and MUST NOT rewrite Adventurer5M.json — the firmware-facing
// writers in apply_user_edit() reverted externally-set materials on every 60 s
// persist.

TEST_CASE("AD5X IFS user edit does not file as firmware truth without a printer frame (#1631)",
          "[ams][ad5x_ifs][1631]") {
    // colors_[]/materials_[] and their last_firmware_* baselines are the
    // firmware side of the backend: only a printer frame may move them. An
    // edit routed through them repaints the VendorCache record with the
    // user's own values before any gcode has left the process, and once the
    // override is cleared the lane asserts the abandoned edit as what the
    // machine said (prestonbrown/helixscreen#1631).
    Ad5xIfsTmpCacheDir tmp("ifs_user_edit_not_vendor_cache");
    MockPrinter mock_printer;
    auto& api = mock_printer.api;

    helix::test::RegisteredBackend<AmsBackendAd5xIfs> backend_reg(&api, nullptr);
    AmsBackendAd5xIfs& backend = *backend_reg;
    auto store = std::make_unique<helix::ams::FilamentSlotOverrideStore>(&api, "ifs");
    Ad5xIfsTestAccess::inject_override_store(backend, std::move(store));

    // Firmware's last word: lane 1 reads PETG / #00FF00.
    Ad5xIfsTestAccess::parse_adventurer_json(backend, R"({
        "FFMInfo": {"ffmColor1": "#00FF00", "ffmType1": "PETG"}
    })");
    const auto lane = backend.lane_id(0);
    auto vendor = helix::ams::lane_sources(lane).firmware;
    REQUIRE(vendor.has_value());
    REQUIRE(vendor->color_rgb == 0x00FF00u);
    REQUIRE(vendor->material == "PETG");

    // The user edits lane 1 to PLA / #7EC8E3. No printer frame follows.
    SlotInfo edit;
    edit.color_rgb = 0x7EC8E3;
    edit.material = "PLA";
    helix::test::edit_slot_as_user(backend, 0, edit);

    // Firmware's record still states its own last reading.
    vendor = helix::ams::lane_sources(lane).firmware;
    REQUIRE(vendor.has_value());
    CHECK(vendor->color_rgb == 0x00FF00u);
    CHECK(vendor->material == "PETG");

    // The edit stands behind the lane as the user's declaration.
    const auto local = helix::ams::lane_sources(lane).pending;
    REQUIRE(local.has_value());
    CHECK(local->color_rgb == 0x7EC8E3u);
    CHECK(local->material == "PLA");

    // The matching echo — firmware republishing what the write carried —
    // must not revert the edit one frame later.
    Ad5xIfsTestAccess::parse_adventurer_json(backend, R"({
        "FFMInfo": {"ffmColor1": "#7EC8E3", "ffmType1": "PLA"}
    })");
    auto info = backend.get_slot_info(0);
    CHECK(info.color_rgb == 0x7EC8E3u);
    CHECK(info.material == "PLA");
}

TEST_CASE("AD5X IFS apply_user_edit writes the edited values to Adventurer5M.json (#1631)",
          "[ams][ad5x_ifs][1631]") {
    // The firmware writers must carry the edit's own values, not whatever
    // the firmware-truth arrays hold: a write sourced from the arrays would
    // upload the stale pre-edit reading right back to the printer.
    Ad5xIfsTmpCacheDir tmp("ifs_user_edit_json_carries_edit");
    MockPrinter mock_printer;
    auto& api = mock_printer.api;

    helix::test::RegisteredBackend<AmsBackendAd5xIfs> backend_reg(&api, nullptr);
    AmsBackendAd5xIfs& backend = *backend_reg;
    auto store = std::make_unique<helix::ams::FilamentSlotOverrideStore>(&api, "ifs");
    Ad5xIfsTestAccess::inject_override_store(backend, std::move(store));

    const std::string json_path = (tmp.path / "Adventurer5M.json").string();
    {
        std::ofstream out(json_path);
        out << R"({"FFMInfo": {"ffmColor1": "#00FF00", "ffmType1": "PETG",)"
            << R"( "ffmColor2": "#0000FF", "ffmType2": "ABS"}})";
    }
    Ad5xIfsTestAccess::set_local_adventurer_json_path(backend, json_path);

    // Firmware truth as the printer last stated it.
    Ad5xIfsTestAccess::parse_adventurer_json(backend, R"({
        "FFMInfo": {"ffmColor1": "#00FF00", "ffmType1": "PETG",
                    "ffmColor2": "#0000FF", "ffmType2": "ABS"}
    })");

    SlotInfo edit;
    edit.color_rgb = 0x7EC8E3;
    edit.material = "PLA";
    helix::test::edit_slot_as_user(backend, 0, edit);

    std::ifstream in(json_path);
    std::stringstream buf;
    buf << in.rdbuf();
    auto doc = json::parse(buf.str());
    REQUIRE(doc.contains("FFMInfo"));
    // The edited lane carries the edit, not the stale reading.
    CHECK(doc["FFMInfo"]["ffmColor1"] == "#7EC8E3");
    CHECK(doc["FFMInfo"]["ffmType1"] == "PLA");
    // The read-modify-write leaves every other lane alone.
    CHECK(doc["FFMInfo"]["ffmColor2"] == "#0000FF");
    CHECK(doc["FFMInfo"]["ffmType2"] == "ABS");
}

TEST_CASE("AD5X IFS apply_user_edit _IFS_VARS payload merges the edited lane with firmware's "
          "(#1631)",
          "[ams][ad5x_ifs][1631]") {
    // _IFS_VARS replaces the plugin's whole colors/types list, so the push
    // after an edit must splice the edited lane over the firmware-truth
    // arrays — every other lane keeps what the printer last said. lessWaste
    // shape: 16 tool-indexed entries, identity map until a remap is parsed.
    Ad5xIfsTmpCacheDir tmp("ifs_user_edit_vars_merge");
    MockPrinter mock_printer;
    auto& api = mock_printer.api;

    helix::test::RegisteredBackend<GcodeCapturingBackend> backend_reg(&api, nullptr);
    GcodeCapturingBackend& backend = *backend_reg;
    Ad5xIfsTestAccess::set_has_ifs_vars(backend, true);
    Ad5xIfsTestAccess::set_var_prefix(backend, "less_waste");
    auto store = std::make_unique<helix::ams::FilamentSlotOverrideStore>(&api, "ifs");
    Ad5xIfsTestAccess::inject_override_store(backend, std::move(store));

    const std::string json_path = (tmp.path / "Adventurer5M.json").string();
    {
        std::ofstream out(json_path);
        out << R"({"FFMInfo": {"ffmColor1": "#00FF00", "ffmType1": "PETG",)"
            << R"( "ffmColor2": "#112233", "ffmType2": "ABS",)"
            << R"( "ffmColor3": "#445566", "ffmType3": "TPU",)"
            << R"( "ffmColor4": "#778899", "ffmType4": "PA"}})";
    }
    Ad5xIfsTestAccess::set_local_adventurer_json_path(backend, json_path);

    Ad5xIfsTestAccess::parse_adventurer_json(backend, R"({
        "FFMInfo": {"ffmColor1": "#00FF00", "ffmType1": "PETG",
                    "ffmColor2": "#112233", "ffmType2": "ABS",
                    "ffmColor3": "#445566", "ffmType3": "TPU",
                    "ffmColor4": "#778899", "ffmType4": "PA"}
    })");

    SlotInfo edit;
    edit.color_rgb = 0x7EC8E3;
    edit.material = "PLA";
    helix::test::edit_slot_as_user(backend, 0, edit);

    std::string expected_colors = "\"['7EC8E3', '112233', '445566', '778899'";
    std::string expected_types = "\"['PLA', 'ABS', 'TPU', 'PA'";
    for (int t = 4; t < 16; ++t) {
        expected_colors += ", ''";
        expected_types += ", ''";
    }
    expected_colors += "]\"";
    expected_types += "]\"";

    bool colors_ok = false;
    bool types_ok = false;
    for (const auto& g : backend.captured_gcodes) {
        if (g == "_IFS_VARS colors=" + expected_colors)
            colors_ok = true;
        if (g == "_IFS_VARS types=" + expected_types)
            types_ok = true;
    }
    CHECK(colors_ok);
    CHECK(types_ok);
}

// External color/material edits (Mainsail console, AD5X LCD, native zmod
// dialog, CHANGE_ZCOLOR from any non-Helix source) must REFRESH the Moonraker
// DB lane_data entry that Orca's MoonrakerPrinterAgent reads — they must NOT
// wipe the brand/spool_name/spoolman_id metadata (a "color change = physical
// swap" heuristic would leave lane_data stale after every external
// CHANGE_ZCOLOR).
// Initial startup observations are a baseline and never trigger a sync.
// Genuine spool removal is detected by the eject path (presence true→false
// in parse_adventurer_json) and clears the override there.
// in parse_adventurer_json) and clears the override there.

TEST_CASE("AD5X IFS GET_ZCOLOR eject keeps the override and lane_data (#1071)",
          "[ams][ad5x_ifs][filament_slot_override]") {
    // Genuine spool removal. presence is owned solely by GET_ZCOLOR now: when
    // apply_zcolor_result reports a slot present->absent the lane renders empty,
    // but #1071: the override (brand/spool_name/spoolman) and the MR DB lane_data
    // row are RETAINED so a re-inserted same spool keeps its assignment —
    // matching the AFC and Happy Hare backends, which never clear the link on
    // empty. (Previously this drove clear_override_locked, which also deleted the
    // lane_data row via store->clear_async.)
    //
    // The sibling test "a lane going empty keeps its Spoolman link" covers the
    // override-retention without a store; this case additionally verifies the MR
    // DB lane_data row survives.
    Ad5xIfsTmpCacheDir tmp("eject_clears_override");
    MockPrinter mock_printer;
    auto& api = mock_printer.api;

    helix::test::RegisteredBackend<AmsBackendAd5xIfs> backend_reg(&api, nullptr);
    AmsBackendAd5xIfs& backend = *backend_reg;
    Ad5xIfsTestAccess::set_has_ifs_vars(backend, true);
    auto store = std::make_unique<helix::ams::FilamentSlotOverrideStore>(&api, "ifs");
    Ad5xIfsTestAccess::inject_override_store(backend, std::move(store));

    mock_printer.client.mock_db_set(
        "lane_data", "lane1",
        nlohmann::json{
            {"vendor", "Polymaker"}, {"spool_id", 42}, {"material", "PLA"}, {"color", "#FF5500"}});
    helix::ams::FilamentSlotOverride ovr;
    ovr.brand = "Polymaker";
    ovr.spoolman_id = 42;
    ovr.material = "PLA";
    ovr.color_rgb = 0xFF5500;
    Ad5xIfsTestAccess::seed_override(backend, 0, ovr);

    // Loaded state: slot 0 present. (Establish presence explicitly — parse no
    // longer infers it.) Baseline color comes from the JSON parse.
    Ad5xIfsTestAccess::set_port_presence(backend, 0, true);
    Ad5xIfsTestAccess::parse_adventurer_json(backend, R"({
        "FFMInfo": {"ffmColor1": "#FF5500", "ffmType1": "PLA"}
    })");
    REQUIRE(Ad5xIfsTestAccess::get_override(backend, 0).has_value());

    // Eject: GET_ZCOLOR reports slot 0 ABSENT. The present->absent transition in
    // apply_zcolor_result drops presence/status but RETAINS the override and the
    // MR DB lane_data entry (#1071).
    {
        AmsBackendAd5xIfs::ZColorSilentResult r;
        r.saw_valid_response = true;
        // slots[0] left empty => absent
        Ad5xIfsTestAccess::apply_zcolor_result(backend, r);
    }

    // The lane renders removed (presence/status dropped)...
    REQUIRE_FALSE(Ad5xIfsTestAccess::port_presence(backend, 0));
    {
        auto info = backend.get_slot_info(0);
        CHECK(info.status != SlotStatus::LOADED);
        // ...but the Spoolman link survives the empty.
        CHECK(info.brand == "Polymaker");
        CHECK(info.spoolman_id == 42);
    }
    CHECK(Ad5xIfsTestAccess::get_override(backend, 0).has_value());
    CHECK_FALSE(mock_printer.client.mock_db_get("lane_data", "lane1").is_null());
}

// _IFS_VARS mirror: when an external CHANGE_ZCOLOR fires, parse_adventurer_json
// must mirror the new colors_/materials_ snapshot into the lessWaste/bambufy
// plugin's <prefix>_colors / <prefix>_types save_variables. Audited 2026-05-04
// against Hrybmo/lesswaste and function3d/bambufy: neither plugin self-syncs
// in response to CHANGE_ZCOLOR, so without this mirror the plugin's runout-
// recovery alternate-port lookup, smart-purge skip decision, and
// _IFS_COLORS_ASSIGN dialog all run against stale color data and silently
// print the wrong color or skip the wrong purge.

// A change made on the printer's screen is mirrored into the plugin's variables.
// bambufy's macro takes SHOW=0 to skip its echo; lessWaste's rejects it.
TEST_CASE("AD5X IFS mirrors an external color change into the plugin's _IFS_VARS",
          "[ams][ad5x_ifs][filament_slot_override]") {
    struct Row {
        const char* prefix; // "" = stock zmod, no _IFS_VARS macro
        bool show0;
    };
    const Row rows[] = {{"less_waste", false}, {"bambufy", true}, {"", false}};
    for (const auto& row : rows) {
        CAPTURE(row.prefix);
        const bool plugin = row.prefix[0] != '\0';
        Ad5xIfsTmpCacheDir tmp("ifs_vars_mirror");
        MockPrinter mock_printer;
        auto& api = mock_printer.api;
        GcodeCapturingBackend backend(&api, nullptr);
        Ad5xIfsTestAccess::set_has_ifs_vars(backend, plugin);
        if (plugin) {
            Ad5xIfsTestAccess::set_var_prefix(backend, row.prefix);
        }
        Ad5xIfsTestAccess::inject_override_store(
            backend, std::make_unique<helix::ams::FilamentSlotOverrideStore>(&api, "ifs"));
        Ad5xIfsTestAccess::set_port_presence(backend, 0, true);

        // The first parse is a baseline: nothing to mirror.
        Ad5xIfsTestAccess::parse_adventurer_json(backend, R"({
            "FFMInfo": {"ffmColor1": "#FF5500", "ffmType1": "PLA"}
        })");
        CHECK_FALSE(backend.any_gcode_starts_with("_IFS_VARS"));
        Ad5xIfsTestAccess::parse_adventurer_json(backend, R"({
            "FFMInfo": {"ffmColor1": "#0055FF", "ffmType1": "PETG"}
        })");

        CHECK(Ad5xIfsTestAccess::external_sync_count(backend) > 0);
        bool colors = false;
        bool types = false;
        for (const auto& g : backend.captured_gcodes) {
            if (g.rfind("_IFS_VARS ", 0) != 0) {
                continue;
            }
            CHECK((g.find("SHOW=0") != std::string::npos) == row.show0);
            colors |= g.rfind("_IFS_VARS colors=", 0) == 0 && g.find("'0055FF'") != g.npos;
            types |= g.rfind("_IFS_VARS types=", 0) == 0 && g.find("'PETG'") != g.npos;
        }
        CHECK(colors == plugin);
        CHECK(types == plugin);
    }
}

// lessWaste's color and type variables hold 16 tools and a save persists across
// reboots, so a truncated pair is pushed back whole; bambufy's hold 4 (#1247).
TEST_CASE("AD5X IFS repairs truncated lessWaste colors and types only", "[ams][ad5x_ifs][1247]") {
    helix::test::StartedBackend<GcodeCapturingBackend> backend;
    Ad5xIfsTestAccess::set_has_ifs_vars(backend, true);
    seed_standard_colors(backend);
    const json tools = json::array({1, 2, 3, 4, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5});
    const json colors = json::array({"FF0000", "00FF00", "0000FF", "FFFFFF"});
    const json types = json::array({"PLA", "PETG", "ABS", "TPU"});

    backend.fire_status(make_save_variables(json{
        {"less_waste_tools", tools}, {"less_waste_colors", colors}, {"less_waste_types", types}}));
    CHECK(backend.any_gcode_starts_with("_IFS_VARS types="));
    const std::string repair = "_IFS_VARS colors=\"['FF0000', '00FF00', '0000FF', 'FFFFFF', '', "
                               "'', '', '', '', '', '', '', '', '', '', '']\"";
    CHECK(std::count(backend.captured_gcodes.begin(), backend.captured_gcodes.end(), repair) == 1);
    for (const auto& g : backend.captured_gcodes) {
        CHECK(g.find("SHOW=0") == std::string::npos);
    }

    backend.captured_gcodes.clear();
    json full_colors = json::array();
    json full_types = json::array();
    for (int i = 0; i < 16; ++i) {
        full_colors.push_back(i < 4 ? "FF0000" : "");
        full_types.push_back(i < 4 ? "PLA" : "");
    }
    backend.fire_status(make_save_variables(json{{"less_waste_tools", tools},
                                                 {"less_waste_colors", full_colors},
                                                 {"less_waste_types", full_types}}));
    Ad5xIfsTestAccess::set_var_prefix(backend, "bambufy");
    backend.fire_status(make_save_variables(
        json{{"bambufy_tools", tools}, {"bambufy_colors", colors}, {"bambufy_types", types}}));
    CHECK_FALSE(backend.any_gcode_starts_with("_IFS_VARS colors="));
    CHECK_FALSE(backend.any_gcode_starts_with("_IFS_VARS types="));
}

// At boot the plugin's rows arrive before Adventurer5M.json, so a slot has no
// color yet. Neither that nor the first real reading is a spool swap, whatever
// color the saved record holds.
TEST_CASE("AD5X IFS boot keeps the saved record until and after the first color reading",
          "[ams][ad5x_ifs][filament_slot_override]") {
    Ad5xIfsTmpCacheDir tmp("boot_baseline");
    MockPrinter mock_printer;
    auto& api = mock_printer.api;
    helix::test::RegisteredWired<AmsBackendAd5xIfs> backend_reg(&api);
    auto& backend = *backend_reg;
    Ad5xIfsTestAccess::inject_override_store(
        backend, std::make_unique<helix::ams::FilamentSlotOverrideStore>(&api, "ifs"));
    mock_printer.client.mock_db_set(
        "lane_data", "lane1",
        json{
            {"vendor", "Polymaker"}, {"spool_id", 42}, {"material", "PETG"}, {"color", "#898989"}});
    helix::ams::FilamentSlotOverride ovr;
    ovr.brand = "Polymaker";
    ovr.spoolman_id = 42;
    ovr.material = "PETG";
    ovr.color_rgb = 0x898989;
    Ad5xIfsTestAccess::seed_override(backend, 0, ovr);

    const auto kept = [&](const char* material) {
        const auto staged = Ad5xIfsTestAccess::get_override(backend, 0);
        REQUIRE(staged.has_value());
        CHECK(staged->brand == "Polymaker");
        CHECK(staged->spoolman_id == 42);
        CHECK(staged->material == material);
        CHECK_FALSE(mock_printer.client.mock_db_get("lane_data", "lane1").is_null());
    };
    const auto reads = [&backend](const char* color) {
        Ad5xIfsTestAccess::parse_adventurer_json(
            backend, json{{"FFMInfo", {{"ffmColor1", color}, {"ffmType1", "PLA"}}}}.dump());
    };

    backend.fire_status(make_save_variables(
        json{{"less_waste_tools", json::array({0, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5})},
             {"less_waste_current_tool", -1},
             {"less_waste_external", 0}}));
    kept("PETG");

    for (int poll = 0; poll < 2; ++poll) {
        reads("#0055FF");
        kept("PETG");
        CHECK(Ad5xIfsTestAccess::last_firmware_color(backend, 0) == 0x0055FFu);
    }
    auto info = backend.get_slot_info(0);
    CHECK(info.brand == "Polymaker");
    CHECK(info.material == "PLA"); // firmware states the type

    // A later change is an edit on the printer: the record follows, brand kept.
    Ad5xIfsTestAccess::set_port_presence(backend, 0, true);
    reads("#FF5500");
    kept("PLA");
    CHECK(Ad5xIfsTestAccess::get_override(backend, 0)->color_rgb == 0xFF5500u);
    info = backend.get_slot_info(0);
    CHECK(info.brand == "Polymaker");
    CHECK(info.color_rgb == 0xFF5500u);
}

TEST_CASE_METHOD(RegisteredAd5xIfs,
                 "AD5X IFS firmware color change with no override creates a minimal one",
                 "[ams][ad5x_ifs][filament_slot_override]") {
    // No override seeded and no override store wired up — sync_override_to_
    // firmware_locked still creates the in-memory minimal override (and
    // skips save_async cleanly when override_store_ is null). This proves
    // the helper is null-safe and that lane_data publication doesn't gate
    // the in-memory sync.

    // parse_adventurer_json no longer owns presence (GET_ZCOLOR does); seed it so
    // the external-color-change sync path runs as it does in production after the
    // post-parse GET_ZCOLOR. (Baseline parse never syncs — first observation.)
    Ad5xIfsTestAccess::set_port_presence(backend, 0, true);

    // First parse establishes baseline only — no sync.
    Ad5xIfsTestAccess::parse_adventurer_json(backend, R"({
        "FFMInfo": {"ffmColor1": "#FF5500", "ffmType1": "PLA"}
    })");
    {
        auto info = backend.get_slot_info(0);
        CHECK(info.color_rgb == 0xFF5500u);
        CHECK(info.brand.empty());
    }
    CHECK_FALSE(Ad5xIfsTestAccess::get_override(backend, 0).has_value());

    // Second parse: external color change. Minimal override created (carries
    // color + material only; brand etc. left at defaults).
    Ad5xIfsTestAccess::parse_adventurer_json(backend, R"({
        "FFMInfo": {"ffmColor1": "#0055FF", "ffmType1": "PETG"}
    })");
    {
        auto info = backend.get_slot_info(0);
        CHECK(info.color_rgb == 0x0055FFu);
        CHECK(info.material == "PETG");
        CHECK(info.brand.empty());
    }
    auto staged = Ad5xIfsTestAccess::get_override(backend, 0);
    REQUIRE(staged.has_value());
    CHECK(staged->color_rgb == 0x0055FFu);
    CHECK(staged->material == "PETG");
    CHECK(staged->brand.empty());
}

// nullopt is "no reading yet"; black (0) is a reading like any other.
TEST_CASE_METHOD(RegisteredAd5xIfs, "AD5X IFS color baseline moves on readings only",
                 "[ams][ad5x_ifs][filament_slot_override]") {
    struct Row {
        const char* name;
        std::vector<std::optional<uint32_t>> readings;
        uint32_t baseline;
        std::optional<uint32_t> synced; // the record a change wrote, nullopt = none
    };
    const Row rows[] = {
        {"a missed poll", {0xFF5500, std::nullopt, 0xFF5500}, 0xFF5500, std::nullopt},
        {"steady black", {0x000000, 0x000000, 0x000000}, 0x000000, std::nullopt},
        {"a change to black", {0xFF0000, 0x000000}, 0x000000, 0x000000},
    };
    int slot = 0;
    for (const auto& row : rows) {
        INFO(row.name);
        for (const auto& reading : row.readings) {
            if (reading) {
                Ad5xIfsTestAccess::check_external_color_change(backend, slot, *reading);
            } else {
                Ad5xIfsTestAccess::check_external_color_change(backend, slot, std::nullopt);
            }
        }
        CHECK(Ad5xIfsTestAccess::last_firmware_color(backend, slot) == row.baseline);
        const auto record = Ad5xIfsTestAccess::get_override(backend, slot);
        CHECK(record.has_value() == row.synced.has_value());
        if (row.synced) {
            CHECK(record->color_rgb == *row.synced);
            CHECK(record->color_set);
        }
        ++slot;
    }
}

TEST_CASE("AD5X IFS clear_slot_override erases in-memory override and MR DB entry",
          "[ams][ad5x_ifs][filament_slot_override][1625]") {
    Ad5xIfsTmpCacheDir tmp("clear_slot_override");
    MockPrinter mock_printer;
    auto& api = mock_printer.api;
    helix::test::RegisteredBackend<AmsBackendAd5xIfs> backend_reg(&api, nullptr);
    AmsBackendAd5xIfs& backend = *backend_reg;
    Ad5xIfsTestAccess::set_has_ifs_vars(backend, true);
    Ad5xIfsTestAccess::inject_override_store(
        backend, std::make_unique<helix::ams::FilamentSlotOverrideStore>(&api, "ifs"));
    mock_printer.client.mock_db_set(
        "lane_data", "lane1",
        json{{"vendor", "Polymaker"}, {"spool_id", 42}, {"material", "PLA"}, {"color", "#FF5500"}});
    helix::ams::FilamentSlotOverride ovr;
    ovr.brand = "Polymaker";
    ovr.spool_name = "PolyLite Orange";
    ovr.spoolman_id = 42;
    ovr.material = "PLA";
    ovr.color_rgb = 0xFF5500;
    ovr.total_weight_g = 1000.0f;
    ovr.remaining_weight_g = 750.0f;
    Ad5xIfsTestAccess::seed_override(backend, 0, ovr);
    Ad5xIfsTestAccess::parse_adventurer_json(backend, R"({
        "FFMInfo": {"ffmColor1": "#FF5500", "ffmType1": "PLA"}
    })");
    CHECK(backend.get_slot_info(0).remaining_weight_g == 750.0f);

    // Indices outside the lanes must not be clamped onto one.
    for (const int index : {-1, static_cast<int>(AmsBackendAd5xIfs::kDefaultPorts), 999}) {
        backend.clear_slot_override(index);
    }
    REQUIRE(Ad5xIfsTestAccess::get_override(backend, 0).has_value());
    CHECK(backend.get_slot_info(0).brand == "Polymaker");

    // Twice: the second call finds nothing to clear.
    for (int call = 0; call < 2; ++call) {
        CAPTURE(call);
        backend.clear_slot_override(0);
        CHECK_FALSE(Ad5xIfsTestAccess::get_override(backend, 0).has_value());
        CHECK(mock_printer.client.mock_db_get("lane_data", "lane1").is_null());
        const auto info = backend.get_slot_info(0);
        CHECK(info.brand.empty());
        CHECK(info.spool_name.empty());
        CHECK(info.spoolman_id == 0);
        CHECK(info.spoolman_vendor_id == 0);
        CHECK(info.remaining_weight_g < 0.0f);
        CHECK(info.total_weight_g < 0.0f);
        CHECK(info.color_name.empty());
        // The firmware's color and type stay.
        CHECK(info.color_rgb == 0xFF5500u);
        CHECK(info.material == "PLA");
    }

    // A live Spoolman link with no record behind it goes too (#1625).
    REQUIRE(Ad5xIfsTestAccess::seed_live_spoolman_link(backend, 0, 42, 77, 3));
    REQUIRE(backend.get_slot_info(0).spoolman_filament_id == 77);
    backend.clear_slot_override(0);
    const auto info = backend.get_slot_info(0);
    CHECK(info.spoolman_id == 0);
    CHECK(info.spoolman_vendor_id == 0);
    CHECK(info.spoolman_filament_id == 0);
}
