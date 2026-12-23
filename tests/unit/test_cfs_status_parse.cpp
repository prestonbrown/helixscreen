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
using helix::test::make_unit_box_explicit;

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
