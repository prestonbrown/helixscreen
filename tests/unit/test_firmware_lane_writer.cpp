// SPDX-License-Identifier: GPL-3.0-or-later
//
// helix::lane_writer: which firmware writes lane_data itself, and how its edit
// command takes a slot's identity.

#include "firmware_lane_writer.h"
#include "printer_discovery.h"

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using json = nlohmann::json;
namespace lane_writer = helix::lane_writer;

TEST_CASE("lane_writer finds the firmware that writes lane records itself", "[lane_writer]") {
    const struct {
        const char* frame;
        std::optional<bool> writes;
    } rows[] = {
        {R"({"ad5x_plugins": {"api_version": "1.12"}})", true},
        {R"({"ad5x_plugins": {"api_version": "2.0"}})", true},
        // Minor versions compare as numbers: 1.9 is older than 1.12.
        {R"({"ad5x_plugins": {"api_version": "1.9"}})", false},
        {R"({"ad5x_plugins": {"api_version": "1.11"}})", false},
        {R"({})", std::nullopt},
        {R"({"ad5x_plugins": {"enabled": []}})", std::nullopt},
    };
    for (const auto& row : rows) {
        INFO(row.frame);
        CHECK(lane_writer::firmware_writes_lane_records(json::parse(row.frame)) == row.writes);
    }

    helix::PrinterDiscovery hw;
    hw.set_printer_objects({"toolhead", "save_variables", "ifs", "ifs_materials"});
    CHECK(lane_writer::required_status_objects(hw).empty());
    CHECK_FALSE(lane_writer::firmware_may_write_lane_records(hw));
    hw.set_printer_objects({"toolhead", "save_variables", "ifs", "ifs_materials", "ad5x_plugins"});
    CHECK(lane_writer::required_status_objects(hw) == std::vector<std::string>{"ad5x_plugins"});
    CHECK(lane_writer::firmware_may_write_lane_records(hw));
}

TEST_CASE("lane_writer sends every identity field, quoting text", "[lane_writer]") {
    // spool id, vendor, name, filament id, bed, nozzle
    const auto params = [](int spool, const char* vendor, const char* name, const char* filament,
                           std::optional<int> bed, std::optional<int> nozzle) {
        lane_writer::SlotIdentity id;
        id.spool_id = spool;
        id.vendor = vendor;
        id.name = name;
        id.filament_id = filament;
        if (bed)
            id.bed_temp = *bed;
        if (nozzle)
            id.nozzle_temp = *nozzle;
        return lane_writer::slot_identity_params(id);
    };
    CHECK(params(42, "Polymaker", "Matte PLA, Black", "GFL99", {}, {}) ==
          " SPOOL_ID=42 VENDOR=\"Polymaker\" NAME=\"Matte PLA, Black\" FILAMENT_ID=\"GFL99\"");
    // An unset field goes out empty, clearing the firmware's value.
    CHECK(params(0, "", "", "", {}, {}) == " SPOOL_ID= VENDOR= NAME= FILAMENT_ID=");

    const struct {
        const char* name;
        std::string sent;
        const char* part;
        bool present;
    } rows[] = {
        {"cut or unquoted by Klipper", params(1, "", "Blue #2; \"Deep\"", "", {}, {}),
         " NAME=\"Blue 2 Deep\" ", true},
        {"refused by the firmware", params(1, "Bob's", "PLA-CF 15%", "", {}, {}),
         " VENDOR=\"Bobs\" NAME=\"PLA-CF 15\" ", true},
        {"stated temperatures", params(1, "", "", "X", 60, 215), "\" BED_TEMP=60 TEMP=215", true},
        {"cleared temperatures", params(1, "", "", "X", 0, 0), "\" BED_TEMP= TEMP=", true},
        {"nozzle too cold", params(1, "", "", "X", {}, 120), "TEMP=", false},
        {"nozzle too hot", params(1, "", "", "X", {}, 400), "TEMP=", false},
    };
    for (const auto& row : rows) {
        INFO(row.name << ": " << row.sent);
        CHECK((row.sent.find(row.part) != std::string::npos) == row.present);
    }
    CHECK(lane_writer::sendable_text("  ###  ").empty());
}

TEST_CASE("lane_writer reads each slot's identity from the firmware's status", "[lane_writer]") {
    const json status{{"ifs_materials",
                       {{"slots",
                         {{"1",
                           {{"type", "PLA"},
                            {"color", "#A03CF7"},
                            {"temp", 220.0},
                            {"spool_id", 7},
                            {"vendor", "Polymaker"},
                            {"name", "Galaxy"},
                            {"filament_id", "OFDSrzZ8"},
                            {"bed_temp", 60.0}}},
                          {"2",
                           {{"type", "PETG"},
                            {"color", "#F80"},
                            {"temp", 250.0},
                            {"spool_id", nullptr},
                            {"vendor", nullptr},
                            {"name", nullptr},
                            {"filament_id", nullptr},
                            {"bed_temp", nullptr}}},
                          {"3", {{"type", "ABS"}, {"color", "#FFFFFF"}, {"temp", 250.0}}}}}}}};
    const auto ids = lane_writer::slot_identities(status);

    REQUIRE(ids.count(0) == 1);
    CHECK(ids.at(0).spool_id == 7);
    CHECK(ids.at(0).vendor == "Polymaker");
    CHECK(ids.at(0).name == "Galaxy");
    CHECK(ids.at(0).filament_id == "OFDSrzZ8");
    CHECK(ids.at(0).bed_temp == std::optional<int>(60));
    // Null is unset: the slot is stated, and empty.
    REQUIRE(ids.count(1) == 1);
    CHECK(ids.at(1).spool_id == 0);
    CHECK(ids.at(1).vendor.empty());
    CHECK(ids.at(1).bed_temp == std::optional<int>(0));
    // A slot without the fields is a firmware that does not keep them.
    CHECK(ids.count(2) == 0);

    CHECK(lane_writer::slot_identities(json{{"ifs", json::object()}}).empty());
}
