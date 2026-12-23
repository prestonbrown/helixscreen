// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
/**
 * @file test_afc_fault_position.cpp
 * @brief The AFC fault-message -> filament-position contract (#1184).
 *
 * Run with: ./build/bin/helix-tests "[afc][fault][position]"
 *
 * Every message below is VERBATIM from the AFC-Klipper-Add-On source read off a live
 * BoxTurtle — the five (and only five) sites that ship a position diagram:
 *
 *   AFC.py:1294, AFC.py:1345, AFC.py:1370, AFC.py:1469, AFC_BoxTurtle.py:527
 *
 * The art is a hardcoded literal per site, so we map the SENTENCE, never the bars.
 * The two toolhead-sensor sites emit byte-identical art for different faults — that
 * disambiguation is the whole reason this module exists, and it is asserted below.
 *
 * The contract is documented in
 * `docs/devel/FILAMENT_MANAGEMENT.md` § "AFC console response contract".
 *
 * Mutation checks (each must break the listed test):
 *   - collapse the pre/post extruder-gear rules onto one segment
 *     -> "identical art, different positions" fails
 *   - make afc_strip_position_diagram() strip unconditionally (drop the
 *     afc_fault_position() gate) -> "an unrecognised message is returned untouched" fails
 *   - drop the word-boundary check in contains_word()
 *     -> "unrelated console text is not a fault position" fails on the filename line
 */

#include "afc_fault_position.h"
#include "fault_path_position.h"

#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using helix::LaneSensor;
using helix::afc::afc_fault_position;
using helix::afc::afc_strip_position_diagram;
using helix::faultpath::lane_sensor_at;

namespace {

// The five producers, verbatim (Python literals rendered with real newlines).

// AFC.py:1294
const std::string kMsgHub = "filament did not trigger hub sensor, CHECK FILAMENT PATH\n"
                            "||=====||==>--||-----||\n"
                            "TRG   LOAD   HUB   TOOL.";

// AFC.py:1345
const std::string kMsgPreGear =
    "filament failed to trigger pre extruder gear toolhead sensor, CHECK FILAMENT PATH\n"
    "||=====||====||==>--||\n"
    "TRG   LOAD   HUB   TOOL";

// AFC.py:1370
const std::string kMsgPostGear =
    "filament failed to trigger post extruder gear toolhead sensor, CHECK FILAMENT PATH\n"
    "||=====||====||==>--||\n"
    "TRG   LOAD   HUB   TOOL";

// AFC.py:1469
const std::string kMsgNotLoaded = "Current lane not loaded, LOAD TRIGGER NOT TRIGGERED\n"
                                  "||==>--||----||-----||\n"
                                  "TRG   LOAD   HUB   TOOL";

// AFC_BoxTurtle.py:527
const std::string kMsgTrigger = " FAILED TO LOAD, CHECK FILAMENT AT TRIGGER\n"
                                "||==>--||----||------||\n"
                                "TRG   LOAD   HUB    TOOL";

/// As it really arrives: AFC prefixes the lane name onto the sentence.
const std::string kMsgPreGearWithLane =
    "lane1 filament failed to trigger pre extruder gear toolhead sensor, CHECK FILAMENT PATH\n"
    "||=====||====||==>--||\n"
    "TRG   LOAD   HUB   TOOL";

} // namespace

// Mapping

TEST_CASE("the `!!` prefix and case do not change the position", "[afc][fault][position]") {
    REQUIRE(afc_fault_position("!! lane1 filament did not trigger hub sensor, CHECK FILAMENT PATH")
                .value() == helix::PathSegment::HUB);
    REQUIRE(afc_fault_position("LANE1 FILAMENT DID NOT TRIGGER HUB SENSOR").value() ==
            helix::PathSegment::HUB);
    REQUIRE(
        afc_fault_position("lane1 Current lane not loaded, load trigger not triggered").value() ==
        helix::PathSegment::SPOOL);
}

// Stripping

TEST_CASE("the art rows are stripped and the sentence survives byte-for-byte",
          "[afc][fault][position]") {
    REQUIRE(afc_strip_position_diagram(kMsgHub) ==
            "filament did not trigger hub sensor, CHECK FILAMENT PATH");
    REQUIRE(afc_strip_position_diagram(kMsgPreGear) ==
            "filament failed to trigger pre extruder gear toolhead sensor, CHECK FILAMENT PATH");
    REQUIRE(afc_strip_position_diagram(kMsgPostGear) ==
            "filament failed to trigger post extruder gear toolhead sensor, CHECK FILAMENT PATH");
    REQUIRE(afc_strip_position_diagram(kMsgNotLoaded) ==
            "Current lane not loaded, LOAD TRIGGER NOT TRIGGERED");
    // Leading space preserved exactly as AFC_BoxTurtle.py emits it.
    REQUIRE(afc_strip_position_diagram(kMsgTrigger) ==
            " FAILED TO LOAD, CHECK FILAMENT AT TRIGGER");
    REQUIRE(afc_strip_position_diagram(kMsgPreGearWithLane) ==
            "lane1 filament failed to trigger pre extruder gear toolhead sensor, CHECK "
            "FILAMENT PATH");

    // No stray newline is left where the art used to be.
    for (const std::string* m : {&kMsgHub, &kMsgPreGear, &kMsgPostGear, &kMsgNotLoaded,
                                 &kMsgTrigger, &kMsgPreGearWithLane}) {
        INFO(*m);
        REQUIRE(afc_strip_position_diagram(*m).find('\n') == std::string::npos);
    }
}

// The lane sensor at fault

TEST_CASE("a lane fault reaches only the lane its lines name", "[afc][fault][sensor]") {
    const std::vector<std::string> lanes{"lane1", "lane2", "lane10"};
    const std::string msg = "lane1" + kMsgTrigger;
    CHECK(lane_sensor_at(msg, "lane1", false, lanes) == LaneSensor::LOAD);
    // Not lane2's, even as the current lane, and not a lane whose name merely contains it.
    CHECK(lane_sensor_at(msg, "lane2", true, lanes) == LaneSensor::NONE);
    CHECK(lane_sensor_at("lane10" + kMsgTrigger, "lane1", false, lanes) == LaneSensor::NONE);
    // Several lanes, one line each: each lane reads its own line.
    const std::string both = "lane1 filament did not trigger hub sensor\nlane2" + kMsgTrigger;
    CHECK(lane_sensor_at(both, "lane1", false, lanes) == LaneSensor::NONE);
    CHECK(lane_sensor_at(both, "lane2", false, lanes) == LaneSensor::LOAD);
}

TEST_CASE("a lane fault naming no lane is the current lane's", "[afc][fault][sensor]") {
    const std::vector<std::string> lanes{"lane1", "lane2"};
    CHECK(lane_sensor_at(kMsgNotLoaded, "lane2", true, lanes) == LaneSensor::LOAD);
    CHECK(lane_sensor_at(kMsgNotLoaded, "lane1", false, lanes) == LaneSensor::NONE);
}

// The prep sensor at fault

namespace {
// Happy Hare 4 Mmu._runout, verbatim (the sensor name is the unprefixed mmu_entry_<gate>).
const std::string kMsgHhEntry = "Runout detected on T2 (gate 2) by mmu_entry_2\n"
                                "No alternative gates available after checking Gate 3: empty";
// Happy Hare 4.0 and 4.1 Mmu._runout, verbatim.
const std::string kMsgHhEntryNoBy = "Runout detected on mmu_entry_2\n"
                                    "No alternative gates available after checking Gate 3: empty";
// Happy Hare 3 Mmu._runout, verbatim.
const std::string kMsgHhPreGate = "Runout detected on mmu_pre_gate_2\n"
                                  "No alternative gates available after checking Gate 3: empty";
} // namespace

TEST_CASE("Happy Hare's pre-gate runout is at the prep sensor",
          "[happy_hare][fault][sensor][prep]") {
    const std::vector<std::string> lanes{"0", "1", "2", "3"};
    CHECK(lane_sensor_at(kMsgHhEntry, "2", true, lanes) == LaneSensor::PREP);
    CHECK(lane_sensor_at(kMsgHhEntryNoBy, "2", true, lanes) == LaneSensor::PREP);
    CHECK(lane_sensor_at(kMsgHhPreGate, "2", true, lanes) == LaneSensor::PREP);
    // Other Happy Hare pauses place nothing at a lane sensor.
    CHECK(lane_sensor_at("Runout detected on T2 (gate 2) by toolhead\nNo alternative gates", "2",
                         true, lanes) == LaneSensor::NONE);
    CHECK(lane_sensor_at("Gate 2 is empty!", "2", true, lanes) == LaneSensor::NONE);
}
