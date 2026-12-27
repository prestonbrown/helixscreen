// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ams_backend_cfs.h"
#include "ams_backend_cfs_split_common.h"
#include "test_helpers/held_clear_test_access.h"

TEST_CASE("CFS Clear Spool writes the box's clear once",
          "[ams][cfs][filament_slot_override][firmware_writeback]") {
    helix::test::RegisteredWired<CfsRemapHelper> reg;
    auto& b = *reg;
    const auto clear_as_the_menu_does = [&b] {
        SlotInfo cleared = b.get_slot_info(0);
        cleared.material.clear();
        cleared.color_rgb = kAmsDefaultSlotColor;
        cleared.brand.clear();
        REQUIRE(b.commit_user_edit(0, b.get_slot_info(0), cleared).success());
        static_cast<helix::AmsBackend&>(b).clear_slot_override(0);
    };
    const auto count = [&b](const std::string& needle) {
        return std::count_if(b.captured.begin(), b.captured.end(), [&needle](const auto& g) {
            return g.find(needle) != std::string::npos;
        });
    };

    SECTION("stock, with a tag seated: material, colour and remaining length") {
        b.fire_status(make_cfs_notification(
            make_single_unit_box({"101001", "-1", "-1", "-1"}, {"0FF5500", "-1", "-1", "-1"})));
        clear_as_the_menu_does();
        CHECK(count("PART=material_type DATA=-1") == 1);
        CHECK(count("PART=color_value DATA=-1") == 1);
        CHECK(count("PART=remain_len DATA=-1") == 1);
    }
    SECTION("Fork") {
        b.fire_status(make_cfs_notification(make_flat_fork_box()));
        clear_as_the_menu_does();
        CHECK(count("_BOX_SLOT_CLEAR SLOT=0") == 1);
    }
    SECTION("a Clear while an edit's box write is out erases what Klipper's OK would save") {
        b.fire_status(make_cfs_notification(
            make_single_unit_box({"101001", "-1", "-1", "-1"}, {"0FF5500", "-1", "-1", "-1"})));
        b.hold = true;
        SlotInfo edit = b.get_slot_info(0);
        edit.brand = "Sunlu";
        REQUIRE(b.commit_user_edit(0, b.get_slot_info(0), edit).success());
        static_cast<helix::AmsBackend&>(b).clear_slot_override(0);
        b.held_ack();
        CHECK(CfsTestAccess::get_override(b, 0)
                  .value_or(helix::ams::FilamentSlotOverride{})
                  .brand.empty());
    }
}

TEST_CASE("CFS Fork edits write only what the slot command can carry",
          "[ams][cfs][fork][firmware_writeback][gcode_param]") {
    struct Row {
        const char* name;
        const char* box_brand;
        const char* box_name;
        const char* material;
        const char* brand;
        const char* spool_name;
        uint32_t color;
        const char* gcode; // nullptr = refused, nothing sent
    };
    const Row row =
        GENERATE(Row{"no colour keeps the box's", "Polymaker", "PolyLite", "PETG", "Polymaker",
                     "PolyLite", kAmsDefaultSlotColor,
                     "_BOX_SLOT_SET SLOT=0 MATERIAL=\"PETG\" COLOR=\"#1A1A1A\" BRAND=\"Polymaker\" "
                     "NAME=\"PolyLite\" SPOOLMAN_ID=-1"},
                 Row{"unsendable material", "Polymaker", "PolyLite", "PLA #2", "Polymaker",
                     "PolyLite", 0x00FF00, nullptr},
                 Row{"a brand Klipper would cut short goes out empty", "None", "None", "PLA",
                     "Red #1", "Ocean Blue", 0x1A1A1A,
                     "_BOX_SLOT_SET SLOT=0 MATERIAL=\"PLA\" COLOR=\"#1A1A1A\" BRAND=\"\" "
                     "NAME=\"Ocean Blue\" SPOOLMAN_ID=-1"});
    INFO(row.name);

    helix::test::RegisteredWired<CfsRemapHelper> reg;
    auto& b = *reg;
    b.fire_status(
        make_cfs_notification(make_flat_box("PLA", row.box_brand, row.box_name, "#1A1A1A")));

    SlotInfo edit = b.get_slot_info(0);
    edit.material = row.material;
    edit.brand = row.brand;
    edit.spool_name = row.spool_name;
    edit.color_rgb = row.color;
    const auto err = b.commit_user_edit(0, b.get_slot_info(0), edit);

    if (!row.gcode) {
        CHECK(err.result == AmsResult::COMMAND_FAILED);
        CHECK(err.user_msg == AmsErrorHelper::material_not_sendable(edit.material, false).user_msg);
        CHECK(err.user_msg != AmsErrorHelper::material_not_sendable(edit.material, true).user_msg);
        CHECK_FALSE(err.partially_applied);
        CHECK(b.captured.empty());
        CHECK_FALSE(helix::ams::lane_sources(b.lane_id(0)).pending.has_value());
        CHECK(b.get_slot_info(0).material == "PLA");
        CHECK(b.get_slot_info(0).color_rgb == 0x1A1A1Au);
        return;
    }
    REQUIRE(err.success());
    CHECK(b.captured == std::vector<std::string>{row.gcode});
    const auto record = CfsTestAccess::get_override(b, 0);
    REQUIRE(record.has_value());
    CHECK(record->brand == row.brand);
}

TEST_CASE("CFS: unlinking a bay with no material writes the box only what else changed",
          "[ams][cfs][fork][firmware_writeback][live_save]") {
    const bool fork = GENERATE(true, false);
    CAPTURE(fork);
    helix::test::RegisteredWired<CfsRemapHelper> reg;
    auto& b = *reg;
    b.fire_status(make_cfs_notification(
        fork ? make_flat_box("", "", "", "#1A1A1A")
             : make_single_unit_box({"-1", "101001", "101001", "101001"},
                                    {"01A1A1A", "0FFFFFF", "00A2989", "0C12E1F"})));
    // Linked in the lane record, which is where a bay with no material keeps it.
    helix::ams::FilamentSlotOverride linked;
    linked.spoolman_id = 42;
    CfsTestAccess::seed_override(b, 0, linked);
    b.fire_status(make_cfs_notification(
        fork ? make_flat_box("", "", "", "#1A1A1A")
             : make_single_unit_box({"-1", "101001", "101001", "101001"},
                                    {"01A1A1A", "0FFFFFF", "00A2989", "0C12E1F"})));
    const SlotInfo before = b.get_slot_info(0);
    REQUIRE(before.spoolman_id == 42);
    REQUIRE(before.material.empty());
    b.captured.clear();

    SlotInfo after = before;
    after.clear_spoolman_link();
    SECTION("the link alone") {
        REQUIRE(b.commit_user_edit(0, before, after).success());
        helix::ui::UpdateQueue::instance().drain();
        CHECK(b.captured.empty());
        CHECK(b.get_slot_info(0).spoolman_id == 0);
        CHECK(b.get_slot_info(0).color_rgb == before.color_rgb);
        const auto record = CfsTestAccess::get_override(b, 0);
        CHECK((!record || record->spoolman_id == 0));
    }
    SECTION("with what is there instead") {
        after.material = "PETG";
        after.color_rgb = 0x00FF00;
        REQUIRE(b.commit_user_edit(0, before, after).success());
        CHECK_FALSE(b.captured.empty());
    }
}

TEST_CASE("CFS the user's material and brand stand over what the box restates",
          "[ams][cfs][filament_slot_override][firmware_writeback][2048]") {
    struct Row {
        const char* name;
        const char* code; // bay A before the edit
        const char* color;
        const char* vender;
        const char* material; // what the user sets
        const char* brand;
        uint32_t rgb;
        const char* code_after; // what the box restates
        const char* color_after;
    };
    const Row row = GENERATE(Row{"no code for the material", "101001", "0FF5500", nullptr,
                                 "Unobtanium", "ACME", 0xFF5500, "101001", "0FF5500"},
                             Row{"generic code restated", "-1", "-1", nullptr, "PLA", "Sunlu",
                                 0x00FF00, "000001", "000FF00"},
                             Row{"vender reads unknown", "-1", "0FFFFFF", "unknown", "", "Anycubic",
                                 0xFF0000, "-1", "0FF0000"},
                             Row{"vender reads a raw tag UID", "-1", "0FFFFFF", "04A1B2C3", "",
                                 "Anycubic", 0xFF0000, "-1", "0FF0000"});
    INFO(row.name);

    helix::test::RegisteredWired<CfsRemapHelper> reg;
    auto& b = *reg;
    json box = make_single_unit_box({row.code, "-1", "-1", "-1"}, {row.color, "-1", "-1", "-1"});
    if (row.vender) {
        box["T1"]["vender"][0] = row.vender;
    }
    b.fire_status(make_cfs_notification(box));
    // A bay with neither a code nor a colour reads empty.
    if (std::string_view(row.color) != "-1") {
        REQUIRE(b.get_slot_info(0).status != SlotStatus::EMPTY);
    }

    SlotInfo edit = b.get_slot_info(0);
    edit.material = row.material;
    edit.brand = row.brand;
    edit.color_rgb = row.rgb;
    edit.nozzle_temp_min = 226; // a product's own, not any material's default
    edit.nozzle_temp_max = 236;
    edit.bed_temp = 71;
    REQUIRE(b.commit_user_edit(0, b.get_slot_info(0), edit).success());
    // The box is handed the generic code it restates below.
    if (std::string_view(row.code_after) == "000001") {
        REQUIRE(b.captured[0].find("PART=material_type DATA=000001") != std::string::npos);
    }
    const auto record = CfsTestAccess::get_override(b, 0);
    REQUIRE(record.has_value());
    helix::test::file_override_as_lane_records(b, 0, *record);

    box["T1"]["material_type"][0] = row.code_after;
    box["T1"]["color_value"][0] = row.color_after;
    b.fire_status(make_cfs_notification(box));
    CHECK(b.get_slot_info(0).brand == row.brand);
    CHECK(b.get_slot_info(0).color_rgb == row.rgb);
    CHECK(b.get_slot_info(0).nozzle_print_temp() == 231);
    CHECK(b.get_slot_info(0).bed_temp == 71);
    if (*row.material) {
        CHECK(b.get_slot_info(0).material == row.material);
        CHECK_FALSE(helix::ams::lane_sources(reg.lane(0)).pending.has_value());
    }
}

TEST_CASE("CFS bypass declaration lives in Moonraker beside the lane records",
          "[ams][cfs][bypass][filament_slot_override]") {
    CfsOverrideRig rig("cfs_bypass_declared_key");
    CfsTestAccess::mark_running(*rig.backend);
    rig.poll(make_single_unit_box({"-1", "-1", "-1", "-1"}, {"-1", "-1", "-1", "-1"}));
    rig.backend->refresh_lane_records();
    helix::ui::UpdateQueue::instance().drain();
    REQUIRE_FALSE(rig.backend->is_bypass_active());
    // A missing key is written once as false, so later polls find it: Moonraker
    // logs each get of a missing key as a request error.
    REQUIRE(rig.client.mock_db_get("helix-screen", "cfs_bypass_declared") == false);

    SECTION("enable writes the key and disable writes it false") {
        REQUIRE(rig.backend->enable_bypass().success());
        CHECK(rig.client.mock_db_get("helix-screen", "cfs_bypass_declared") == true);
        // Nothing of the declaration's lands among the lane records.
        CHECK(rig.client.mock_db_get("lane_data", "helix_bypass_declared").is_null());
        REQUIRE(rig.backend->disable_bypass().success());
        CHECK(rig.client.mock_db_get("helix-screen", "cfs_bypass_declared") == false);
    }

    SECTION("a refused write stops holding off later reads") {
        rig.client.fail_next("server.database.post_item");
        REQUIRE(rig.backend->enable_bypass().success());
        helix::ui::UpdateQueue::instance().drain();
        rig.backend->refresh_lane_records();
        helix::ui::UpdateQueue::instance().drain();
        CHECK_FALSE(rig.backend->is_bypass_active());
    }

    SECTION("a loaded bay or a lane load withdraws the stored declaration") {
        REQUIRE(rig.backend->enable_bypass().success());
        REQUIRE(rig.client.mock_db_get("helix-screen", "cfs_bypass_declared") == true);
        SECTION("a bay loaded") {
            json box =
                make_single_unit_box({"101001", "-1", "-1", "-1"}, {"01A1A1A", "-1", "-1", "-1"});
            box["T1"]["filament"] = "A";
            rig.poll(box);
        }
        SECTION("a lane load") {
            REQUIRE(rig.backend->load_filament(0).success());
        }
        CHECK(rig.client.mock_db_get("helix-screen", "cfs_bypass_declared") == false);
    }

    SECTION("another client's declaration is picked up by the poll") {
        rig.client.mock_db_set("helix-screen", "cfs_bypass_declared", true);
        rig.backend->refresh_lane_records();
        helix::ui::UpdateQueue::instance().drain();
        CHECK(rig.backend->is_bypass_active());

        // And its withdrawal, which a build that deletes the key makes too.
        rig.client.mock_db()["helix-screen"].erase("cfs_bypass_declared");
        rig.backend->refresh_lane_records();
        helix::ui::UpdateQueue::instance().drain();
        CHECK_FALSE(rig.backend->is_bypass_active());
        CHECK(rig.client.mock_db_get("helix-screen", "cfs_bypass_declared") == false);
    }

    SECTION("a missing key never overwrites this client's pending declaration") {
        // A read of the seeded key first, so a missing one would be seeded again.
        rig.backend->refresh_lane_records();
        helix::ui::UpdateQueue::instance().drain();
        rig.client.mock_db()["helix-screen"].erase("cfs_bypass_declared");
        rig.client.defer_next("server.database.post_item");
        REQUIRE(rig.backend->enable_bypass().success());
        rig.backend->refresh_lane_records();
        helix::ui::UpdateQueue::instance().drain();
        // Nothing written over the declaration still on its way.
        CHECK(rig.client.mock_db_get("helix-screen", "cfs_bypass_declared").is_null());
        rig.client.fire_deferred("server.database.post_item");
        CHECK(rig.client.mock_db_get("helix-screen", "cfs_bypass_declared") == true);
        CHECK(rig.backend->is_bypass_active());
    }

    SECTION("a read older than our own write does not flip the toggle back") {
        REQUIRE(rig.backend->enable_bypass().success());
        CHECK_FALSE(CfsTestAccess::adopt_bypass_declaration(*rig.backend, false));
        CHECK(rig.backend->is_bypass_active());

        // The read that returns the write confirms it; after that a read
        // without the key is another client's withdrawal.
        CfsTestAccess::adopt_bypass_declaration(*rig.backend, true);
        CfsTestAccess::adopt_bypass_declaration(*rig.backend, false);
        CHECK_FALSE(rig.backend->is_bypass_active());
    }

    SECTION("a read issued after this client's write was acked adopts what the key holds") {
        REQUIRE(rig.backend->enable_bypass().success());
        helix::ui::UpdateQueue::instance().drain();
        REQUIRE(rig.backend->is_bypass_active());
        // Another screen's write lands after ours: the key now says false.
        rig.client.mock_db_set("helix-screen", "cfs_bypass_declared", false);
        rig.backend->refresh_lane_records();
        helix::ui::UpdateQueue::instance().drain();
        CHECK_FALSE(rig.backend->is_bypass_active());
    }
}

TEST_CASE("CFS two edits in one poll window survive their echoes, then a swap clears",
          "[ams][cfs][flat][filament_slot_override][firmware_writeback]") {
    struct Frame {
        const char* material; // stock: material code
        const char* brand;
        const char* name;
        const char* color;
    };
    struct Row {
        const char* name;
        bool flat;
        bool record_first; // the edit record lands before either echo is polled
        Frame before;
        Frame edit1; // material nullptr = edit only the colour
        Frame edit2;
        uint32_t rgb1, rgb2;
        Frame echo1, echo2;
        const char* fingerprint;
        Frame swap;
    };
    const Frame stock = {"101001", "", "", "0FF5500"};
    const Frame stock_swap = {"102001", "", "", "000FF00"};
    const Frame flat = {"PLA", "Polymaker", "PolyLite Orange", "#FF5500"};
    const Frame asa = {"ASA-CF", "Polymaker", "PolyLite ASA", "#1A1A1A"};
    const Frame petg = {"PETG", "Bambu", "Basic Green", "#2B2B2B"};
    const Frame flat_swap = {"ABS", "Prusa", "Prusa Orange", "#FF8800"};
    const Frame code_only = {"ASA-CF", "", "", ""};
    const Frame color_only = {nullptr, "", "", ""};
    const Row row = GENERATE_REF(Row{"stock",
                                     false,
                                     false,
                                     stock,
                                     code_only,
                                     code_only,
                                     0x1A1A1A,
                                     0x2B2B2B,
                                     {"000033", "", "", "01A1A1A"},
                                     {"000033", "", "", "02B2B2B"},
                                     "000033|02B2B2B",
                                     stock_swap},
                                 Row{"stock, record first",
                                     false,
                                     true,
                                     stock,
                                     color_only,
                                     color_only,
                                     0x1A1A1A,
                                     0x2B2B2B,
                                     {"101001", "", "", "01A1A1A"},
                                     {"101001", "", "", "02B2B2B"},
                                     "101001|02B2B2B",
                                     stock_swap},
                                 Row{"flat", true, false, flat, asa, petg, 0x1A1A1A, 0x2B2B2B, asa,
                                     petg, "PETG|2B2B2B", flat_swap},
                                 Row{"flat, record first", true, true, flat, asa, petg, 0x1A1A1A,
                                     0x2B2B2B, asa, petg, "PETG|2B2B2B", flat_swap});
    INFO(row.name);

    CfsOverrideRig rig("cfs_two_edits");
    auto box = [&](const Frame& f) {
        return row.flat ? make_flat_box(f.material, f.brand, f.name, f.color)
                        : make_single_unit_box({f.material, "101001", "101001", "101001"},
                                               {f.color, "0FFFFFF", "00A2989", "0C12E1F"});
    };
    auto edit = [&](const Frame& f, uint32_t rgb) {
        SlotInfo info = f.material ? SlotInfo{} : rig.backend->get_slot_info(0);
        if (f.material) {
            info.material = f.material;
            info.brand = f.brand;
            info.spool_name = f.name;
        }
        info.color_rgb = rgb;
        helix::test::edit_slot_as_user(*rig.backend, 0, info);
    };
    auto kept = [&] { return CfsTestAccess::get_override(*rig.backend, 0); };

    rig.poll(box(row.before));
    edit(row.edit1, row.rgb1);
    edit(row.edit2, row.rgb2);
    REQUIRE(kept().has_value());
    CHECK(kept()->color_rgb == row.rgb2);

    if (row.record_first) {
        rig.record_lands();
        REQUIRE_FALSE(helix::ams::lane_sources(rig.backend->lane_id(0)).pending.has_value());
    } else {
        rig.poll(box(row.before));
        REQUIRE(kept().has_value());
    }
    rig.poll(box(row.echo1));
    REQUIRE(kept().has_value());
    rig.record_lands();
    rig.poll(box(row.echo2));
    REQUIRE(kept().has_value());
    CHECK(kept()->color_rgb == row.rgb2);
    CHECK(rig.backend->get_slot_info(0).color_rgb == row.rgb2);
    if (row.flat) {
        CHECK(kept()->material == "PETG");
        CHECK(rig.backend->get_slot_info(0).material == "PETG");
    }
    CHECK(CfsTestAccess::last_rfid_uid(*rig.backend, 0) == row.fingerprint);

    rig.poll(box(row.swap));
    helix::HeldClearTestAccess::pass_delay(*rig.backend);
    CHECK_FALSE(kept().has_value());
}

TEST_CASE("CFS a changed spool clears the override, the same spool keeps it",
          "[ams][cfs][flat][filament_slot_override]") {
    struct Frame {
        bool flat;
        const char* material; // stock: material code
        const char* color;
        const char* fingerprint;
        bool kept;
        // Another screen's edit causes the frame: its record is stored first, and read or not.
        enum { Here, Elsewhere, ElsewhereRead } edited = Here;
    };
    struct Row {
        const char* name;
        const char* stored; // fingerprint the record carries at startup; "" = none
        std::vector<Frame> frames;
    };
    const Frame pla{true, "PLA", "#FF5500", "PLA|FF5500", true};
    const Frame petg_swap{true, "PETG", "#00FF00", "PETG|00FF00", false};
    const Frame pla_swap{true, "PLA", "#FF5500", "PLA|FF5500", false};
    const Frame stock{false, "101001", "0FF5500", "101001|0FF5500", true};
    const Row row = GENERATE_REF(
        Row{"flat swap", "", {pla, pla, petg_swap}},
        Row{"a bay with no identity is no signal",
            "",
            {pla, {true, "None", "None", "PLA|FF5500", true}, pla}},
        Row{"a stock bay with no identity is no signal",
            "",
            {stock, {false, "-1", "-1", "101001|0FF5500", true}, stock}},
        Row{"stock to flat", "", {stock, pla, petg_swap}},
        Row{"flat to stock",
            "",
            {pla, stock, {false, "102001", "000FF00", "102001|000FF00", false}}},
        Row{"colour change stock to flat",
            "",
            {stock, {true, "PLA", "#00FF00", "PLA|00FF00", false}}},
        Row{"colour change flat to stock",
            "",
            {pla, {false, "101001", "000FF00", "101001|000FF00", false}}},
        Row{"a reading either schema could spell",
            "",
            {pla, {false, "unknown", "-1", "unknown|", false}}},
        Row{"edited on another screen",
            "",
            {pla, {true, "PETG", "#00FF00", "PETG|00FF00", true, Frame::Elsewhere}, pla_swap}},
        Row{"edited on another screen, its record read before the box says so",
            "",
            {pla, {true, "PETG", "#00FF00", "PETG|00FF00", true, Frame::ElsewhereRead}, pla_swap}},
        Row{"swapped while the app was down", "PLA|FF5500", {petg_swap}},
        Row{"same spool across a restart", "PLA|FF5500", {pla}},
        Row{"no stored fingerprint is a first observation",
            "",
            {{true, "PETG", "#00FF00", "PETG|00FF00", true}}},
        Row{"stored in the other schema is no baseline", "101001|0FF5500", {pla, petg_swap}});
    INFO(row.name);

    MockPrinter mock_printer;
    helix::ams::FilamentSlotOverride saved;
    saved.brand = "Polymaker";
    saved.spoolman_id = 42;
    saved.material = "PLA";
    saved.color_rgb = 0xFF5500;
    saved.color_set = true;
    saved.fingerprint = row.stored;
    mock_printer.client.mock_db_set("lane_data", "lane1",
                                    helix::ams::to_lane_data_record(0, saved));
    helix::test::RegisteredWired<AmsBackendCfs> session(&mock_printer.api);
    REQUIRE(CfsTestAccess::get_override(*session, 0).has_value());

    const auto poll = [&](const Frame& f) {
        session->fire_status(make_cfs_notification(
            f.flat ? make_flat_box(f.material, "Polymaker", "PolyLite", f.color)
                   : make_single_unit_box({f.material, "101001", "101001", "101001"},
                                          {f.color, "0FFFFFF", "00A2989", "0C12E1F"})));
        helix::ui::UpdateQueue::instance().drain_until_empty();
    };
    for (const auto& f : row.frames) {
        INFO(f.fingerprint);
        if (f.edited != Frame::Here) {
            auto theirs = saved;
            theirs.material = f.material;
            theirs.color_rgb = 0x00FF00;
            theirs.fingerprint = f.fingerprint;
            mock_printer.client.mock_db_set("lane_data", "lane1",
                                            helix::ams::to_lane_data_record(0, theirs));
            if (f.edited == Frame::ElsewhereRead) {
                session->request_resync();
                helix::ui::UpdateQueue::instance().drain_until_empty();
            }
        }
        poll(f);
        helix::HeldClearTestAccess::pass_delay(*session);
        CHECK(CfsTestAccess::last_rfid_uid(*session, 0) == f.fingerprint);
        const auto record = mock_printer.client.mock_db_get("lane_data", "lane1");
        CHECK(CfsTestAccess::get_override(*session, 0).has_value() == f.kept);
        REQUIRE(record.is_null() != f.kept);
        if (f.kept) {
            CHECK(CfsTestAccess::get_override(*session, 0)->brand == "Polymaker");
            CHECK(CfsTestAccess::get_override(*session, 0)->spoolman_id == 42);
            CHECK(record.value("helix_fingerprint", "") == f.fingerprint);
        }
    }
    if (const Frame& last = row.frames.back(); last.material == std::string("PETG") && !last.kept) {
        // The next poll publishes the new spool as the box states it, unlinked.
        poll(last);
        const auto record = mock_printer.client.mock_db_get("lane_data", "lane1");
        CHECK(record.value("color", "") == "#00FF00");
        CHECK(record.at("spool_id").is_null());
    }
}

TEST_CASE_METHOD(LVGLTestFixture, "CFS a changed reading keeps the record another screen rewrites",
                 "[ams][cfs][flat][filament_slot_override]") {
    MockPrinter mock_printer;
    helix::ams::FilamentSlotOverride saved;
    saved.brand = "Elegoo";
    saved.material = "ASA";
    saved.catalog_id = "elegoo-asa";
    saved.remaining_weight_g = 745.0f;
    saved.color_rgb = 0x111111;
    saved.color_set = true;
    const auto store = [&](const helix::ams::FilamentSlotOverride& record) {
        mock_printer.client.mock_db_set("lane_data", "lane1",
                                        helix::ams::to_lane_data_record(0, record));
    };
    const auto stored = [&] { return mock_printer.client.mock_db_get("lane_data", "lane1"); };
    store(saved);
    helix::test::RegisteredWired<helix::test::SyncCfs> session(&mock_printer.api);
    const auto poll = [&](const char* color) {
        session->fire_status(
            make_cfs_notification(make_flat_box("ASA", "Elegoo", "Elegoo ASA", color)));
        helix::ui::UpdateQueue::instance().drain_until_empty();
    };
    const auto edit_color = [&](uint32_t rgb) {
        SlotInfo info = session->get_slot_info(0);
        info.color_rgb = rgb;
        helix::test::edit_slot_as_user(*session, 0, info);
        helix::ui::UpdateQueue::instance().drain_until_empty();
        CHECK(stored().value("helix_catalog_id", "") == "elegoo-asa");
        CHECK(stored().value("remaining_weight_g", 0.0f) == 745.0f);
        CHECK(stored().value("color", "") == "#00AA00");
    };

    poll("#111111");
    const auto before = stored();
    poll("#2266CC");
    poll("#2266CC");
    CHECK(stored() == before);
    REQUIRE(helix::HeldClearTestAccess::timer(*session) != nullptr);

    SECTION("edited there: an edit here afterwards keeps the product and the weight") {
        saved.color_rgb = 0x2266CC;
        store(saved);
        helix::HeldClearTestAccess::pass_delay(*session);
        CHECK(session->get_slot_info(0).color_rgb == 0x2266CC);
        edit_color(0x00AA00);
    }
    SECTION("an edit here before the other record is read keeps them too") {
        edit_color(0x00AA00);
        poll("#00AA00");
        helix::HeldClearTestAccess::pass_delay(*session);
        CHECK(stored().value("helix_catalog_id", "") == "elegoo-asa");
    }
    SECTION("no edit there: a read after the delay, not one before it, clears the old spool") {
        session->request_resync();
        helix::ui::UpdateQueue::instance().drain_until_empty();
        CHECK(stored() == before);
        helix::HeldClearTestAccess::pass_delay(*session);
        CHECK(stored().is_null());
        CHECK_FALSE(CfsTestAccess::get_override(*session, 0).has_value());
        CHECK(session->get_slot_info(0).color_rgb == 0x2266CC);
        CHECK(session->get_slot_info(0).catalog_id.empty());
    }
}

TEST_CASE("CFS fingerprint shape names its schema only when unambiguous",
          "[ams][cfs][filament_slot_override]") {
    using helix::printer::CfsSchema;
    struct Row {
        const char* fingerprint;
        std::optional<CfsSchema> schema;
    };
    for (const Row& row :
         {Row{"101001|0FF5500", CfsSchema::Stock}, Row{"unknown|01A1A1A", CfsSchema::Stock},
          Row{"|0FF5500", CfsSchema::Stock}, Row{"101001|", CfsSchema::Stock},
          Row{"101001|FF0000", CfsSchema::Flat}, Row{"123|FF0000", CfsSchema::Flat},
          Row{"PLA|FF5500", CfsSchema::Flat}, Row{"|FF5500", CfsSchema::Flat},
          Row{"PLA|", std::nullopt}, Row{"unknown|", std::nullopt}, Row{"", std::nullopt},
          Row{"PLA", std::nullopt}, Row{"PLA|eSUN|Black PLA|111111", std::nullopt}}) {
        INFO(row.fingerprint);
        CHECK(AmsBackendCfs::fingerprint_schema(row.fingerprint) == row.schema);
    }
}

// Presence: `remain_len` LATCHES after a tagged spool is pulled, so it cannot
// be an unconditional presence signal. It exists only to cover UNTAGGED spools,
// which report no RFID payload at all — see parse_box_status.

TEST_CASE("CFS clears the stale lane_data record when a tagged spool is removed",
          "[ams][cfs][presence][filament_slot_override]") {
    CfsOverrideRig rig("cfs_removal_clears");
    auto box = [](const char* vender_d) {
        return make_unit_box_explicit({"unknown", "unknown", "101001", "101001"},
                                      {"0FFFFFF", "01A1A1A", "01A1A1A", "0C12E1F"},
                                      {"unknown", "unknown", "unknown", vender_d},
                                      {"100", "0", "46", "50"});
    };
    rig.poll(box("unknown"));
    REQUIRE(rig.backend->get_slot_info(3).status == SlotStatus::AVAILABLE);
    REQUIRE(!rig.client.mock_db_get("lane_data", "lane4").is_null());

    // Stays gone across polls: the stale override must not promote the bay back.
    for (int i = 0; i < 3; ++i) {
        rig.poll(box("none"));
        CHECK(rig.backend->get_slot_info(3).status == SlotStatus::EMPTY);
        CHECK_FALSE(CfsTestAccess::get_override(*rig.backend, 3).has_value());
        CHECK(rig.client.mock_db_get("lane_data", "lane4").is_null());
    }
    CHECK_FALSE(rig.client.mock_db_get("lane_data", "lane3").is_null());
}

TEST_CASE("CFS repoll re-lands a linked spool's filament definition id on the lane",
          "[ams][cfs][filament_slot_override][1632]") {
    CfsOverrideRig rig("cfs_filament_id_repaint");

    rig.poll(make_runout_seated_box(/*useup=*/0, /*active=*/"D"));
    link_lane_four_to_spool_137(*rig.backend);
    REQUIRE(rig.backend->get_slot_info(3).spoolman_filament_id == 99);

    // Every poll replaces the parsed units wholesale, wiping every
    // firmware-sourced field off the live slot. The convergence repaint must
    // put the linked spool's filament definition id back beside its spool id.
    for (int i = 0; i < 2; ++i) {
        rig.poll(make_runout_seated_box(/*useup=*/0, /*active=*/"D"));
        const auto info = rig.backend->get_slot_info(3);
        CHECK(info.spoolman_id == 137);
        CHECK(info.spoolman_filament_id == 99);
    }
}

TEST_CASE("CFS only a runout seen on the feeding lane strips its Spoolman link, once",
          "[ams][cfs][filament_slot_override][1390]") {
    struct Row {
        const char* name;
        int first_useup, useup;
        const char* active;       // while the runout is latched
        const char* active_after; // once the bay is empty
        bool strips;
    };
    const Row row = GENERATE(Row{"no runout", 0, 0, "D", "None", false},
                             Row{"latch already set when first seen", 1, 1, "D", "None", false},
                             Row{"runout on another lane", 0, 1, "B", "B", false},
                             Row{"runout on this lane", 0, 1, "D", "None", true});
    INFO(row.name);

    CfsOverrideRig rig("cfs_runout_link");
    auto lane4 = [&] { return CfsTestAccess::get_override(*rig.backend, 3); };
    rig.poll(make_runout_seated_box(row.first_useup, row.active));
    link_lane_four_to_spool_137(*rig.backend);
    rig.poll(make_runout_seated_box(row.useup, row.active));
    rig.poll(make_runout_removed_box(row.useup, row.active_after));

    REQUIRE(lane4().has_value());
    CHECK(lane4()->spoolman_id == (row.strips ? 0 : 137));
    CHECK(rig.backend->get_slot_info(3).spoolman_id == (row.strips ? 0 : 137));
    if (!row.strips) {
        CHECK(lane4()->spoolman_vendor_id == 21);
        CHECK(rig.client.mock_db_get("lane_data", "lane4").value("spool_id", 0) == 137);
        return;
    }
    // A link made after the strip survives the rest of that runout and a clean pull.
    link_lane_four_to_spool_137(*rig.backend);
    rig.poll(make_runout_removed_box(1, "None"));
    CHECK(lane4()->spoolman_id == 137);
    rig.poll(make_runout_seated_box(0, "D"));
    rig.poll(make_runout_removed_box(0, "None"));
    CHECK(lane4()->spoolman_id == 137);
}

TEST_CASE("CFS: a labeled spool reads present while seated and empty once pulled",
          "[ams][cfs][presence][filament_slot_override]") {
    // Vender-sentinel firmware reports no vender at all: the box groups the
    // labeled material and states a code, and only remain_len says it is there.
    const bool sentinel = GENERATE(false, true);
    CAPTURE(sentinel);

    auto box = [&](const char* code, bool seated) {
        const char* vender = !sentinel && seated ? "unknown" : "none";
        const char* length = !sentinel ? "100" : seated ? "46" : "-1";
        json b = make_unit_box_explicit(
            {code, "-1", "-1", "-1"}, {sentinel ? "-1" : "0FFFFFF", "-1", "-1", "-1"},
            {vender, "none", "none", "none"}, {length, "-1", "-1", "-1"});
        if (sentinel) {
            b["same_material"] =
                json::array({json::array({"101001", "0FF0000", json::array({"T1A"}), "ASA-GF"})});
        }
        return b;
    };
    CfsOverrideRig rig("cfs_labeled_presence");
    rig.poll(box(sentinel ? "-1" : "101001", true));
    REQUIRE(rig.backend->get_slot_info(0).status == SlotStatus::AVAILABLE);

    SlotInfo edit;
    edit.material = "ASA-GF";
    edit.spool_name = "Black ASA-GF";
    edit.color_rgb = 0x000000;
    helix::test::edit_slot_as_user(*rig.backend, 0, edit);
    for (int i = 0; i < 3; ++i) {
        rig.poll(box("101001", true));
        CHECK(rig.backend->get_slot_info(0).status == SlotStatus::AVAILABLE);
        CHECK(rig.backend->get_slot_info(0).material == "ASA-GF");
    }
    CHECK(rig.backend->get_slot_info(1).status == SlotStatus::EMPTY);

    rig.poll(box("101001", false));
    CHECK(rig.backend->get_slot_info(0).status == SlotStatus::EMPTY);
    const auto kept = CfsTestAccess::get_override(*rig.backend, 0);
    REQUIRE(kept.has_value());
    CHECK(kept->material == "ASA-GF");
}

TEST_CASE("CFS probes RFID on a bay insert, without feeding filament",
          "[ams][cfs][presence][probe_on_insert]") {
    // Each letter seats a tag in that bay; a latched material_type ('c') is not
    // presence. The command of the last poll is checked.
    struct Row {
        const char* name;
        std::vector<const char*> polls;
        const char* probe; // nullptr = none
    };
    const Row row =
        GENERATE(Row{"first sighting seeds occupancy", {"A"}, nullptr},
                 Row{"steady state", {"A", "A"}, nullptr},
                 Row{"one bay inserted", {"A", "AB"}, "BOX_INFO_REFRESH ADDR=1 NUM=2"},
                 Row{"a latched material does not suppress it",
                     {"A", "AC"},
                     "BOX_INFO_REFRESH ADDR=1 NUM=4"},
                 Row{"two bays share one command", {"A", "ABC"}, "BOX_INFO_REFRESH ADDR=1 NUM=6"},
                 Row{"removal re-arms", {"A", "AB", "A", "AB"}, "BOX_INFO_REFRESH ADDR=1 NUM=2"});
    INFO(row.name);

    helix::test::StartedBackend<CfsRemapHelper> backend;
    for (const char* seated : row.polls) {
        std::vector<std::string> codes, colors, venders;
        for (int bay = 0; bay < 3; ++bay) {
            const bool in =
                std::string(seated).find(static_cast<char>('A' + bay)) != std::string::npos;
            codes.push_back(bay == 0 ? "101001" : in ? "unknown" : "-1");
            colors.push_back(bay == 0 ? "0FFFFFF" : in ? "0000000" : "-1");
            venders.push_back(in ? "unknown" : "none");
        }
        backend.captured.clear();
        backend.fire_status(make_cfs_notification(make_unit_box_explicit(
            {codes[0], codes[1], codes[2], "-1"}, {colors[0], colors[1], colors[2], "-1"},
            {venders[0], venders[1], venders[2], "none"}, {"100", "-1", "-1", "-1"})));
        helix::ui::UpdateQueue::instance().drain();
    }
    CHECK(backend.captured ==
          (row.probe ? std::vector<std::string>{row.probe} : std::vector<std::string>{}));
}
