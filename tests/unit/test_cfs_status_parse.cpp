// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../test_helpers/cfs_box_fixtures.h"
#include "cfs_status_parse.h"

#include <string>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using json = nlohmann::json;
using namespace helix;
using helix::printer::CfsMaterialDb;
using helix::test::make_cfs_status_json;
using helix::test::make_unit_box_explicit;

TEST_CASE("CFS status parse classifies a box frame by the keys it carries", "[cfs][status_parse]") {
    const auto bare = cfs::classify_box_frame(json{{"measuring_wheel", 3}});
    CHECK_FALSE(bare.has_top_level);
    CHECK_FALSE(bare.has_unit_data);

    const auto top = cfs::classify_box_frame(json{{"map", json::object()}});
    CHECK(top.has_top_level);
    CHECK_FALSE(top.has_unit_data);

    // The box resends the auto-refill bit alone when it changes.
    const auto refill = cfs::classify_box_frame(json{{"auto_refill", 0}});
    CHECK(refill.has_top_level);
    CHECK_FALSE(refill.has_unit_data);

    // The box's own bus state changes alone when a scan settles.
    const auto bus = cfs::classify_box_frame(json{{"state", "disconnect"}});
    CHECK(bus.has_top_level);
    CHECK_FALSE(bus.has_unit_data);

    const auto unit = cfs::classify_box_frame(json{{"T3", json::object()}});
    CHECK_FALSE(unit.has_top_level);
    CHECK(unit.has_unit_data);
}

TEST_CASE("CFS status parse reads the sibling objects only when present", "[cfs][status_parse]") {
    const json none = json::object();
    CHECK_FALSE(cfs::parse_filament_sensor(none));
    CHECK_FALSE(cfs::parse_extruder(none));
    CHECK_FALSE(cfs::parse_motor_control(none));

    const auto sensor = cfs::parse_filament_sensor(
        json{{"filament_switch_sensor filament_sensor", json{{"filament_detected", true}}}});
    REQUIRE(sensor);
    CHECK(sensor->filament_detected == true);

    // The object is there but the sensor has taken no reading: present, empty.
    const auto null_sensor = cfs::parse_filament_sensor(
        json{{"filament_switch_sensor filament_sensor", json{{"filament_detected", nullptr}}}});
    REQUIRE(null_sensor);
    CHECK_FALSE(null_sensor->filament_detected);

    const auto extruder = cfs::parse_extruder(json{{"extruder", json{{"target", 220}}}});
    REQUIRE(extruder);
    CHECK(extruder->target_c == Catch::Approx(220.0));
    CHECK_FALSE(extruder->temperature_c);

    const auto motor =
        cfs::parse_motor_control(json{{"motor_control", json{{"motor_ready", false}}}});
    REQUIRE(motor);
    CHECK(motor->motor_ready == false);
    CHECK_FALSE(cfs::parse_motor_control(json{{"motor_control", json{{"motor_ready", "yes"}}}})
                    ->motor_ready);
}

TEST_CASE("CFS status parse reads the registered units from printer.cfg's address table",
          "[cfs][status_parse][1933]") {
    // configfile.settings from a K2 Plus with one CFS at address 1.
    const json k2_plus = json::parse(R"({"auto_addr": {"mb_addr_table_uniids":
        [[19, 103, 59, 72, 36, 34, 176, 3, 54, 53, 52, 52], [0], [0], [0]]}})");
    CHECK(cfs::has_registered_unit(k2_plus));

    SECTION("the table as its config string") {
        const json as_string =
            json{{"auto_addr", {{"mb_addr_table_uniids", "\n[[19, 103, 59, 72], [0], [0], [0]]"}}}};
        CHECK(cfs::has_registered_unit(as_string));
    }
    SECTION("every address empty") {
        CHECK_FALSE(cfs::has_registered_unit(
            json::parse(R"({"auto_addr": {"mb_addr_table_uniids": [[0], [0], [0], [0]]}})")));
    }
    SECTION("no table, no section, or one that does not parse") {
        CHECK_FALSE(cfs::has_registered_unit(json::parse(R"({"auto_addr": {}})")));
        CHECK_FALSE(cfs::has_registered_unit(json::parse(R"({"printer": {}})")));
        CHECK_FALSE(
            cfs::has_registered_unit(json{{"auto_addr", {{"mb_addr_table_uniids", "[[19, 103"}}}}));
        CHECK_FALSE(cfs::has_registered_unit(json::array()));
    }
}

TEST_CASE("CFS stock box parse reads units, bays and environment", "[cfs][status_parse]") {
    auto info = cfs::parse_stock_box(make_cfs_status_json()["box"]);

    REQUIRE(info.type == AmsType::CFS);
    // box.auto_refill=1 -> the ENABLE bit, which caps.enabled derives from.
    CHECK(info.endless_spool_enabled == true);
    // The connected unit is created; the disconnected ones are skipped.
    REQUIRE(info.units.size() == 1);
    const auto& unit = info.units[0];
    CHECK(unit.name == "T1");
    CHECK(unit.slot_count == 4);
    CHECK(info.total_slots == 4);
    CHECK(unit.topology == PathTopology::HUB);
    CHECK(unit.firmware_version == "1.1.3");
    CHECK(unit.serial_number == "10000882925L125DBZC");
    REQUIRE(unit.environment.has_value());
    CHECK(unit.environment->temperature_c == 27.0f);
    CHECK(unit.environment->humidity_pct == 48.0f);

    const uint32_t colors[] = {0x000000, 0xFFFFFF, 0x0A2989, 0xC12E1F};
    REQUIRE(unit.slots.size() == 4);
    for (size_t i = 0; i < 4; ++i) {
        CAPTURE(i);
        CHECK(unit.slots[i].color_rgb == colors[i]);
    }
    // material_type "101001" -> code "01001", Creality "Hyper PLA" in assets/filaments.json.
    CHECK(unit.slots[0].material == "PLA");
    CHECK(unit.slots[0].brand == "Creality");
    CHECK(unit.slots[0].nozzle_temp_min == 190);
    CHECK(unit.slots[0].nozzle_temp_max == 240);
    CHECK(unit.slots[0].remaining_length_m == 35.0f);
    CHECK(unit.slots[1].remaining_length_m == 57.0f);
    CHECK(unit.slots[0].status == SlotStatus::AVAILABLE);
}

// color_value and material_type latch after a spool is removed, so they never make a bay
// present (#1077). A tag reads as a vender; an untagged spool has no material record and shows
// only a remain_len from the measuring wheel.
TEST_CASE("CFS stock box presence combines vender and remain_len",
          "[cfs][status_parse][presence][1077]") {
    struct Row {
        const char* name;
        const char* material;
        const char* color;
        const char* vender;
        const char* remain;
        SlotStatus status;
    };
    const Row rows[] = {
        {"tag with an unresolved vendor", "unknown", "0FFFFFF", "unknown", "-1",
         SlotStatus::AVAILABLE},
        {"tagged spool with length", "101001", "0FFFFFF", "unknown", "57", SlotStatus::AVAILABLE},
        {"seated spool run out to 0", "unknown", "01A1A1A", "unknown", "0", SlotStatus::AVAILABLE},
        {"untagged spool with length", "-1", "0FF0000", "none", "42", SlotStatus::AVAILABLE},
        {"untagged, no payload at all", "-1", "-1", "none", "46", SlotStatus::AVAILABLE},
        {"untagged, 'unknown' payload", "unknown", "unknown", "none", "46", SlotStatus::AVAILABLE},
        {"empty, latched record", "101001", "0C12E1F", "none", "-1", SlotStatus::EMPTY},
        {"empty, latched record, length 0", "101001", "00A2989", "none", "0", SlotStatus::EMPTY},
        {"tagged spool removed, length latched", "101001", "0C12E1F", "none", "50",
         SlotStatus::EMPTY},
        {"empty, 'unknown' payload, length 0", "unknown", "unknown", "none", "0",
         SlotStatus::EMPTY},
        {"'unknown' color alone", "-1", "unknown", "none", "-1", SlotStatus::EMPTY},
        {"never tagged", "-1", "-1", "none", "-1", SlotStatus::EMPTY},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        const auto info = cfs::parse_stock_box(make_unit_box_explicit(
            {row.material, "-1", "-1", "-1"}, {row.color, "-1", "-1", "-1"},
            {row.vender, "none", "none", "none"}, {row.remain, "-1", "-1", "-1"}));
        REQUIRE(info.units.size() == 1);
        const auto& slot = info.units[0].slots[0];
        CHECK(slot.status == row.status);
        if (row.status == SlotStatus::EMPTY) {
            // The latched display fields are scrubbed so the bay renders blank.
            CHECK(slot.color_rgb == CfsMaterialDb::parse_color("-1"));
            CHECK(slot.material.empty());
            CHECK(slot.brand.empty());
            CHECK(slot.remaining_length_m == 0.0f);
        } else {
            if (std::string(row.remain) != "-1")
                CHECK(slot.remaining_length_m == std::stof(row.remain));
            // CFS RFID tags are Creality's, so an unresolved vendor is too.
            if (std::string(row.vender) == "unknown")
                CHECK(slot.brand == "Creality");
        }
    }
}

// A tagged bay's `vender` is the tag's whole 40-character record. With a
// material code the catalog does not know, the record's supplier field is
// what names the brand, and a record is never a brand itself.
TEST_CASE("CFS brand fallback reads the tag record's supplier, never the record",
          "[cfs][status_parse]") {
    const json box = make_unit_box_explicit(
        {"199999", "199999", "199999", "-1"}, {"0FFFFFF", "0FFFFFF", "0FFFFFF", "-1"},
        {"BB5250276A21999990FFFFFF0165000001000000", "BB5251234A21999990FFFFFF0165000001000000",
         "Sunlu", "1234567890"},
        {"-1", "-1", "-1", "-1"});
    auto info = cfs::parse_stock_box(box);
    REQUIRE(info.units.size() == 1);
    const auto& slots = info.units[0].slots;

    SECTION("Creality supplier code reads as Creality") {
        REQUIRE(slots[0].status == SlotStatus::AVAILABLE);
        REQUIRE(slots[0].brand == "Creality");
    }

    SECTION("another supplier's record names no brand") {
        REQUIRE(slots[1].status == SlotStatus::AVAILABLE);
        REQUIRE(slots[1].brand.empty());
    }

    SECTION("a vendor name the box reports is the brand") {
        REQUIRE(slots[2].brand == "Sunlu");
    }

    SECTION("a third-party tag's raw UID is no brand, and the bay stays present") {
        REQUIRE(slots[3].status == SlotStatus::AVAILABLE);
        REQUIRE(slots[3].brand.empty());
        CHECK(cfs::brand_from_vender("04A1B2C3D4E5F6").empty());
        CHECK(cfs::brand_from_vender("ACE") == "ACE");
        CHECK(cfs::brand_from_vender("Elegoo2") == "Elegoo2"); // a digit alone is no UID
    }
}

TEST_CASE("CFS tag record names a Spoolman spool through its serial",
          "[cfs][status_parse][tag_link]") {
    // The two known stock reads, a white and an orange Hyper PLA from two
    // printers (CREALITY_CFS_K2_INTERNALS.md § "RFID tags").
    SECTION("stock Creality records carry the factory serial and name no spool") {
        CHECK_FALSE(cfs::tag_record_spoolman_id("BB5250276A21010010FFFFFF0165000001000000"));
        CHECK_FALSE(cfs::tag_record_spoolman_id("3C5250276A21010010C12E1F0165000001000000"));
    }
    SECTION("a CFTag serial is a zero-padded decimal spool id") {
        CHECK(cfs::tag_record_spoolman_id("AB1240276A21010010FFFFFF0165000042000000") == 42);
        CHECK(cfs::tag_record_spoolman_id("AB1240276A21010010FFFFFF0165999999000000") == 999999);
        CHECK(cfs::tag_record_spoolman_id("AB1240276A21010010FFFFFF0165000002000000") == 2);
    }
    SECTION("another supplier's record names no spool, whatever its serial says") {
        // Supplier 1234 in chars 6-9: the serial field of a record that is not
        // Creality's layout is not a spool id, and reading it as one would link
        // the lane to whichever Spoolman spool happens to carry that number.
        CHECK_FALSE(cfs::tag_record_spoolman_id("BB5251234A21010010FFFFFF0165000042000000"));
        CHECK_FALSE(cfs::tag_record_spoolman_id("04A1B2C3D4E5F6A7B8C9D0E1F2A3123456789ABC"));
    }
    SECTION("an all-zero serial names no spool") {
        CHECK_FALSE(cfs::tag_record_spoolman_id("AB1240276A21010010FFFFFF0165000000000000"));
    }
    SECTION("a serial that is not all digits names no spool") {
        CHECK_FALSE(cfs::tag_record_spoolman_id("AB1240276A21010010FFFFFF016500004A000000"));
        CHECK_FALSE(cfs::tag_record_spoolman_id("AB1240276A21010010FFFFFF0165 00042000000"));
    }
    SECTION("anything but a 40-character record names no spool") {
        CHECK_FALSE(cfs::tag_record_spoolman_id("AB1240276A21010010FFFFFF016500004200000"));
        CHECK_FALSE(cfs::tag_record_spoolman_id("AB1240276A21010010FFFFFF01650000420000000"));
        CHECK_FALSE(cfs::tag_record_spoolman_id("unknown"));
        CHECK_FALSE(cfs::tag_record_spoolman_id("none"));
        CHECK_FALSE(cfs::tag_record_spoolman_id("-1"));
        CHECK_FALSE(cfs::tag_record_spoolman_id(""));
    }
}

TEST_CASE("CFS stock box parse takes the seated lane from the unit, not box.filament",
          "[cfs][status_parse]") {
    struct Row {
        const char* unit_filament;
        int box_filament; // a stale active-lane selection index, never "loaded"
        int current_slot; // -1: not checked
    };
    const Row rows[] = {{"None", 1, -1}, {"None", 0, -1}, {"B", 1, 1}, {"D", 1, 3}};
    for (const auto& row : rows) {
        CAPTURE(row.unit_filament, row.box_filament);
        auto status = make_cfs_status_json();
        status["box"]["filament"] = row.box_filament;
        status["box"]["T1"]["filament"] = row.unit_filament;
        const auto info = cfs::parse_stock_box(status["box"]);
        CHECK(info.filament_loaded == false);
        // CFS slots map 1:1 to tools; the print-status color dot labels from current_tool.
        if (row.current_slot >= 0) {
            CHECK(info.current_slot == row.current_slot);
            CHECK(info.current_tool == row.current_slot);
        }
        REQUIRE(info.tool_to_slot_map.size() == 4);
        for (int i = 0; i < 4; ++i)
            CHECK(info.tool_to_slot_map[i] == i);
    }
}

TEST_CASE("CFS status parse reads the wiper from box.cfg's clean positions",
          "[cfs][status_parse][2007]") {
    // configfile.settings from a K1C with a CFS.
    const json k1c = json::parse(R"({"box": {"clean_left_pos_x": 153.5, "clean_left_pos_y": 225.3,
        "clean_right_pos_x": 178.0, "clean_right_pos_y": 225.3, "extrude_pos_x": 152.5}})");
    const auto wiper = cfs::parse_chute_wiper(k1c);
    REQUIRE(wiper);
    CHECK(wiper->x_min == Catch::Approx(153.5));
    CHECK(wiper->x_max == Catch::Approx(178.0));
    CHECK(wiper->y == Catch::Approx(225.3));

    SECTION("as config strings, the ends swapped and the Y values apart") {
        const auto swapped = cfs::parse_chute_wiper(json::parse(
            R"({"box": {"clean_left_pos_x": "178.0", "clean_left_pos_y": "225.6",
                "clean_right_pos_x": "153.5", "clean_right_pos_y": "225.3"}})"));
        REQUIRE(swapped);
        CHECK(swapped->x_min == Catch::Approx(153.5));
        CHECK(swapped->x_max == Catch::Approx(178.0));
        CHECK(swapped->y == Catch::Approx(225.3));
    }
    SECTION("any position missing or unreadable, or no box section") {
        json missing = k1c;
        missing["box"].erase("clean_right_pos_y");
        CHECK_FALSE(cfs::parse_chute_wiper(missing));
        json garbled = k1c;
        garbled["box"]["clean_left_pos_x"] = "left";
        CHECK_FALSE(cfs::parse_chute_wiper(garbled));
        CHECK_FALSE(cfs::parse_chute_wiper(json::parse(R"({"auto_addr": {}})")));
        CHECK_FALSE(cfs::parse_chute_wiper(json::array()));
    }
}

TEST_CASE("CFS status parse reads whether box.cfg declares a purge chute position",
          "[cfs][status_parse][purge_chute]") {
    // configfile.settings lowercases sections and options; box.cfg on the K1 Max
    // capture carries has_extrude_pos 1.
    CHECK(cfs::has_chute_extrude_pos(json::parse(R"({"box": {"has_extrude_pos": 1}})")));
    CHECK(cfs::has_chute_extrude_pos(json::parse(R"({"box": {"has_extrude_pos": "1"}})")));
    CHECK_FALSE(cfs::has_chute_extrude_pos(json::parse(R"({"box": {"has_extrude_pos": 0}})")));
    CHECK_FALSE(cfs::has_chute_extrude_pos(json::parse(R"({"box": {"extrude_pos_x": 184.5}})")));
    CHECK_FALSE(cfs::has_chute_extrude_pos(json::parse(R"({"printer": {}})")));
    CHECK_FALSE(cfs::has_chute_extrude_pos(json::array()));
}
