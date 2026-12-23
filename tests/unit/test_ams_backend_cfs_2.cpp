// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ams_backend_cfs_split_common.h"
#include "printer_discovery.h"

TEST_CASE("CFS operations emit the firmware's scripts per dialect", "[ams][cfs][968]") {
    using V = helix::printer::CfsMacroVariant;
    const std::string save = "SAVE_GCODE_STATE NAME=helix_cfs_load\nBOX_SAVE_FAN\n";
    const std::string restore =
        "BOX_RESTORE_FAN\nBOX_MOVE_TO_SAFE_POS\nRESTORE_GCODE_STATE NAME=helix_cfs_load";
    // K2 parks around CR_BOX_* and wipes after a feed. K1 runs the box.cfg
    // chains: no BOX_MODE_WAIT, a bare BOX_MATERIAL_FLUSH, the wipe before the
    // new feed in a swap and no unload positioning.
    const std::string k2 = save + "BOX_GO_TO_EXTRUDE_POS\nBOX_MODE_WAIT\n";
    const std::string k1 = save + "BOX_ERROR_CLEAR\nBOX_CHECK_MATERIAL\n";

    CHECK(AmsBackendCfs::load_gcode(0) ==
          k2 +
              "CR_BOX_PRE_OPT\nCR_BOX_EXTRUDE TNN=T1A\nCR_BOX_WASTE\nCR_BOX_FLUSH TNN=T1A\n"
              "CR_BOX_END_OPT\nBOX_NOZZLE_CLEAN\n" +
              restore);
    CHECK(AmsBackendCfs::unload_gcode() ==
          k2 +
              "CR_BOX_PRE_OPT\nBOX_CUT_MATERIAL\nBOX_MODE_WAIT\nCR_BOX_RETRUDE\n"
              "CR_BOX_END_OPT\n" +
              restore);
    CHECK(AmsBackendCfs::swap_gcode(1) ==
          k2 +
              "CR_BOX_PRE_OPT\nBOX_CUT_MATERIAL\nBOX_MODE_WAIT\nCR_BOX_RETRUDE\nBOX_MODE_WAIT\n"
              "CR_BOX_EXTRUDE TNN=T1B\nCR_BOX_WASTE\nCR_BOX_FLUSH TNN=T1B\nCR_BOX_END_OPT\n"
              "BOX_NOZZLE_CLEAN\n" +
              restore);
    CHECK(AmsBackendCfs::load_gcode(0, V::K1) ==
          k1 +
              "BOX_GO_TO_EXTRUDE_POS\nBOX_EXTRUDE_MATERIAL TNN=T1A\n"
              "BOX_EXTRUDER_EXTRUDE TNN=T1A\nBOX_MATERIAL_FLUSH\n" +
              restore);
    CHECK(AmsBackendCfs::unload_gcode(V::K1) ==
          k1 + "BOX_CUT_MATERIAL\nBOX_RETRUDE_MATERIAL\n" + restore);
    CHECK(AmsBackendCfs::swap_gcode(5, V::K1) ==
          k1 +
              "BOX_CUT_MATERIAL\nBOX_RETRUDE_MATERIAL\nBOX_GO_TO_EXTRUDE_POS\n"
              "BOX_NOZZLE_CLEAN\nBOX_EXTRUDE_MATERIAL TNN=T2B\nBOX_EXTRUDER_EXTRUDE TNN=T2B\n"
              "BOX_MATERIAL_FLUSH\n" +
              restore);

    for (V variant : {V::K2, V::K1}) {
        CHECK(AmsBackendCfs::load_gcode(15, variant).find("TNN=T4D") != std::string::npos);
        for (int idx : {-1, 16}) {
            CHECK(AmsBackendCfs::load_gcode(idx, variant).empty());
            CHECK(AmsBackendCfs::swap_gcode(idx, variant).empty());
        }
    }
    CHECK(AmsBackendCfs::reset_gcode() == "BOX_ERROR_CLEAR");
    CHECK(AmsBackendCfs::recover_gcode(V::K2) == "BOX_ERROR_RESUME_PROCESS");
    CHECK(AmsBackendCfs::recover_gcode(V::K1) == "RESUME");
}

TEST_CASE("CFS change_tool selects load-vs-swap from filament_loaded (#968)", "[ams][cfs][k1]") {
    // A preselected slot with an empty nozzle is a fresh load: there is nothing to cut.
    const bool loaded = GENERATE(false, true);
    CAPTURE(loaded);

    helix::test::StartedBackend<CfsK1RemapHelper> backend;
    backend.fire_status(make_cfs_notification(make_multi_unit_box(1)));
    CfsTestAccess::set_loaded_state(backend, loaded, /*current_slot=*/2);

    REQUIRE(backend.change_tool(0).result == AmsResult::SUCCESS);
    REQUIRE(backend.dispatched.size() == 1);
    const std::string& g = backend.dispatched[0];
    CHECK((g.find("BOX_CUT_MATERIAL") != std::string::npos) == loaded);
    CHECK((g.find("BOX_RETRUDE_MATERIAL") != std::string::npos) == loaded);
    CHECK(g.find("BOX_EXTRUDE_MATERIAL TNN=T1A") != std::string::npos);
}

TEST_CASE("CFS push_slot_identity_to_firmware writes color + material code",
          "[ams][cfs][firmware_writeback][968]") {
    struct Row {
        const char* name;
        std::vector<std::string> codes; // unit 1's reported codes; empty = four boxes
        std::vector<std::string> colors;
        int slot;
        const char* material;
        const char* brand;
        const char* catalog_id;
        uint32_t color;
        const char* bay;  // nullptr = refused, nothing sent
        const char* code; // nullptr = material not written
        const char* rgb;
    };
    const std::vector<std::string> none = {"-1", "-1", "-1", "-1"};
    const Row row = GENERATE_REF(
        Row{"no code reported: generic catalog code",
            {},
            {},
            0,
            "PETG",
            "Generic",
            "",
            0xFF0000,
            "ADDR=1 NUM=A",
            "000003",
            "0FF0000"},
        Row{"unreported brand falls back to generic", none, none, 1, "PLA", "Creality",
            "creality-hyper-pla", 0x00FF00, "ADDR=1 NUM=B", "000001", "000FF00"},
        Row{"brand|type seen on another slot",
            {"-1", "000003", "-1", "-1"},
            {"-1", "01B04AE", "-1", "-1"},
            0,
            "PETG",
            "Generic",
            "",
            0xFF0000,
            "ADDR=1 NUM=A",
            "000003",
            "0FF0000"},
        Row{"reported brand code replayed in full",
            {"101001", "-1", "-1", "-1"},
            {"0FF0000", "-1", "-1", "-1"},
            1,
            "PLA",
            "Creality",
            "creality-hyper-pla",
            0x00FF00,
            "ADDR=1 NUM=B",
            "101001",
            "000FF00"},
        Row{"a brand's code the box reported, picked by name alone",
            {"101001", "-1", "-1", "-1"},
            {"0FF0000", "-1", "-1", "-1"},
            1,
            "PLA",
            "Creality",
            "",
            0x00FF00,
            "ADDR=1 NUM=B",
            "101001",
            "000FF00"},
        Row{"catalog pick uses its own cfs id",
            {"-1", "-1", "000003", "-1"},
            {"-1", "-1", "0000000", "-1"},
            0,
            "PETG",
            "Generic",
            "generic-petg",
            0xFF0000,
            "ADDR=1 NUM=A",
            "000003",
            "0FF0000"},
        Row{"material with no code",
            {"000003", "-1", "-1", "-1"},
            {"01B04AE", "-1", "-1", "-1"},
            2,
            "Unobtanium",
            "ACME",
            "",
            0xFF0000,
            "ADDR=1 NUM=C",
            nullptr,
            "0FF0000"},
        Row{"emptied writes the unset value",
            {},
            {},
            0,
            "",
            "",
            "",
            helix::kAmsDefaultSlotColor,
            "ADDR=1 NUM=A",
            "-1",
            "-1"},
        Row{"box 2", {}, {}, 5, "Unobtanium", "", "", 0x00FF00, "ADDR=2 NUM=B", nullptr, "000FF00"},
        Row{"last bay",
            {},
            {},
            15,
            "Unobtanium",
            "",
            "",
            0xFFFFFF,
            "ADDR=4 NUM=D",
            nullptr,
            "0FFFFFF"},
        Row{"alpha byte masked",
            {},
            {},
            0,
            "Unobtanium",
            "",
            "",
            0xAA112233,
            "ADDR=1 NUM=A",
            nullptr,
            "0112233"},
        Row{"pure black is a color",
            {},
            {},
            0,
            "Unobtanium",
            "",
            "",
            0,
            "ADDR=1 NUM=A",
            nullptr,
            "0000000"},
        Row{"negative slot", {}, {}, -1, "", "", "", 0xFF0000, nullptr, nullptr, nullptr},
        Row{"slot 16", {}, {}, 16, "", "", "", 0xFF0000, nullptr, nullptr, nullptr},
        Row{"slot 99", {}, {}, 99, "PETG", "Generic", "", 0xFF0000, nullptr, nullptr, nullptr});
    INFO(row.name);

    helix::test::StartedBackend<CfsRemapHelper> helper;
    helper.fire_status(make_cfs_notification(
        row.codes.empty() ? make_multi_unit_box(4) : make_single_unit_box(row.codes, row.colors)));
    const auto result = helper.push(row.slot, row.material, row.brand, row.catalog_id, row.color);

    if (!row.bay) {
        CHECK_FALSE(result.success());
        CHECK(helper.captured.empty());
        return;
    }
    REQUIRE(result.success());
    const std::string write = std::string("BOX_MODIFY_TN_DATA ") + row.bay + " PART=";
    std::string gcode = row.code ? write + "material_type DATA=" + row.code + "\n" : "";
    gcode += write + "color_value DATA=" + row.rgb;
    CHECK(helper.captured == std::vector<std::string>{gcode, "BOX_UPDATE_SAME_MATERIAL_LIST"});
}

TEST_CASE("CFS is discovered from the box object, its dialect from the printer type",
          "[ams][cfs][discovery][968]") {
    using V = helix::printer::CfsMacroVariant;
    struct Row {
        const char* type;
        bool box;
        V variant;
    };
    const Row row = GENERATE(Row{"Creality K1C", true, V::K1}, Row{"Creality K1 Max", true, V::K1},
                             Row{"Creality K2 Plus", true, V::K2}, Row{"", true, V::K2},
                             Row{"Creality K1C", false, V::K1});
    CAPTURE(row.type, row.box);

    auto* config = Config::get_instance();
    const std::string type_path = config->df() + "type";
    const std::string saved = config->get<std::string>(type_path, "");
    config->set<std::string>(type_path, row.type);

    AmsBackendCfs backend(nullptr, nullptr);
    CHECK(CfsTestAccess::macro_variant(backend) == row.variant);
    helix::PrinterDiscovery discovery;
    nlohmann::json objects = {"configfile", "extruder", "heater_bed"};
    if (row.box) {
        objects.push_back("box");
    }
    discovery.parse_objects(objects);
    CHECK(discovery.has_mmu() == row.box);
    if (row.box) {
        CHECK(discovery.get_mmu_type() == AmsType::CFS);
    }

    config->set<std::string>(type_path, saved);
}

// CFS BOX_MODIFY_TN tool remap (set_tool_mapping)

TEST_CASE("CFS set_tool_mapping emits BOX_MODIFY_TN with TNN keys/values", "[ams][cfs][remap]") {
    // Tool numbers are bounded by the TNN alphabet, slots by the attached boxes.
    struct Row {
        int units, tool, slot;
        AmsResult result;
        const char* gcode; // nullptr = refused, nothing sent
    };
    const Row row = GENERATE(Row{4, 0, 0, AmsResult::SUCCESS, "BOX_MODIFY_TN T1A=T1A"},
                             Row{4, 0, 5, AmsResult::SUCCESS, "BOX_MODIFY_TN T1A=T2B"},
                             Row{4, 15, 0, AmsResult::SUCCESS, "BOX_MODIFY_TN T4D=T1A"},
                             Row{1, 7, 1, AmsResult::SUCCESS, "BOX_MODIFY_TN T2D=T1B"},
                             Row{1, 0, 3, AmsResult::SUCCESS, "BOX_MODIFY_TN T1A=T1D"},
                             Row{4, 16, 0, AmsResult::INVALID_TOOL, nullptr},
                             Row{4, -1, 0, AmsResult::INVALID_TOOL, nullptr},
                             Row{4, 0, 16, AmsResult::INVALID_SLOT, nullptr},
                             Row{4, 0, -1, AmsResult::INVALID_SLOT, nullptr},
                             Row{1, 0, 7, AmsResult::INVALID_SLOT, nullptr});
    CAPTURE(row.units, row.tool, row.slot);

    helix::test::StartedBackend<CfsRemapHelper> helper;
    helper.fire_status(make_cfs_notification(make_multi_unit_box(row.units)));
    CHECK(helper.set_tool_mapping(row.tool, row.slot).result == row.result);
    CHECK(helper.captured ==
          (row.gcode ? std::vector<std::string>{row.gcode} : std::vector<std::string>{}));
}

TEST_CASE("CFS refresh_rfid probes each connected unit via BOX_INFO_REFRESH",
          "[ams][cfs][refresh]") {
    struct Helper : CfsRemapHelper {
        void on_started() override {}
    };
    const int units = GENERATE(0, 1, 2);
    CAPTURE(units);
    Helper h;
    CfsTestAccess::set_connected_units(h, units);

    REQUIRE(h.execute_device_action("refresh_rfid", std::any{}).result == AmsResult::SUCCESS);
    std::vector<std::string> probes = {"BOX_INFO_REFRESH ADDR=1 NUM=15",
                                       "BOX_INFO_REFRESH ADDR=2 NUM=15"};
    probes.resize(static_cast<size_t>(units));
    CHECK(h.captured == probes);
}

// CFS BOX_MODIFY_TN_DATA color firmware-writeback (push_slot_identity_to_firmware)
//
// Format reverse-engineered from K2's master-server binary
// (`strings /usr/bin/master-server | grep BOX_MODIFY_TN_DATA`):
//   BOX_MODIFY_TN_DATA ADDR=<1..4> NUM=<A|B|C|D> PART=color_value DATA=0RRGGBB
//
// Validated round-trip on K2 Plus 2026-05-10 — see
// .claude/scratchpad/research/k2-box-firmware-writeback.md.
//
// CRITICAL: invalid args trigger box_wrapper TypeError → klippy invoke_shutdown.
// These tests cover the validation guards in push_slot_identity_to_firmware that
// prevent any out-of-range slot index or zero-color sentinel from reaching the
// firmware as a malformed gcode.

TEST_CASE("CFS set_tool_mapping updates local tool_to_slot_map", "[ams][cfs][remap]") {
    helix::test::StartedBackend<CfsRemapHelper> helper;
    helper.fire_status(
        {{"method", "notify_status_update"}, {"params", json::array({make_cfs_status_json(), 0})}});
    const auto baseline = helper.get_tool_mapping();
    REQUIRE_FALSE(baseline.empty()); // box.map populated by handle_status

    // A lane the box has not reported is refused and moves nothing.
    REQUIRE(helper.set_tool_mapping(1, 5).result == AmsResult::INVALID_SLOT);
    CHECK(helper.captured.empty());
    CHECK(helper.get_tool_mapping() == baseline);

    REQUIRE(helper.set_tool_mapping(1, 3).result == AmsResult::SUCCESS);
    const auto after = helper.get_tool_mapping();
    REQUIRE(after.size() == baseline.size());
    CHECK(after[1] == 3);
    CHECK(after[3] == -1);
    const auto info = helper.get_system_info();
    REQUIRE(info.get_slot_global(3) != nullptr);
    CHECK(info.get_slot_global(3)->mapped_tool == 1);
    REQUIRE(info.get_slot_global(1) != nullptr);
    CHECK(info.get_slot_global(1)->mapped_tool == -1);
}

TEST_CASE("CFS slot bounds agree across entry points (#1623)", "[ams][cfs][slot-bounds][1623]") {
    // change_tool is bounded by the TNN alphabet; everything else by the attached boxes.
    struct Row {
        bool change_tool;
        int slot;
        bool ok;
    };
    const Row row =
        GENERATE(Row{false, 7, false}, Row{true, 7, true}, Row{false, 3, true}, Row{true, 3, true});
    CAPTURE(row.change_tool, row.slot);

    helix::test::StartedBackend<CfsRemapHelper> helper;
    helper.fire_status(make_cfs_notification(make_multi_unit_box(1)));
    REQUIRE(helper.get_system_info().total_slots == 4);

    const auto err =
        row.change_tool ? helper.change_tool(row.slot) : helper.load_filament(row.slot);
    CHECK(err.result == (row.ok ? AmsResult::SUCCESS : AmsResult::INVALID_SLOT));
    CHECK(helper.dispatched.empty() == !row.ok);

    helper.captured.clear();
    helper.push(7, "PLA", "Generic", "", 0xFF0000);
    CHECK(helper.captured.empty());
    SlotInfo edit;
    edit.material = "PLA";
    edit.color_rgb = 0xFF5500;
    const auto edit_err = helix::test::apply_edit(helper, 7, edit);
    const auto mapping_err = helper.set_tool_mapping(0, 7);
    CHECK(edit_err.result == AmsResult::INVALID_SLOT);
    CHECK(mapping_err.technical_msg == edit_err.technical_msg);
    CHECK(mapping_err.technical_msg.find("(0-3)") != std::string::npos);
}

// A backend that has parsed no box frame: total_slots is 0, which means the
// box size is UNKNOWN, not that the box has no bays. The print-start mapping
// restore fires on klippy READY, unordered against the first box frame, and
// its recovery record is deleted when a send is refused - so the pre-frame
// window must stay permissive, bounded only by the TNN alphabet.
TEST_CASE("CFS slot bounds before the first box frame (#1623)", "[ams][cfs][slot-bounds][1623]") {
    CfsRemapHelper helper;
    helper.mark_running();
    REQUIRE(helper.get_system_info().total_slots == 0);

    SECTION("a remap before the first box frame is not refused") {
        auto err = helper.set_tool_mapping(0, 2);
        REQUIRE(err.result == AmsResult::SUCCESS);
        REQUIRE_FALSE(helper.captured.empty());
    }

    SECTION("a load before the first box frame dispatches") {
        auto err = helper.load_filament(2);
        REQUIRE(err.result == AmsResult::SUCCESS);
        REQUIRE_FALSE(helper.dispatched.empty());
    }

    SECTION("an identity write before the first box frame still leaves the app") {
        helper.push(2, "PLA", "Generic", "", 0xFF0000);
        REQUIRE_FALSE(helper.captured.empty());
    }

    SECTION("a slot past the TNN alphabet is refused even unparsed") {
        auto err = helper.set_tool_mapping(0, 16);
        REQUIRE(err.result == AmsResult::INVALID_SLOT);
    }
}

TEST_CASE("CFS declares a persistent remap route and owns its table", "[ams][cfs][remap]") {
    CfsRemapHelper helper;
    REQUIRE(helper.owns_tool_mapping_table());
    REQUIRE(helix::printer::can_remap(helper));
    REQUIRE(helix::printer::remap_is_persistent(helper.get_remap_strategy()));
}

// Filament slot override integration

TEST_CASE("CFS apply_user_edit writes to store", "[ams][cfs][filament_slot_override]") {
    CfsTmpCacheDir tmp("task14_persist_true");
    MockPrinter mock_printer;
    auto& api = mock_printer.api;

    helix::test::RegisteredWired<AmsBackendCfs> backend_reg(&api);
    auto& backend = *backend_reg;
    auto store = std::make_unique<helix::ams::FilamentSlotOverrideStore>(&api, "cfs");
    CfsTestAccess::inject_override_store(backend, std::move(store));

    // Prime the backend with 4 slots so apply_user_edit's index check passes.
    json box = make_single_unit_box({"101001", "101001", "101001", "101001"},
                                    {"0000000", "0FFFFFF", "00A2989", "0C12E1F"});
    backend.fire_status(make_cfs_notification(box));

    SlotInfo edit;
    edit.brand = "Polymaker";
    edit.spool_name = "PolyLite PLA Orange";
    edit.spoolman_id = 42;
    edit.remaining_weight_g = 850.0f;
    edit.material = "PLA";
    edit.color_rgb = 0xFF5500;

    auto err = helix::test::apply_edit(backend, 0, edit);
    REQUIRE(err.success());
    // Klipper's answer to the box write lands through the update queue.
    helix::ui::UpdateQueue::instance().drain();

    // In-memory map carries the override.
    auto staged = CfsTestAccess::get_override(backend, 0);
    REQUIRE(staged.has_value());
    CHECK(staged->brand == "Polymaker");
    CHECK(staged->spoolman_id == 42);
    CHECK(staged->color_rgb == 0xFF5500u);

    // Moonraker DB received the AFC-shaped record via save_async.
    auto stored = mock_printer.client.mock_db_get("lane_data", "lane1");
    REQUIRE(!stored.is_null());
    CHECK(stored["vendor_name"] == "Polymaker");
    CHECK(stored["spool_id"] == 42);
    CHECK(stored["material"] == "PLA");
    CHECK(stored["color"] == "#FF5500");

    // Legacy namespace NOT touched — CFS does not write there.
    CHECK(mock_printer.client.mock_db_get("helix-screen", "cfs_slot_overrides").is_null());
}

TEST_CASE("CFS clear_slot_override drops the Spoolman link and pressure advance",
          "[ams][cfs][filament_slot_override][lane_pa][1625]") {
    CfsTmpCacheDir tmp("clear_spoolman_link");
    MockPrinter mock_printer;
    auto& api = mock_printer.api;

    helix::test::RegisteredWired<AmsBackendCfs> backend_reg(&api);
    auto& backend = *backend_reg;
    auto store = std::make_unique<helix::ams::FilamentSlotOverrideStore>(&api, "cfs");
    CfsTestAccess::inject_override_store(backend, std::move(store));

    json box = make_single_unit_box({"101001", "101001", "101001", "101001"},
                                    {"0FF5500", "0FFFFFF", "00A2989", "0C12E1F"});
    backend.fire_status(make_cfs_notification(box));
    REQUIRE(CfsTestAccess::seed_live_spoolman_link(backend, 0, 42, 77, 3));
    REQUIRE(CfsTestAccess::seed_live_pressure_advance(backend, 0, 0.045f));
    const SlotInfo before = backend.get_slot_info(0);
    REQUIRE(before.spoolman_filament_id == 77);
    REQUIRE(before.pressure_advance.has_value());
    REQUIRE_FALSE(before.brand.empty());

    backend.clear_slot_override(0);

    const auto info = backend.get_slot_info(0);
    CHECK(info.spoolman_id == 0);
    CHECK(info.spoolman_vendor_id == 0);
    CHECK(info.spoolman_filament_id == 0);
    CHECK(info.spool_name.empty());
    CHECK_FALSE(info.pressure_advance.has_value());
    CHECK_FALSE(info.pressure_advance_nozzle_mm.has_value());
    CHECK(info.pressure_advance_source.empty());
    // What the tag said stays.
    CHECK(info.brand == before.brand);
    CHECK(info.color_name == before.color_name);
    CHECK(info.total_weight_g == before.total_weight_g);
}

TEST_CASE("CFS a first or blank tag reading keeps the override",
          "[ams][cfs][filament_slot_override]") {
    struct Row {
        const char* name;
        std::vector<std::pair<const char*, const char*>> slot0; // code, color per frame
        const char* baseline;
    };
    const Row row = GENERATE(
        Row{"first observation", {{"999001", "0123456"}, {"999001", "0123456"}}, "999001|0123456"},
        Row{"a blank reading does not move the baseline",
            {{"101001", "0FF5500"}, {"-1", "-1"}, {"101001", "0FF5500"}},
            "101001|0FF5500"});
    INFO(row.name);

    CfsTmpCacheDir tmp("uid_keeps_override");
    MockPrinter mock_printer;
    auto& api = mock_printer.api;
    helix::test::RegisteredWired<AmsBackendCfs> backend_reg(&api);
    auto& backend = *backend_reg;
    auto store = std::make_unique<helix::ams::FilamentSlotOverrideStore>(&api, "cfs");
    CfsTestAccess::inject_override_store(backend, std::move(store));
    mock_printer.client.mock_db_set("lane_data", "lane1",
                                    json{{"vendor", "Polymaker"}, {"spool_id", 42}});
    helix::ams::FilamentSlotOverride ovr;
    ovr.brand = "Polymaker";
    ovr.spoolman_id = 42;
    ovr.color_rgb = 0xFF5500;
    CfsTestAccess::seed_override(backend, 0, ovr);

    for (const auto& [code, color] : row.slot0) {
        backend.fire_status(make_cfs_notification(make_single_unit_box(
            {code, "101001", "101001", "101001"}, {color, "0FFFFFF", "00A2989", "0C12E1F"})));
        const auto kept = CfsTestAccess::get_override(backend, 0);
        REQUIRE(kept.has_value());
        CHECK(kept->brand == "Polymaker");
        CHECK(kept->spoolman_id == 42);
        CHECK_FALSE(mock_printer.client.mock_db_get("lane_data", "lane1").is_null());
    }
    CHECK(CfsTestAccess::last_rfid_uid(backend, 0) == row.baseline);
}

// Presence/loaded-truth fixes. The firmware `box` object's RFID-derived fields
// (color_value/material_type) latch stale data and read sentinels for untagged
// 3rd-party spools, and box.filament is a SELECTION index — not a loaded flag.

TEST_CASE("CFS loaded state follows the bay and sensor, not the selection index", "[ams][cfs]") {
    CfsTmpCacheDir tmp("presence");
    MockPrinter mock_printer;
    auto& api = mock_printer.api;
    helix::test::RegisteredWired<AmsBackendCfs> backend_reg(&api);
    auto& backend = *backend_reg;
    auto store = std::make_unique<helix::ams::FilamentSlotOverrideStore>(&api, "cfs");
    CfsTestAccess::inject_override_store(backend, std::move(store));

    json box = make_single_unit_box({"101001", "101001", "101001", "101001"},
                                    {"0000000", "0FFFFFF", "00A2989", "0C12E1F"});
    box["filament"] = 1;
    box["T1"]["filament"] = "None";
    backend.fire_status(make_cfs_notification(box));
    CHECK(backend.get_system_info().current_slot == -1);
    CHECK_FALSE(backend.get_system_info().filament_loaded);

    json loaded = box;
    loaded["T1"]["filament"] = "A";
    backend.fire_status(make_cfs_notification(loaded));
    REQUIRE(backend.get_system_info().current_slot == 0);
    backend.fire_status(make_cfs_notification(json{{"filament", 2}}));
    CHECK(backend.get_system_info().current_slot == 0);

    backend.fire_status(json{{"params", json::array({json{{"filament_switch_sensor filament_sensor",
                                                           {{"filament_detected", true}}}},
                                                     0})}});
    box["filament"] = 0;
    backend.fire_status(make_cfs_notification(box));
    CHECK(backend.get_system_info().filament_loaded);
}

TEST_CASE("CFS a box write Klipper rejects saves nothing and reports the edit",
          "[ams][cfs][filament_slot_override][firmware_writeback]") {
    helix::test::RegisteredWired<CfsRemapHelper> reg;
    auto& b = *reg;
    b.fire_status(make_cfs_notification(
        make_single_unit_box({"101001", "-1", "-1", "-1"}, {"0FF5500", "-1", "-1", "-1"})));
    b.reject = true;

    SlotInfo edit = b.get_slot_info(0);
    edit.color_rgb = 0x00FF00;
    edit.brand = "Sunlu";
    (void)b.commit_user_edit(0, b.get_slot_info(0), edit);

    // The record, if the box's own reading was mirrored into one, carries
    // none of the rejected edit.
    const auto record = CfsTestAccess::get_override(b, 0);
    CHECK((!record.has_value() || (record->brand != "Sunlu" && record->color_rgb != 0x00FF00u)));
    CHECK_FALSE(helix::ams::lane_sources(reg.lane(0)).pending.has_value());
    CHECK(b.get_slot_info(0).color_rgb == 0xFF5500u);
}
