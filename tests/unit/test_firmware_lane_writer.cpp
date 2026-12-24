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
