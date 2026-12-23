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

TEST_CASE("dryer summary: a drying source is what makes it available, ordered boxes, chamber, bed",
          "[dryer][summary]") {
    const DryerSummary empty = summarize_dryers({});
    CHECK_FALSE(empty.available);
    CHECK(empty.sources.empty());
    CHECK(empty.drying_count == 0);
    CHECK(empty.highest_rh_pct == -1);

    // A passive box is no source, and its humidity never reaches a chamber-only tile.
    DryerSummaryInput in;
    in.zones = {box(0, "CFS", false, false, 0, 0, 19.0f)};
    CHECK_FALSE(summarize_dryers(in).available);
    in.chamber.available = true;
    in.chamber.current_c = 30;
    const DryerSummary chamber = summarize_dryers(in);
    CHECK(chamber.available);
    CHECK(chamber.highest_rh_pct == -1);
    REQUIRE(chamber.sources.size() == 1);
    CHECK(chamber.sources[0].kind == DryerSourceKind::Chamber);
    CHECK(chamber.sources[0].humidity_pct == -1);

    in.bed.available = true;
    in.zones = {box(0, "A", true), box(1, "B", true)};
    const DryerSummary all = summarize_dryers(in);
    REQUIRE(all.sources.size() == 4);
    CHECK(all.sources[0].name == "A");
    CHECK(all.sources[1].name == "B");
    CHECK(all.sources[2].kind == DryerSourceKind::Chamber);
    CHECK(all.sources[3].kind == DryerSourceKind::Bed);
}

TEST_CASE("dryer summary: progress is 1 - remaining / duration, -1 when unknown",
          "[dryer][summary][drying_report][chamber]") {
    struct Row {
        bool active;
        int remaining;
        int duration;
        int shown_remaining;
        int pct;
    };
    // DryerInfo's 0 is an unreported time left; the summary's unknown is -1.
    const Row rows[] = {
        {true, 60, 240, 60, 75},
        {true, 60, 0, 60, -1},
        {true, 0, 240, -1, -1},
        {false, 90, 240, -1, -1},
    };
    for (const Row& row : rows) {
        CAPTURE(row.active, row.remaining, row.duration);
        DryerSummaryInput in;
        in.zones = {box(0, "A", true, row.active, row.remaining, row.duration)};
        const DryerSource src = summarize_dryers(in).sources.at(0);
        CHECK(src.drying == row.active);
        CHECK(src.remaining_min == row.shown_remaining);
        CHECK(src.progress_pct == row.pct);
        CHECK(src.target_c == (row.active ? 55 : -1));
    }
    CHECK(progress_pct_from(240, 240) == 0);
    CHECK(progress_pct_from(300, 240) == 0);
    CHECK(progress_pct_from(0, 240) == 100);
    CHECK(progress_pct_from(60, 0) == -1);
    CHECK(progress_pct_from(-1, 240) == -1);

    DryerInfo d;
    d.active = true;
    d.duration_min = 240;
    CHECK(d.known_remaining_min() == -1);
    CHECK(d.get_progress_pct() == -1);

    // The chamber and bed rows read their own cycle; a chamber cycle with 0 left is done.
    DryerSummaryInput in;
    in.chamber = {true, true, 30, 120, 41, 55};
    in.bed = {true, true, 100, 60, 70, 70};
    const DryerSummary s = summarize_dryers(in);
    REQUIRE(s.sources.size() == 2);
    CHECK(s.drying_count == 2);
    CHECK(s.sources[0].progress_pct == 75);
    CHECK(s.sources[0].remaining_min == 30);
    CHECK(s.sources[0].target_c == 55);
    CHECK(s.sources[1].progress_pct == 60);
    CHECK(s.sources[1].remaining_min == 100);

    in.chamber.remaining_min = 0;
    CHECK(summarize_dryers(in).sources[0].remaining_min == 0);
    CHECK(summarize_dryers(in).sources[0].progress_pct == 100);

    in.chamber.active = false;
    in.bed.running = false;
    const DryerSummary idle = summarize_dryers(in);
    CHECK(idle.drying_count == 0);
    CHECK(idle.sources[0].progress_pct == -1);
    CHECK(idle.sources[1].remaining_min == -1);
}

TEST_CASE("dryer summary: highest RH counts only zones with a dryer", "[dryer][summary]") {
    DryerSummaryInput in;
    in.zones = {box(0, "A", true, false, 0, 0, 31.4f), box(1, "B", false, false, 0, 0, 52.6f),
                box(2, "C", true, false, 0, 0, 44.6f), box(3, "D", true)};
    const DryerSummary s = summarize_dryers(in);
    CHECK(s.highest_rh_pct == 45);
    CHECK(s.sources.size() == 3);
    CHECK(s.sources[0].humidity_pct == 31);
    CHECK(s.sources[2].humidity_pct == -1);
}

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

TEST_CASE("chamber cycle: the total is learned only from a cycle seen beginning",
          "[dryer][summary][chamber]") {
    struct Reading {
        bool reported;
        bool active;
        int remaining;
        bool counted;
        int total;
    };
    struct Row {
        const char* name;
        std::vector<Reading> readings;
    };
    const Row rows[] = {
        {"keeps the longest remaining time, and a second cycle starts from its own total",
         {{true, false, -1, false, -1},
          {true, true, 120, true, 120},
          {true, true, 90, true, 120},
          {true, true, 130, true, 130}, // the device extended it
          {true, false, -1, false, -1},
          {true, true, 60, true, 60}}},
        {"already running at the first reading",
         {{true, true, 80, false, -1}, {true, true, 70, false, -1}}},
        // The default idle before a real reading is no baseline.
        {"first real reading is a running cycle",
         {{false, false, -1, false, -1}, {true, true, 80, false, -1}}},
        {"time left reported late",
         {{false, false, -1, false, -1},
          {true, false, -1, false, -1},
          {true, true, -1, true, -1},
          {true, true, 100, true, 100}}},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        ChamberCycle c;
        int step = 0;
        for (const Reading& r : row.readings) {
            CAPTURE(step++);
            c = next_chamber_cycle(c, r.reported, r.active, r.remaining);
            CHECK(c.counted == r.counted);
            CHECK(c.total_min == r.total);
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

TEST_CASE("dryer summary: a standalone handle equal to an AMS unit does not dedupe against it",
          "[dryer][summary][standalone]") {
    DryerSummaryInput in;
    // No heater name on either: the filament-system box keys on its unit number, which
    // the standalone zone's handle equals.
    in.zones = {box(0, "AMS Box", true), standalone_zone(0, "vds", "a", "Chamber A")};
    const DryerSummary s = summarize_dryers(in);
    REQUIRE(s.sources.size() == 2);
    CHECK(s.sources[0].host == printer::ZoneHostKind::FilamentSystem);
    CHECK(s.sources[1].host == printer::ZoneHostKind::Standalone);
}

TEST_CASE("dryer summary: the tile reads offline only when every source is",
          "[dryer][summary][standalone]") {
    DryerSummaryInput in;
    in.zones = {standalone_zone(3, "vds", "a", "Chamber A")};
    CHECK_FALSE(summarize_dryers(in).sources[0].offline);
    CHECK_FALSE(all_sources_offline(summarize_dryers(in)));

    in.zones[0].dryer.offline = true;
    CHECK(summarize_dryers(in).sources[0].offline);
    CHECK(all_sources_offline(summarize_dryers(in)));

    in.zones.push_back(box(0, "AMS Box", true));
    CHECK_FALSE(all_sources_offline(summarize_dryers(in)));
    CHECK_FALSE(all_sources_offline(summarize_dryers({})));
}
