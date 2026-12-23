// SPDX-License-Identifier: GPL-3.0-or-later

#include "ams_types.h"
#include "lane_observation.h"
#include "lane_resolver.h"
#include "lane_sources.h"
#include "lane_translation.h"

#include "../catch_amalgamated.hpp"

using helix::SlotInfo;
using helix::ams::Observation;
using helix::ams::ObservationSource;

namespace {

Observation from(ObservationSource source) {
    return Observation(source);
}

} // namespace

TEST_CASE("Identity ranks a pending edit over firmware over the record over Spoolman",
          "[lane][resolver]") {
    helix::ams::LaneSources lane;
    Observation spool = from(ObservationSource::Spoolman);
    spool.spoolman_id = 7;
    spool.material = "SPOOL";
    spool.brand = "SpoolBrand";
    spool.spool_name = "SpoolName";
    spool.color_name = "SpoolColour";
    lane.apply(spool);
    Observation record = from(ObservationSource::Record);
    record.spoolman_id = 7;
    record.material = "RECORD";
    record.brand = "RecordBrand";
    record.spool_name = "RecordName";
    lane.apply(record);
    Observation firmware = from(ObservationSource::Firmware);
    firmware.material = "FIRMWARE";
    firmware.brand = "FirmwareBrand";
    lane.apply(firmware);
    Observation pending = from(ObservationSource::Pending);
    pending.material = "PENDING";
    lane.apply(pending);

    const auto r = helix::ams::resolve(lane);
    CHECK(r.material == "PENDING");
    CHECK(r.brand == "FirmwareBrand");
    CHECK(r.spool_name == "RecordName");
    // Spoolman fills only what nobody else states.
    CHECK(r.color_name == "SpoolColour");

    lane.drop(ObservationSource::Pending);
    CHECK(helix::ams::resolve(lane).material == "FIRMWARE");
    lane.drop(ObservationSource::Firmware);
    CHECK(helix::ams::resolve(lane).material == "RECORD");
    lane.drop(ObservationSource::Record);
    // With nothing linking spool 7, its details describe no spool on the lane.
    CHECK_FALSE(helix::ams::resolve(lane).material.has_value());
}

TEST_CASE("Spoolman's details count only for the spool the lane links", "[lane][resolver]") {
    helix::ams::LaneSources lane;
    Observation firmware = from(ObservationSource::Firmware);
    firmware.spoolman_id = 42;
    lane.apply(firmware);
    Observation spool = from(ObservationSource::Spoolman);
    spool.spoolman_id = 42;
    spool.brand = "Polymaker";
    spool.remaining_weight_g = 500.0F;
    lane.apply(spool);
    CHECK(helix::ams::resolve(lane).brand == "Polymaker");
    CHECK(helix::ams::resolve(lane).remaining_weight_g == Catch::Approx(500.0F));

    // Firmware moves the lane to another spool: the old details stop filling it.
    firmware.spoolman_id = 43;
    lane.apply(firmware);
    const auto r = helix::ams::resolve(lane);
    CHECK_FALSE(r.brand.has_value());
    CHECK_FALSE(r.remaining_weight_g.has_value());
    CHECK(r.spoolman_id == 43);
}

TEST_CASE(
    "Changing a lane's material or spool drops its pressure advance unless the same save sets one",
    "[lane][resolver][lane_pa]") {
    using Edited = void (*)(SlotInfo&);
    using K = std::optional<float>;
    enum class Want { Untouched, Dropped, Stated };
    struct Row {
        const char* name;
        int spoolman_id;
        Edited edit;
        Want want;
        K k; // for Stated
    };
    const Row rows[] = {
        {"a material change", 0, [](SlotInfo& s) { s.material = "PETG"; }, Want::Dropped, {}},
        {"another spool", 4, [](SlotInfo& s) { s.spoolman_id = 9; }, Want::Dropped, {}},
        {"spool and material kept",
         4,
         [](SlotInfo& s) { s.brand = "Polymaker"; },
         Want::Untouched,
         {}},
        {"a K set with the material change", 4,
         [](SlotInfo& s) {
             s.material = "PETG";
             s.pressure_advance = 0.05f;
         },
         Want::Stated, 0.05f},
        {"an entry cleared by hand", 4, [](SlotInfo& s) { s.pressure_advance.reset(); },
         Want::Stated, std::nullopt},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        SlotInfo original;
        original.material = "PLA";
        original.spoolman_id = row.spoolman_id;
        original.pressure_advance = 0.03f;
        original.pressure_advance_nozzle_mm = 0.4;
        original.pressure_advance_source = "calibration";
        SlotInfo edited = original;
        row.edit(edited);

        const Observation obs = helix::ams::user_edit_observation(original, edited);
        REQUIRE(obs.pressure_advance.has_value() == (row.want != Want::Untouched));
        if (row.want == Want::Untouched)
            continue;
        CHECK(*obs.pressure_advance == row.k);
        if (row.want == Want::Dropped) {
            REQUIRE(obs.pressure_advance_nozzle_mm.has_value());
            CHECK_FALSE(obs.pressure_advance_nozzle_mm->has_value());
            CHECK(obs.pressure_advance_source == std::optional<std::string>(""));
        }
    }
}
