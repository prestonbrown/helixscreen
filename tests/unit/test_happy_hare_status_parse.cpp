// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../test_helpers/happy_hare_fixture.h"
#include "happy_hare_status_parse.h"

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using json = nlohmann::json;
using namespace helix;

TEST_CASE("Happy Hare status parse leaves every omitted field unset",
          "[happy_hare][status_parse]") {
    const auto d = happy_hare::parse_mmu_status(json::object());
    for (const bool set : {d.core.gate.has_value(),
                           d.core.tool.has_value(),
                           d.core.filament_loaded.has_value(),
                           d.core.reason_for_pause.has_value(),
                           d.core.action.has_value(),
                           d.core.filament_pos.has_value(),
                           d.core.bowden_progress.has_value(),
                           d.core.has_bypass.has_value(),
                           d.topology.num_units.has_value(),
                           d.topology.gate_counts.has_value(),
                           d.topology.ttg_map.has_value(),
                           d.identity.gate_status.has_value(),
                           d.identity.color_rgb.has_value(),
                           d.identity.vendor.has_value(),
                           d.telemetry.espooler_active.has_value(),
                           d.telemetry.encoder.has_value(),
                           d.telemetry.number_of_toolchanges.has_value(),
                           d.sensors.has_value(),
                           d.drying.has_value(),
                           d.endless_spool_enabled.has_value()}) {
        CHECK_FALSE(set);
    }
}

TEST_CASE("Happy Hare status parse topology reads each gate-count spelling",
          "[happy_hare][status_parse]") {
    using happy_hare::parse_topology;

    CHECK(*parse_topology(json{{"num_gates", "6,4"}}).gate_counts == std::vector<int>{6, 4});
    CHECK(*parse_topology(json{{"num_gates", "6,x,0,4"}}).gate_counts == std::vector<int>{6, 4});
    CHECK(*parse_topology(json{{"num_gates", 8}}).gate_counts == std::vector<int>{8});
    CHECK(*parse_topology(json{{"num_gates", json::array({6, 0, 4})}}).gate_counts ==
          std::vector<int>{6, 4});
    CHECK_FALSE(parse_topology(json{{"num_gates", 0}}).gate_counts);
    CHECK_FALSE(parse_topology(json{{"num_gates", "x"}}).gate_counts);

    // unit_gate_counts wins over num_gates when it names any, and keeps a
    // non-positive entry that num_gates would have dropped.
    CHECK(*parse_topology(json{{"num_gates", "6,4"}, {"unit_gate_counts", json::array({2, 0})}})
               .gate_counts == std::vector<int>{2, 0});
    CHECK(*parse_topology(json{{"num_gates", "6,4"}, {"unit_gate_counts", json::array()}})
               .gate_counts == std::vector<int>{6, 4});

    CHECK(parse_topology(json{{"num_units", 0}}).num_units == 1);
    CHECK(parse_topology(json{{"num_units", 3}, {"unit", 2}}).active_unit == 2);

    // An empty ttg_map is a map, not an absent one.
    const auto empty = parse_topology(json{{"ttg_map", json::array()}});
    REQUIRE(empty.ttg_map);
    CHECK(empty.ttg_map->empty());
    CHECK(*parse_topology(json{{"ttg_map", json::array({1, "x", 0})}}).ttg_map ==
          std::vector<int>{1, 0});
}

// Happy Hare v4 layout

TEST_CASE("Happy Hare layout: v3 publishes per-unit fields but no version",
          "[happy_hare][status_parse][hh_v4]") {
    // v3.4 mmu_machine.get_status(): unit_N objects and num_units, no version.
    const json live = {{"unit_0", {{"name", "ERCF"}, {"selector_type", "LinearSelector"}}},
                       {"num_units", 1}};
    const json settings = {{"mmu", {{"happy_hare_version", 3.42}}}};
    const auto layout = happy_hare::read_machine_layout(settings, live);
    CHECK_FALSE(layout.v4);
    CHECK(layout.version == "3.42"); // v3's own [mmu] happy_hare_version
    CHECK(layout.unit_params_section.empty());
}

TEST_CASE("Happy Hare: a vendor-Other unit is named by the hardware its config defines",
          "[happy_hare][status_parse][hh_v4]") {
    // Bunny Box runs a QIDI Box under Happy Hare as `mmu_vendor: Other`, with no display_name;
    // its config defines a red and white LED per slot as `[led qidi_slot_<n>]`.
    json settings = {{"mmu_machine", {{"mmu_vendor", "Other"}, {"num_gates", 4}}},
                     {"temperature_sensor box1_env", json::object()}};
    for (int i = 0; i < 4; ++i)
        settings["led qidi_slot_" + std::to_string(i)] = json::object();
    const auto units = happy_hare::read_machine_units(settings, json::object());
    REQUIRE(units.size() == 1);
    CHECK(units[0].vendor == "Other");
    CHECK(units[0].family == "QIDI");
    // Happy Hare runs it as "Other": nothing that drives it changes.
    CHECK_FALSE(units[0].gear_rotates_spool);

    // Without those objects an "Other" unit stays unnamed, and a named vendor is its own.
    settings.erase("led qidi_slot_0");
    settings.erase("led qidi_slot_1");
    settings.erase("led qidi_slot_2");
    settings.erase("led qidi_slot_3");
    CHECK(happy_hare::read_machine_units(settings, json::object())[0].family.empty());
    const json ercf = {{"mmu_machine", {{"mmu_vendor", "ERCF"}}},
                       {"led qidi_slot_0", json::object()}};
    CHECK(happy_hare::read_machine_units(ercf, json::object())[0].family.empty());
}

#if HELIX_HAS_TOOL_MAP_EDITOR

#endif // HELIX_HAS_TOOL_MAP_EDITOR

// MMU_HEATER's console report: the only place released Happy Hare states a cycle's time
// and settings. Each string below is Happy Hare's own wording, framed the way Klipper's
// respond_info sends it (one string, every line behind "// "):
//   4.x report:
//   https://github.com/moggieuk/Happy-Hare/blob/8ca59877131cca1ff9be1c3d36676241ff629784/extras/mmu/commands/mmu_heater.py#L230-L321
//   4.x end lines:
//   https://github.com/moggieuk/Happy-Hare/blob/8ca59877131cca1ff9be1c3d36676241ff629784/extras/mmu/unit/mmu_environment_manager.py#L255-L285
//     and #L572-L604, #L864
//   3.x report and end lines:
//   https://github.com/moggieuk/Happy-Hare/blob/883a01198a3ff3bff8fbacfdcdc638e4621a6061/extras/mmu/mmu_environment_manager.py#L307-L330
//     and #L469-L557, #L689-L715, #L865
//   _format_minutes:
//   https://github.com/moggieuk/Happy-Hare/blob/8ca59877131cca1ff9be1c3d36676241ff629784/extras/mmu/commands/mmu_heater.py#L84-L93

namespace {
std::optional<happy_hare::DryingReport> status_report(const std::string& cycle_line) {
    return happy_hare::parse_drying_report("// MMU is in filament drying cycle:\n// " + cycle_line);
}
} // namespace

TEST_CASE("Happy Hare drying report reads a shared heater's cycle",
          "[happy_hare][status_parse][drying_report]") {
    // A start from the console, as a 4.x printer printed it.
    const auto r =
        happy_hare::parse_drying_report("// MMU filament drying cycle started:\n"
                                        "// Drying filaments in gates: 0,1,2,3\n"
                                        "// Cycle time: 5 hours (remaining: 4 hours 59 minutes)\n"
                                        "// Target humidity: 15.0% (current: 17.0%)\n"
                                        "// Drying temp: 35.0\xC2\xB0"
                                        "C (current: 28.5\xC2\xB0"
                                        "C)\n"
                                        "// Venting not operational (heater_vent_interval is 0)");
    REQUIRE(r);
    CHECK(r->gates == std::vector<int>{0, 1, 2, 3});
    CHECK(r->time_min == 300);
    CHECK(r->remaining_min == 299);
    CHECK(r->humidity_target == 15.0f);
    CHECK(r->temp_c == 35.0f);
}

TEST_CASE("Happy Hare drying report reads every duration _format_minutes prints",
          "[happy_hare][status_parse][drying_report]") {
    CHECK(status_report("Cycle time: 1 hour (remaining: 1 minute)")->time_min == 60);
    CHECK(status_report("Cycle time: 1 hour (remaining: 1 minute)")->remaining_min == 1);
    CHECK(status_report("Cycle time: 45 minutes (remaining: <1 minute)")->remaining_min == 0);
    CHECK(status_report("Cycle time: 2 hours 30 minutes (remaining: 2 hours)")->time_min == 150);
    CHECK(status_report("Cycle time: 2 hours 30 minutes (remaining: 2 hours)")->remaining_min ==
          120);
}

TEST_CASE("Happy Hare drying report reads per-gate heaters in both versions' wording",
          "[happy_hare][status_parse][drying_report]") {
    // 3.x spells the humidity target "Humidty".
    const char* humidity = GENERATE("Humidity", "Humidty");
    const auto r = happy_hare::parse_drying_report(
        std::string("// MMU filament drying cycle started:\n"
                    "// Drying filaments in gates: 0,2,3\n"
                    "// Per-gate dryer mode (max concurrent heaters: 2). ") +
        humidity +
        " target 20.0%\n"
        "// Gate 0: Drying PLA 41.0\xC2\xB0"
        "C (target 50.0\xC2\xB0"
        "C), humidity 30.0%, 1 hour 10 minutes remaining\n"
        "// Gate 2: Drying PETG 52.0\xC2\xB0"
        "C (target 65.0\xC2\xB0"
        "C), 3 hours remaining\n"
        "// Gate 3: (complete, final humidity: 12.0%)");
    REQUIRE(r);
    CHECK(r->gates == std::vector<int>{0, 2, 3});
    CHECK(r->humidity_target == 20.0f);
    // The cycle runs until its last gate is done, at the hottest gate's target.
    CHECK(r->remaining_min == 180);
    CHECK(r->temp_c == 65.0f);
    CHECK_FALSE(r->time_min);
}

TEST_CASE("Happy Hare drying report leaves unknown what it cannot read exactly",
          "[happy_hare][status_parse][drying_report]") {
    SECTION("a duration in other words") {
        CHECK_FALSE(status_report("Cycle time: 2 days (remaining: 1 day)")->remaining_min);
        CHECK_FALSE(status_report("Cycle time: 5 hours (remaining: 4.5 hours)")->remaining_min);
        CHECK_FALSE(
            status_report("Cycle time: 5 hours (remaining: 30 minutes 4 hours)")->remaining_min);
        CHECK_FALSE(status_report("Cycle time: 5 hours")->remaining_min);
        CHECK_FALSE(status_report("Cycle time: 5 hours")->time_min);
        // _format_minutes never prints 60 minutes or more beside the hours.
        CHECK_FALSE(status_report("Cycle time: 5 hours (remaining: 75 minutes)")->remaining_min);
        // A count no cycle runs for is not read, nor allowed to overflow.
        CHECK_FALSE(status_report("Cycle time: 99999999999 hours (remaining: 1 hour)")->time_min);
        CHECK_FALSE(status_report("Cycle time: 100000 hours (remaining: 1 hour)")->time_min);
    }
    SECTION("a temperature or humidity in another unit") {
        CHECK_FALSE(status_report("Drying temp: 95.0F (current: 80.0F)")->temp_c);
        CHECK_FALSE(status_report("Target humidity: 15.0 RH")->humidity_target);
    }
    SECTION("no environment sensor: no humidity target") {
        CHECK_FALSE(
            status_report("Environment sensor not available / misconfigured")->humidity_target);
    }
    SECTION("a per-gate cycle with a queued gate has no known end") {
        const auto r =
            happy_hare::parse_drying_report("// MMU filament drying cycle started:\n"
                                            "// Gate 0: Drying PLA 41.0\xC2\xB0"
                                            "C (target 50.0\xC2\xB0"
                                            "C), 1 hour remaining\n"
                                            "// Gate 1: (queued waiting for heater slot, "
                                            "target 65.0\xC2\xB0"
                                            "C)");
        REQUIRE(r);
        CHECK_FALSE(r->remaining_min);
        CHECK(r->temp_c == 65.0f);
    }
    SECTION("a drying gate whose time left is not printed") {
        const auto r = happy_hare::parse_drying_report("// MMU is in filament drying cycle:\n"
                                                       "// Gate 0: , 2 hours remaining\n"
                                                       "// Gate 1: , humidity 30.0%");
        REQUIRE(r);
        CHECK_FALSE(r->remaining_min);
        CHECK_FALSE(r->temp_c);
    }
}

TEST_CASE("Happy Hare bowden lengths: v4 per unit by global gate, v3 as one list",
          "[happy_hare][status_parse][hh_multi_unit]") {
    const json fx = test::load_happy_hare_fixture("happy_hare_v4_two_unit.json");
    const auto units = happy_hare::read_machine_units(fx["configfile_settings"], fx["mmu_machine"]);
    REQUIRE(units.size() == 2);

    // Happy Hare 4 keeps one list per unit, indexed by the unit's own gates; a gate
    // never calibrated holds -1.
    const json v4 = {{"mmu_ercf_bowden_lengths", {610.5, 612, 611, -1, 609, 608}},
                     {"mmu_bt_bowden_lengths", {450, 451.5, 452, 453}}};
    const auto lengths = happy_hare::read_bowden_lengths(v4, units);
    REQUIRE(lengths.size() == 10);
    CHECK(lengths[0] == Catch::Approx(610.5f));
    CHECK(lengths[3] == Catch::Approx(-1.0f));
    CHECK(lengths[5] == Catch::Approx(608.0f));
    CHECK(lengths[6] == Catch::Approx(450.0f));
    CHECK(lengths[7] == Catch::Approx(451.5f));
    CHECK(lengths[9] == Catch::Approx(453.0f));

    // One unit calibrated: the other's gates read uncalibrated.
    const auto partial = happy_hare::read_bowden_lengths(
        json{{"mmu_bt_bowden_lengths", {450, 451, 452, 453}}}, units);
    REQUIRE(partial.size() == 10);
    CHECK(partial[0] == Catch::Approx(-1.0f));
    CHECK(partial[8] == Catch::Approx(452.0f));

    // Happy Hare 3: one list for the whole MMU.
    const json v3_settings = {{"mmu_machine", {{"selector_type", "LinearSelector"}}}};
    const auto v3_units = happy_hare::read_machine_units(v3_settings, json::object());
    const auto v3 = happy_hare::read_bowden_lengths(
        json{{"mmu_calibration_bowden_lengths", {700, 701, 702}}}, v3_units);
    CHECK(v3 == std::vector<float>{700.0f, 701.0f, 702.0f});

    CHECK(happy_hare::read_bowden_lengths(json::object(), units).empty());

    // Klipper's save_variables lowercases every key; the unit keeps its name as published.
    auto upper = units;
    upper[0].name = "ERCF";
    const auto from_upper = happy_hare::read_bowden_lengths(v4, upper);
    REQUIRE(from_upper.size() == 10);
    CHECK(from_upper[0] == Catch::Approx(610.5f));
    CHECK(upper[0].name == "ERCF");
}
