// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../lvgl_test_fixture.h"
#include "ams_backend.h"
#include "ams_types.h"
#include "hardware_inventory.h"
#include "moonraker_client_mock.h"
#include "printer_discovery.h"
#include "printer_hardware.h"
#include "test_helpers/mock_client_subclass.h"

#include <algorithm>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using helix::AmsType;

// Which bare filament-sensor names each backend owns (#1054), including the ones without
// a filament-system keyword, such as Happy Hare's "extruder".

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

TEST_CASE("backend-managed sensor: each backend owns its own names and no others",
          "[ams][sensor-ownership]") {
    struct Row {
        AmsType type;
        std::vector<std::string> owned;
        std::vector<std::string> not_owned;
    };
    const Row rows[] = {
        {AmsType::HAPPY_HARE,
         {"extruder", "toolhead", "filament_tension", "filament_compression",
          // v3 and v4 per-gate names.
          "mmu_pre_gate_0", "mmu_entry_0", "mmu_exit_3"},
         {"my_runout", "door_sensor", "tool_start", "tool_end"}},
        // Fixed, per-lane, per-buffer and per-AFC_extruder sensors, and the HTLF home pin.
        // With `pin_tool_start: virtual` a toggle of <extruder>_tool_start would rewrite
        // AFC's load state.
        {AmsType::AFC,
         {"tool_start", "tool_end", "lane1_prep", "lane1_load", "lane1_selector", "lane2_prep",
          "lane2_load", "lane2_selector", "TN_expanded", "TN_compressed", "anything_home_pin",
          "turtle1_home_pin", "extruder_tool_start", "extruder_tool_end", "extruder1_tool_start",
          "extruder1_tool_end"},
         {"xyz_prep", "xyz_load", "toolhead", "filament_tension", "extruder2_tool_start",
          "extruder2_tool_end", "extruder_runout"}},
        {AmsType::AD5X_IFS,
         {"ifs_motion_sensor", "head_switch_sensor", "_ifs_port_sensor_1", "_ifs_port_sensor_4",
          "_ifs_motion_sensor_2"},
         {"head_runout", "ifs_port_sensor_1"}},
        {AmsType::CFS, {"filament_sensor"}, {"extruder", "toolhead", "tool_start"}},
        {AmsType::ACE, {}, {"filament_sensor", "extruder", "toolhead", "tool_start"}},
        {AmsType::TOOL_CHANGER, {}, {"filament_sensor", "extruder", "toolhead", "tool_start"}},
    };
    for (const Row& row : rows) {
        CAPTURE(static_cast<int>(row.type));
        const auto hw = make_discovery(row.type);
        REQUIRE(hw.mmu_type() == row.type);
        for (const auto& name : row.owned) {
            CAPTURE(name);
            CHECK(is_ams(name, hw));
        }
        for (const auto& name : row.not_owned) {
            CAPTURE(name);
            CHECK_FALSE(is_ams(name, hw));
        }
    }
}

// The discovery sequence records accelerometer configfile sections (#1262)

using namespace helix;

namespace {

/// Runs the REAL discovery sequence: MoonrakerClientMock overrides
/// discover_printer() with a shortcut, so the base implementation is called
/// directly while send_jsonrpc() still dispatches through the mock.
class AccelDiscoveryClient : public helix::testing::MockClientSubclass {
  public:
    using MockClientSubclass::MockClientSubclass;

    void discover_printer_real() {
        MoonrakerClient::discover_printer([]() {}, [](const std::string&) {});
    }
};

} // namespace

TEST_CASE("Discovery sequence's configfile arm records accelerometer sections", "[sensors][1262]") {
    LVGLTestFixture fixture;
    helix::testing::ShutdownFirst<AccelDiscoveryClient> client(
        MoonrakerClientMock::PrinterType::VORON_24);
    client.set_klippy_state(MoonrakerClientMock::KlippyState::READY);

    client.discover_printer_real();

    const auto sections = client.hardware().sections_of({helix::hw::ObjectKind::Accelerometer});
    CHECK(std::find(sections.begin(), sections.end(), "adxl345") != sections.end());
}
