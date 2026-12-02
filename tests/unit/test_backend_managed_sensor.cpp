// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// Oracle tests for backend-owned filament-sensor ownership (#1054).
//
// Each backend recognizes its own conventionally-named filament sensors (the
// ones that do NOT carry an AMS keyword in their name, e.g. Happy Hare's bare
// "extruder"/"toolhead"), so PrinterHardware::is_ams_sensor() needs no switch
// on AmsType and a new backend never edits printer_hardware.
//
// These tests pin the EXACT set of bare sensor names each backend recognizes so
// the per-backend predicate cannot silently regress
// runout/error detection. The substring fallback (keyword-bearing names) is the
// type-independent path and is exercised separately.

#include "ams_backend.h"
#include "ams_types.h"
#include "hardware_inventory.h"
#include "printer_discovery.h"
#include "printer_hardware.h"

#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using helix::AmsType;

namespace {

// Build a discovery whose mmu_type() == `type`, with the minimum object list to
// trigger detection. For AFC we also feed real lane + buffer objects so the
// per-lane / per-buffer sensor patterns resolve against discovered names.
helix::PrinterDiscovery make_discovery(AmsType type) {
    helix::PrinterDiscovery hw;
    nlohmann::json objects = nlohmann::json::array();
    switch (type) {
    case AmsType::HAPPY_HARE:
        objects = {"mmu", "mmu_encoder mmu_encoder", "extruder", "heater_bed", "gcode_move"};
        break;
    case AmsType::AFC:
        // lane1/lane2, a buffer named "TN" and two AFC extruders so <lane>_*,
        // <buffer>_* and <extruder>_tool_* resolve.
        objects = {"AFC",
                   "AFC_stepper lane1",
                   "AFC_stepper lane2",
                   "AFC_buffer TN",
                   "AFC_extruder extruder",
                   "AFC_extruder extruder1",
                   "extruder",
                   "extruder1",
                   "heater_bed",
                   "gcode_move"};
        break;
    case AmsType::CFS:
        objects = {"box", "extruder", "heater_bed", "gcode_move"};
        break;
    case AmsType::AD5X_IFS:
        objects = {"filament_motion_sensor ifs_motion_sensor", "extruder", "heater_bed",
                   "gcode_move"};
        break;
    case AmsType::ACE:
        objects = {"ace", "extruder", "heater_bed", "gcode_move"};
        break;
    case AmsType::TOOL_CHANGER:
        objects = {"toolchanger", "tool T0", "tool T1", "extruder", "extruder1", "heater_bed"};
        break;
    case AmsType::QIDI_BOX:
        objects = {"box_stepper slot0", "box_stepper slot1", "extruder", "heater_bed"};
        break;
    case AmsType::SNAPMAKER:
        objects = {"filament_detect", "extruder", "heater_bed", "gcode_move"};
        break;
    default:
        objects = {"extruder", "heater_bed", "gcode_move"};
        break;
    }
    hw.parse_objects(objects);
    return hw;
}

// A discovery with NO MMU (plain printer) — used to assert that backend-named
// sensors stay visible when no AMS is detected.
helix::PrinterDiscovery make_no_mmu_discovery() {
    helix::PrinterDiscovery hw;
    nlohmann::json objects = nlohmann::json::array({"extruder", "heater_bed", "gcode_move"});
    hw.parse_objects(objects);
    return hw;
}

bool is_ams(const std::string& bare, const helix::PrinterDiscovery& d) {
    // Sensors are usually fully prefixed in the wild; the switch strips the
    // "filament_switch_sensor " / "filament_motion_sensor " prefix. Feed the
    // switch-sensor prefix so the strip path is exercised, matching production.
    return PrinterHardware::is_ams_sensor("filament_switch_sensor " + bare, d,
                                          /*filament_hardware_absent=*/false);
}

} // namespace

// ---------------------------------------------------------------------------
// Happy Hare: bare extruder / toolhead / filament_tension / filament_compression
// ---------------------------------------------------------------------------
TEST_CASE("backend-managed sensor: Happy Hare named sensors", "[ams][sensor-ownership]") {
    auto hh = make_discovery(AmsType::HAPPY_HARE);
    REQUIRE(hh.mmu_type() == AmsType::HAPPY_HARE);

    CHECK(is_ams("extruder", hh));
    CHECK(is_ams("toolhead", hh));
    CHECK(is_ams("filament_tension", hh));
    CHECK(is_ams("filament_compression", hh));
    // v3 and v4 per-gate names.
    CHECK(is_ams("mmu_pre_gate_0", hh));
    CHECK(is_ams("mmu_entry_0", hh));
    CHECK(is_ams("mmu_exit_3", hh));

    // Names HH does NOT own (and that carry no AMS keyword) stay visible.
    CHECK_FALSE(is_ams("my_runout", hh));
    CHECK_FALSE(is_ams("door_sensor", hh));
    // AFC-only names are NOT owned by HH.
    CHECK_FALSE(is_ams("tool_start", hh));
    CHECK_FALSE(is_ams("tool_end", hh));
}

// ---------------------------------------------------------------------------
// AFC: tool_start/tool_end, <lane>_prep/_load/_selector,
//      <buffer>_expanded/_compressed, *_home_pin
// ---------------------------------------------------------------------------
TEST_CASE("backend-managed sensor: AFC named + per-lane + per-buffer sensors",
          "[ams][sensor-ownership]") {
    auto afc = make_discovery(AmsType::AFC);
    REQUIRE(afc.mmu_type() == AmsType::AFC);
    REQUIRE(afc.afc_lane_names().size() == 2);

    // Fixed extruder sensors.
    CHECK(is_ams("tool_start", afc));
    CHECK(is_ams("tool_end", afc));

    // Per-lane sensors for each discovered lane.
    for (const auto& lane : afc.afc_lane_names()) {
        CHECK(is_ams(lane + "_prep", afc));
        CHECK(is_ams(lane + "_load", afc));
        CHECK(is_ams(lane + "_selector", afc));
    }

    // Per-buffer sensors for each discovered buffer.
    REQUIRE_FALSE(afc.afc_buffer_names().empty());
    for (const auto& buf : afc.afc_buffer_names()) {
        CHECK(is_ams(buf + "_expanded", afc));
        CHECK(is_ams(buf + "_compressed", afc));
    }

    // HTLF home-pin suffix, regardless of unit name.
    CHECK(is_ams("anything_home_pin", afc));
    CHECK(is_ams("turtle1_home_pin", afc));

    // A per-lane sensor for a lane name that is NOT discovered (and carries no
    // AMS keyword) is NOT owned — only the discovered lanes' sensors match.
    CHECK_FALSE(is_ams("xyz_prep", afc));
    CHECK_FALSE(is_ams("xyz_load", afc));
    // HH-only names are NOT owned by AFC.
    CHECK_FALSE(is_ams("toolhead", afc));
    CHECK_FALSE(is_ams("filament_tension", afc));
}

// A Box Turtle's object list as Klipper publishes it. AFC_hub registers its
// switch as <hub>_Hub, and AFC itself registers quiet_mode; neither is a runout
// sensor the user may toggle.
TEST_CASE("backend-managed sensor: AFC hub and quiet_mode switches on a Box Turtle",
          "[ams][sensor-ownership]") {
    helix::PrinterDiscovery afc;
    afc.parse_objects(nlohmann::json::array({"AFC",
                                             "filament_switch_sensor extruder_tool_start",
                                             "filament_switch_sensor extruder_tool_end",
                                             "AFC_extruder extruder",
                                             "filament_switch_sensor Turtle_1_expanded",
                                             "filament_switch_sensor Turtle_1_compressed",
                                             "AFC_buffer Turtle_1",
                                             "AFC_BoxTurtle Turtle_1",
                                             "filament_switch_sensor lane1_prep",
                                             "filament_switch_sensor lane1_load",
                                             "AFC_stepper lane1",
                                             "filament_switch_sensor Turtle_1_Hub",
                                             "AFC_hub Turtle_1",
                                             "AFC_hub Ace2_1_hub",
                                             "filament_switch_sensor Ace2_1_hub_Hub",
                                             "filament_switch_sensor virtual_bypass",
                                             "filament_switch_sensor quiet_mode",
                                             "extruder",
                                             "heater_bed",
                                             "gcode_move"}));
    REQUIRE(afc.mmu_type() == AmsType::AFC);

    // AFC claims its hubs' switches by the hub names it publishes.
    CHECK(helix::AmsBackend::sensor_belongs_to_backend(AmsType::AFC, "Turtle_1_Hub", afc));
    CHECK(helix::AmsBackend::sensor_belongs_to_backend(AmsType::AFC, "Ace2_1_hub_Hub", afc));
    CHECK_FALSE(helix::AmsBackend::sensor_belongs_to_backend(AmsType::AFC, "Other_Hub", afc));

    // Settings and the hardware inventory both leave quiet_mode out.
    CHECK(is_ams("quiet_mode", afc));
    CHECK(helix::inventory::is_ams_owned("filament_switch_sensor quiet_mode",
                                         helix::inventory::Kind::FilamentSensor, afc));
    // A plain printer's switch of that name is its own.
    CHECK_FALSE(is_ams("quiet_mode", make_no_mmu_discovery()));
}

// AFC registers each [AFC_extruder <name>]'s toolhead sensors as
// <name>_tool_start / <name>_tool_end. With `pin_tool_start: virtual` the
// tool_start entry is a software switch whose ENABLE means "filament is loaded",
// so a generic sensor toggle would rewrite AFC's toolhead load state.
TEST_CASE("backend-managed sensor: AFC per-extruder toolhead sensors", "[ams][sensor-ownership]") {
    auto afc = make_discovery(AmsType::AFC);
    REQUIRE(afc.mmu_type() == AmsType::AFC);
    REQUIRE(afc.afc_extruder_names() == std::vector<std::string>{"extruder", "extruder1"});

    for (const auto& ext : afc.afc_extruder_names()) {
        CHECK(is_ams(ext + "_tool_start", afc));
        CHECK(is_ams(ext + "_tool_end", afc));
    }

    // An extruder AFC does not manage keeps its sensors visible.
    CHECK_FALSE(is_ams("extruder2_tool_start", afc));
    CHECK_FALSE(is_ams("extruder2_tool_end", afc));
    // Other suffixes on a managed extruder are not AFC's.
    CHECK_FALSE(is_ams("extruder_runout", afc));

    // Without an MMU nothing is suppressed, whatever the name.
    auto plain = make_no_mmu_discovery();
    CHECK_FALSE(is_ams("extruder_tool_start", plain));
}

// ---------------------------------------------------------------------------
// AD5X IFS: ifs_motion_sensor, head_switch_sensor,
//           _ifs_port_sensor_N, _ifs_motion_sensor_N
// ---------------------------------------------------------------------------
TEST_CASE("backend-managed sensor: AD5X IFS named sensors", "[ams][sensor-ownership]") {
    auto ifs = make_discovery(AmsType::AD5X_IFS);
    REQUIRE(ifs.mmu_type() == AmsType::AD5X_IFS);

    CHECK(is_ams("ifs_motion_sensor", ifs));
    CHECK(is_ams("head_switch_sensor", ifs));
    CHECK(is_ams("_ifs_port_sensor_1", ifs));
    CHECK(is_ams("_ifs_port_sensor_4", ifs));
    CHECK(is_ams("_ifs_motion_sensor_2", ifs));

    // Not owned.
    CHECK_FALSE(is_ams("head_runout", ifs));
    CHECK_FALSE(is_ams("ifs_port_sensor_1", ifs)); // missing leading underscore
}

// ---------------------------------------------------------------------------
// CFS: bare "filament_sensor"
// ---------------------------------------------------------------------------
TEST_CASE("backend-managed sensor: CFS toolhead sensor", "[ams][sensor-ownership]") {
    auto cfs = make_discovery(AmsType::CFS);
    REQUIRE(cfs.mmu_type() == AmsType::CFS);

    CHECK(is_ams("filament_sensor", cfs));

    // CFS owns only that one bare name.
    CHECK_FALSE(is_ams("extruder", cfs));
    CHECK_FALSE(is_ams("toolhead", cfs));
    CHECK_FALSE(is_ams("tool_start", cfs));
}

TEST_CASE("backend-managed sensor: a named claim lapses once the backend reports no hardware",
          "[ams][sensor-ownership][1904]") {
    auto cfs = make_discovery(AmsType::CFS);
    REQUIRE(cfs.mmu_type() == AmsType::CFS);
    REQUIRE(PrinterHardware::is_ams_sensor("filament_switch_sensor filament_sensor", cfs, false));

    CHECK_FALSE(PrinterHardware::is_ams_sensor("filament_switch_sensor filament_sensor", cfs,
                                               /*filament_hardware_absent=*/true));
    // A name that says filament system is one whatever the backend reports.
    CHECK(PrinterHardware::is_ams_sensor("filament_switch_sensor lane1", cfs, true));
}

// ---------------------------------------------------------------------------
// Backends with NO named-sensor case in the switch (default → substring only).
// "filament_sensor" must NOT be suppressed for these; "extruder" must NOT be.
// ---------------------------------------------------------------------------
TEST_CASE("backend-managed sensor: ACE/ToolChanger have no named-sensor ownership",
          "[ams][sensor-ownership]") {
    for (AmsType t : {AmsType::ACE, AmsType::TOOL_CHANGER}) {
        auto d = make_discovery(t);
        // These backends recognized no bare named sensors in the original switch.
        CHECK_FALSE(is_ams("filament_sensor", d)); // CFS-only name, not owned here
        CHECK_FALSE(is_ams("extruder", d));        // HH-only name, not owned here
        CHECK_FALSE(is_ams("toolhead", d));
        CHECK_FALSE(is_ams("tool_start", d)); // AFC-only name, not owned here
    }
}

// ---------------------------------------------------------------------------
// Substring fallback is type-independent and fires even with NO MMU detected.
// This path is unchanged by the refactor — guard it so we don't regress it.
// ---------------------------------------------------------------------------
TEST_CASE("backend-managed sensor: keyword substring path is type-independent",
          "[ams][sensor-ownership]") {
    auto none = make_no_mmu_discovery();
    REQUIRE_FALSE(none.has_mmu());

    // Keyword-bearing names are AMS sensors regardless of detected backend.
    CHECK(PrinterHardware::is_ams_sensor("filament_switch_sensor lane1", none, false));
    CHECK(PrinterHardware::is_ams_sensor("filament_switch_sensor mmu_gate", none, false));
    CHECK(PrinterHardware::is_ams_sensor("filament_switch_sensor afc_whatever", none, false));
    CHECK(PrinterHardware::is_ams_sensor("filament_switch_sensor gate_2", none, false));
    CHECK(PrinterHardware::is_ams_sensor("filament_switch_sensor hub_sensor", none, false));

    // Backend-named sensors WITHOUT a keyword stay visible when no MMU detected
    // (a plain printer's "extruder" runout switch must not be hidden).
    CHECK_FALSE(PrinterHardware::is_ams_sensor("filament_switch_sensor extruder", none, false));
    CHECK_FALSE(PrinterHardware::is_ams_sensor("filament_switch_sensor toolhead", none, false));
    CHECK_FALSE(
        PrinterHardware::is_ams_sensor("filament_switch_sensor filament_sensor", none, false));
}

TEST_CASE("backend-managed sensor: each system's own keywords, with nothing detected",
          "[ams][sensor-ownership]") {
    auto none = make_no_mmu_discovery();
    REQUIRE_FALSE(none.has_mmu());

    for (const char* bare :
         {"ercf_gear", "tradrack_sel", "boxturtle_1", "happy_sensor", "hare_sensor", "AFC_prep"}) {
        CAPTURE(bare);
        CHECK(PrinterHardware::is_ams_sensor(std::string("filament_switch_sensor ") + bare, none,
                                             false));
    }
    // The question itself is the backends' and type-independent.
    CHECK(helix::AmsBackend::sensor_name_names_filament_system("ercf_gear"));
    CHECK(helix::AmsBackend::sensor_name_names_filament_system("my_afc_hub"));
    CHECK_FALSE(helix::AmsBackend::sensor_name_names_filament_system("runout"));
}
