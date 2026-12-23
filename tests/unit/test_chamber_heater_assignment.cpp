// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "chamber_heater_assignment.h"
#include "printer_discovery.h"

#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using helix::PrinterDiscovery;
using helix::chamber::resolve_heater;
using helix::chamber::resolve_sensor;

namespace {

PrinterDiscovery discovered(const std::vector<std::string>& objects) {
    PrinterDiscovery hw;
    // An empty list stands for a printer Klipper has not reported yet.
    if (!objects.empty()) {
        hw.parse_objects(nlohmann::json(objects));
    }
    return hw;
}

enum class Kind { Heater, Sensor };

struct Row {
    const char* name;
    Kind kind;
    std::vector<std::string> objects;
    const char* assignment;
    const char* resolved; // empty: none
};

} // namespace

TEST_CASE("chamber heater and sensor resolve from the assignment and the reported objects",
          "[chamber][assignment]") {
    // The name a model preset seeds before anything has checked the printer has the heater,
    // and a sensor name an older preset seeded that the config no longer uses.
    const char* const preset = "heater_generic chamber_heater";
    const char* const stale = "temperature_sensor box";
    const char* const sensor = "temperature_sensor chamber";
    const char* const external = "temperature_sensor external_bme";
    // The temperature objects an Elegoo Centauri Carbon on COSMOS reports: one chamber
    // sensor, and neither a chamber heater nor a chamber-named fan.
    const std::vector<std::string> cc = {sensor,
                                         "temperature_sensor mcu_toolhead",
                                         "temperature_sensor mcu_bed",
                                         "temperature_host mainboard",
                                         "temperature_fan mainboard",
                                         "extruder",
                                         "heater_bed"};
    const Row rows[] = {
        {"auto: discovery's heater",
         Kind::Heater,
         {"heater_generic chamber", "extruder"},
         "auto",
         "heater_generic chamber"},
        {"auto: discovery's fan",
         Kind::Heater,
         {"temperature_fan chamber_fan", "extruder"},
         "auto",
         "temperature_fan chamber_fan"},
        {"auto: no heater", Kind::Heater, {"extruder", "heater_bed"}, "auto", ""},
        {"none disables a found heater",
         Kind::Heater,
         {"heater_generic chamber", "extruder"},
         "none",
         ""},
        {"a name no keyword picks",
         Kind::Heater,
         {"heater_generic ptc_heater", "extruder"},
         "heater_generic ptc_heater",
         "heater_generic ptc_heater"},
        {"over discovery's pick",
         Kind::Heater,
         {"heater_generic chamber", "heater_generic ptc_heater"},
         "heater_generic ptc_heater",
         "heater_generic ptc_heater"},
        {"the preset's heater where it exists",
         Kind::Heater,
         {preset, "temperature_fan chamber_fan"},
         preset,
         preset},
        {"preset on a printer with neither heater nor fan",
         Kind::Heater,
         {"temperature_sensor chamber_temp", "extruder"},
         preset,
         ""},
        {"preset where a chamber fan drives the chamber",
         Kind::Heater,
         {"temperature_fan chamber_fan", "temperature_sensor chamber_temp", "extruder"},
         preset,
         "temperature_fan chamber_fan"},
        {"preset where the heater has another name",
         Kind::Heater,
         {"heater_generic chamber", "extruder"},
         preset,
         "heater_generic chamber"},
        {"the name must match exactly",
         Kind::Heater,
         {preset, "extruder"},
         "heater_generic chamber",
         preset},
        {"nothing reported yet", Kind::Heater, {}, preset, ""},
        {"auto: discovery's sensor", Kind::Sensor, cc, "auto", sensor},
        {"auto: no sensor", Kind::Sensor, {"temperature_sensor mcu_temp", "extruder"}, "auto", ""},
        {"none disables a found sensor", Kind::Sensor, cc, "none", ""},
        {"a sensor no keyword picks", Kind::Sensor, {external, "extruder"}, external, external},
        {"a sensor over discovery's pick", Kind::Sensor, {sensor, external}, external, external},
        {"stale name, sensor under another name", Kind::Sensor, cc, stale, sensor},
        {"stale name, no chamber sensor",
         Kind::Sensor,
         {"temperature_sensor mcu_temp", "extruder"},
         stale,
         ""},
        {"stale name never reads the chamber heater",
         Kind::Sensor,
         {"heater_generic chamber", "temperature_sensor mcu_temp"},
         stale,
         ""},
        {"sensor, nothing reported yet", Kind::Sensor, {}, stale, ""},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        const PrinterDiscovery hw = discovered(row.objects);
        CHECK((row.kind == Kind::Heater ? resolve_heater(row.assignment, hw)
                                        : resolve_sensor(row.assignment, hw)) == row.resolved);
    }
}
