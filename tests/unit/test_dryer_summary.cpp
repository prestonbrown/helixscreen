// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_dryer_summary.cpp
 * @brief summarize_dryers() over box zones, the chamber cycle and bed drying: which
 * sources exist, which are drying, progress, highest humidity and the primary source.
 *
 * Run with: ./build/bin/helix-tests "[dryer][summary]"
 */

#include "dryer_summary.h"

#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix;
using helix::printer::EnvironmentZone;
using helix::printer::ZoneDryingState;

namespace {

EnvironmentZone box(int unit, const char* label, bool dryer, bool active = false, int remaining = 0,
                    int duration = 0, float rh = -1.0f) {
    EnvironmentZone z;
    z.id = std::string("unit-") + std::to_string(unit);
    z.label = label;
    z.unit_index = unit;
    z.dryer.supported = dryer;
    z.dryer.active = active;
    z.dryer.remaining_min = remaining;
    z.dryer.duration_min = duration;
    z.dryer.target_temp_c = 55.0f;
    z.state = active ? ZoneDryingState::Active : ZoneDryingState::Idle;
    if (rh >= 0.0f) {
        z.env.has_humidity = true;
        z.env.humidity_pct = rh;
        z.env.temperature_c = 24.0f;
    }
    return z;
}

// One chamber of a standalone dryer: its unit_index is a registry handle.
EnvironmentZone standalone_zone(int handle, const char* device, const char* zone_id,
                                const char* label, bool active = false) {
    EnvironmentZone z;
    z.id = std::string("sd/native/") + device + "/" + zone_id;
    z.label = label;
    z.host = printer::ZoneHostKind::Standalone;
    z.device_id = device;
    z.device_label = "Flashforge VDS";
    z.unit_index = handle;
    z.dryer.supported = true;
    z.dryer.active = active;
    z.state = active ? ZoneDryingState::Active : ZoneDryingState::Idle;
    return z;
}

} // namespace

TEST_CASE("dryer summary: zones over one unit dryer make one row", "[dryer][summary]") {
    DryerSummaryInput in;
    in.zones = {box(0, "", true, true, 30, 60), box(0, "", true, true, 30, 60), box(1, "", true)};
    const DryerSummary s = summarize_dryers(in);
    CHECK(s.sources.size() == 2);
    CHECK(s.drying_count == 1);
}

TEST_CASE("dryer summary: the primary source ends first", "[dryer][summary]") {
    DryerSummaryInput in;
    in.zones = {box(0, "A", true, true, 120, 240), box(1, "B", true, true, 20, 240),
                box(2, "C", true, true, -1, 240), box(3, "D", true)};
    const DryerSummary s = summarize_dryers(in);
    REQUIRE(primary_source(s) != nullptr);
    CHECK(primary_source(s)->name == "B");

    DryerSummaryInput none;
    none.zones = {box(0, "A", true)};
    const DryerSummary idle = summarize_dryers(none);
    CHECK(primary_source(idle) == nullptr);
}

TEST_CASE("dryer summary: a tap on a row or the tile opens that source's screen",
          "[dryer][summary][tap][standalone]") {
    DryerSource src;
    src.unit_index = 3;
    CHECK(tap_for_source(src).target == DryerTapTarget::Environment);
    CHECK(tap_for_source(src).unit_index == 3);
    src.kind = DryerSourceKind::Chamber;
    CHECK(tap_for_source(src).target == DryerTapTarget::ChamberModal);
    src.kind = DryerSourceKind::Bed;
    CHECK(tap_for_source(src).target == DryerTapTarget::BedModal);

    struct Row {
        const char* name;
        std::vector<EnvironmentZone> zones;
        bool chamber;
        bool chamber_drying; ///< 30 of 60 minutes left
        bool bed;
        DryerTapTarget target;
        int unit;
        printer::ZoneHostKind host;
    };
    using T = DryerTapTarget;
    constexpr auto kSystem = printer::ZoneHostKind::FilamentSystem;
    constexpr auto kAlone = printer::ZoneHostKind::Standalone;
    const Row rows[] = {
        {"nothing", {}, false, false, false, T::None, -1, kSystem},
        {"bed only", {}, false, false, true, T::BedModal, -1, kSystem},
        {"chamber before bed", {}, true, false, true, T::ChamberModal, -1, kSystem},
        {"box ending before the chamber",
         {box(2, "A", true), box(5, "B", true, true, 20, 60)},
         true,
         true,
         true,
         T::Environment,
         5,
         kSystem},
        {"idle boxes take the first",
         {box(2, "A", true), box(5, "B", true)},
         true,
         false,
         true,
         T::Environment,
         2,
         kSystem},
        {"standalone",
         {standalone_zone(9, "vds", "b", "Chamber B", true)},
         false,
         false,
         false,
         T::Environment,
         9,
         kAlone},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        DryerSummaryInput in;
        in.zones = row.zones;
        if (row.chamber_drying) {
            in.chamber = {true, true, 30, 60, 40, 55};
        }
        in.chamber.available = row.chamber;
        in.bed.available = row.bed;
        const DryerTap tap = tap_for_tile(summarize_dryers(in));
        CHECK(tap.target == row.target);
        if (row.target == T::Environment) {
            CHECK(tap.unit_index == row.unit);
            CHECK(tap.host == row.host);
        }
    }
}

TEST_CASE("dryer summary: standalone zones are Box sources carrying their host",
          "[dryer][summary][standalone]") {
    DryerSummaryInput in;
    in.zones = {standalone_zone(4, "vds", "a", "Chamber A"),
                standalone_zone(5, "vds", "b", "Chamber B", true)};
    const DryerSummary s = summarize_dryers(in);
    REQUIRE(s.sources.size() == 2);
    for (const auto& src : s.sources) {
        CHECK(src.kind == DryerSourceKind::Box);
        CHECK(src.host == printer::ZoneHostKind::Standalone);
    }
    CHECK(s.sources[0].unit_index == 4);
    CHECK(s.sources[1].unit_index == 5);
    // A dryer with several chambers names each by device and chamber, with one by device.
    CHECK(s.sources[0].name == "Flashforge VDS Chamber A");
    CHECK(s.sources[1].name == "Flashforge VDS Chamber B");

    in.zones = {standalone_zone(7, "vds", "a", "Chamber A")};
    REQUIRE(summarize_dryers(in).sources.size() == 1);
    CHECK(summarize_dryers(in).sources[0].name == "Flashforge VDS");
}
