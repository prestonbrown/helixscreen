// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// The hardware fingerprint gates the side effects of discovery: a reconnect with unchanged
// hardware skips them.

#include "hardware_fingerprint.h"
#include "printer_discovery.h"

#include <string>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using namespace helix;

namespace {

/// The baseline hardware plus @p extra, without the object @p drop.
PrinterDiscovery discovery(std::initializer_list<const char*> extra = {},
                           const char* drop = nullptr) {
    nlohmann::json objects = nlohmann::json::array();
    for (const char* o :
         {"extruder", "heater_bed", "heater_generic chamber", "fan", "heater_fan hotend_fan",
          "controller_fan controller_fan", "temperature_sensor chamber_sensor", "neopixel case_led",
          "gcode_macro HELIX_BED_MESH_IF_NEEDED", "gcode_macro CLEAN_NOZZLE", "bed_mesh", "probe",
          "quad_gantry_level"}) {
        if (drop == nullptr || std::string(o) != drop) {
            objects.push_back(o);
        }
    }
    for (const char* o : extra) {
        objects.push_back(o);
    }
    PrinterDiscovery hw;
    hw.parse_objects(objects);
    hw.set_hostname("voron-350");
    hw.set_mcu("stm32f446");
    hw.set_kinematics("corexy");
    return hw;
}

} // namespace

TEST_CASE("Hardware fingerprint is order-independent", "[hardware_fingerprint]") {
    // Klipper doesn't guarantee a stable object-list order across reconnects.
    PrinterDiscovery shuffled;
    shuffled.parse_objects(nlohmann::json::array(
        {"quad_gantry_level", "probe", "bed_mesh", "gcode_macro CLEAN_NOZZLE",
         "gcode_macro HELIX_BED_MESH_IF_NEEDED", "neopixel case_led",
         "temperature_sensor chamber_sensor", "controller_fan controller_fan",
         "heater_fan hotend_fan", "fan", "heater_generic chamber", "heater_bed", "extruder"}));
    shuffled.set_hostname("voron-350");
    shuffled.set_mcu("stm32f446");
    shuffled.set_kinematics("corexy");

    REQUIRE(compute_hardware_fingerprint(discovery()) == compute_hardware_fingerprint(shuffled));
}

TEST_CASE("Hardware fingerprint changes with every added or swapped object",
          "[hardware_fingerprint]") {
    // compute_hardware_fingerprint() names no filament system: each inventory list and
    // detection fact reaches it through filament_system_inventories() / _facts().
    const size_t plain = compute_hardware_fingerprint(discovery());
    for (const char* added : {"extruder1", "fan_generic aux_fan", "gcode_macro PURGE_LINE"}) {
        INFO(added);
        CHECK(compute_hardware_fingerprint(discovery({added})) != plain);
    }
    CHECK(compute_hardware_fingerprint(discovery({"z_tilt"}, "quad_gantry_level")) != plain);
    CHECK(compute_hardware_fingerprint(discovery(
              {"AFC", "AFC_stepper lane0", "AFC_stepper lane1", "AFC_hub AFC_hub"})) != plain);

    const size_t afc = compute_hardware_fingerprint(discovery({"AFC"}));
    for (const char* added : {"AFC_extruder extruder", "AFC_buffer TN", "AFC_unit Turtle_1",
                              "zmod_afclite", "filament_detect"}) {
        INFO(added);
        CHECK(compute_hardware_fingerprint(discovery({"AFC", added})) != afc);
    }
}

TEST_CASE("Hardware fingerprint follows identity, not volatile fields", "[hardware_fingerprint]") {
    using Change = void (*)(PrinterDiscovery&);
    const Change none = [](PrinterDiscovery&) {};
    const Change kalico = [](PrinterDiscovery& hw) { hw.set_is_kalico(true); };
    const struct {
        const char* name;
        Change a, b;
        bool differs;
    } rows[] = {
        {"hostname", none, [](PrinterDiscovery& hw) { hw.set_hostname("voron-500"); }, true},
        {"kinematics", none, [](PrinterDiscovery& hw) { hw.set_kinematics("cartesian"); }, true},
        {"firmware", none, kalico, true},
        {"same firmware", kalico, kalico, false},
        // A firmware_restart reports a new software_version with no hardware change.
        {"software version",
         [](PrinterDiscovery& hw) { hw.set_software_version("v0.12.0-108-gabc1234"); },
         [](PrinterDiscovery& hw) { hw.set_software_version("v0.12.0-109-gdef5678"); }, false},
        // Filled in from bed_mesh bounds, which come and go across reconnects.
        {"build volume",
         [](PrinterDiscovery& hw) {
             BuildVolume v{};
             v.x_max = v.y_max = v.z_max = 350;
             hw.set_build_volume(v);
         },
         [](PrinterDiscovery& hw) {
             BuildVolume v{};
             v.x_max = v.y_max = v.z_max = 150;
             hw.set_build_volume(v);
         },
         false},
        // The raw list is for debugging; only the parsed components count.
        {"object list order",
         [](PrinterDiscovery& hw) { hw.set_printer_objects({"extruder", "fan"}); },
         [](PrinterDiscovery& hw) { hw.set_printer_objects({"fan", "extruder"}); }, false},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        auto a = discovery();
        auto b = discovery();
        row.a(a);
        row.b(b);
        CHECK((compute_hardware_fingerprint(a) != compute_hardware_fingerprint(b)) == row.differs);
    }
}
