// Copyright (C) 2025-2026 356C LLC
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

TEST_CASE("Presence and docking come from the sensor and nothing else", "[lane][resolver]") {
    using B = std::optional<bool>;
    constexpr auto kNone = std::nullopt;
    struct Row {
        const char* name;
        B present; // what the sensor states
        B docked;
    };
    const Row rows[] = {
        {"filament sensed", true, kNone},
        // Engaged and false: the sensor looked and found the lane empty.
        {"lane sensed empty", false, kNone},
        // A toolhead in the dock says nothing about the filament in it.
        {"toolhead docked", kNone, true},
        {"toolhead removed", kNone, false},
        {"a sensor record with no reading", kNone, kNone},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        helix::ams::LaneSources lane;
        // A cache that still remembers the last spool is not evidence one is there.
        Observation cache(ObservationSource::Firmware);
        cache.material = "PLA";
        lane.apply(cache);
        Observation sensed(ObservationSource::Sensed);
        sensed.present = row.present;
        sensed.tool_docked = row.docked;
        sensed.color_rgb = 0xED2C2C;
        lane.apply(sensed);

        const auto r = helix::ams::resolve(lane);
        CHECK(r.present == row.present);
        CHECK(r.tool_docked == row.docked);
        // A sensed color is no identity and never reaches the resolved lane.
        CHECK_FALSE(r.color_rgb.has_value());
    }
}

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

TEST_CASE("The link is the strongest of pending, firmware and record", "[lane][resolver]") {
    helix::ams::LaneSources lane;
    CHECK(helix::ams::linked_spool_id(lane) == 0);

    Observation record = from(ObservationSource::Record);
    record.spoolman_id = 3;
    lane.apply(record);
    CHECK(helix::ams::linked_spool_id(lane) == 3);

    Observation firmware = from(ObservationSource::Firmware);
    firmware.spoolman_id = 5;
    lane.apply(firmware);
    CHECK(helix::ams::linked_spool_id(lane) == 5);

    // An unlink in flight is a link to nothing, whatever firmware still says.
    Observation unlink = from(ObservationSource::Pending);
    unlink.spoolman_id = 0;
    lane.apply(unlink);
    CHECK(helix::ams::linked_spool_id(lane) == 0);
    CHECK(helix::ams::resolve(lane).spoolman_id == 0);

    // Spoolman's own record never makes a link.
    helix::ams::LaneSources only_spoolman;
    Observation spool = from(ObservationSource::Spoolman);
    spool.spoolman_id = 9;
    only_spoolman.apply(spool);
    CHECK(helix::ams::linked_spool_id(only_spoolman) == 0);
}

TEST_CASE("A registry link resolves like a Spoolman one, and the strongest source names it",
          "[lane][resolver][local_spools]") {
    helix::ams::LaneSources lane;
    Observation record = from(ObservationSource::Record);
    record.local_spool_id = 7;
    lane.apply(record);
    CHECK(helix::ams::resolve(lane).local_spool_id == 7);

    Observation firmware = from(ObservationSource::Firmware);
    firmware.local_spool_id = 8;
    lane.apply(firmware);
    CHECK(helix::ams::resolve(lane).local_spool_id == 8);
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

TEST_CASE("Weight ranks pending, Spoolman, firmware, record, then the meter", "[lane][resolver]") {
    helix::ams::LaneSources lane;
    const auto weight = [&lane]() { return *helix::ams::resolve(lane).remaining_weight_g; };

    Observation metered = from(ObservationSource::Metered);
    metered.remaining_weight_g = 100.0F;
    lane.apply(metered);
    CHECK(weight() == Catch::Approx(100.0F));

    Observation record = from(ObservationSource::Record);
    record.remaining_weight_g = 200.0F;
    record.spoolman_id = 1;
    lane.apply(record);
    CHECK(weight() == Catch::Approx(200.0F));

    Observation firmware = from(ObservationSource::Firmware);
    firmware.remaining_weight_g = 300.0F;
    lane.apply(firmware);
    CHECK(weight() == Catch::Approx(300.0F));

    Observation spool = from(ObservationSource::Spoolman);
    spool.spoolman_id = 1;
    spool.remaining_weight_g = 400.0F;
    lane.apply(spool);
    CHECK(weight() == Catch::Approx(400.0F));

    Observation pending = from(ObservationSource::Pending);
    pending.remaining_weight_g = 500.0F;
    lane.apply(pending);
    CHECK(weight() == Catch::Approx(500.0F));
}

TEST_CASE("A value observed as empty blanks what a weaker source knows", "[lane][resolver]") {
    helix::ams::LaneSources lane;
    Observation record = from(ObservationSource::Record);
    record.brand = "Kingroon";
    record.spool_name = "Kingroon Basic PETG";
    lane.apply(record);
    Observation pending = from(ObservationSource::Pending);
    pending.brand = "";
    lane.apply(pending);
    const auto r = helix::ams::resolve(lane);
    CHECK(r.brand == "");
    CHECK(r.spool_name == "Kingroon Basic PETG");
}

TEST_CASE("A lane's pressure advance resolves from the strongest source that states it",
          "[lane][resolver][lane_pa]") {
    helix::ams::LaneSources lane;
    Observation record = from(ObservationSource::Record);
    record.pressure_advance = std::optional<float>(0.03f);
    record.pressure_advance_nozzle_mm = std::optional<double>(0.4);
    record.pressure_advance_source = "calibration";
    lane.apply(record);
    CHECK(helix::ams::resolve(lane).pressure_advance == std::optional<std::optional<float>>(0.03f));

    // A pending edit that states "none" withdraws the record's K.
    Observation pending = from(ObservationSource::Pending);
    pending.pressure_advance = std::optional<float>();
    lane.apply(pending);
    const auto r = helix::ams::resolve(lane);
    REQUIRE(r.pressure_advance.has_value());
    CHECK_FALSE(r.pressure_advance->has_value());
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
