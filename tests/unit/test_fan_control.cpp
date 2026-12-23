// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "fan_gcode.h"
#include "printer_fan_state.h"

#include "../catch_amalgamated.hpp"

TEST_CASE("Fan gcode generation", "[fan][gcode]") {
    struct Row {
        const char* fan;
        double percent;
        const char* command;
    };
    const Row rows[] = {
        {"fan", 100.0, "M106 S255"},
        {"fan", 50.0, "M106 S128"},
        {"fan", 0.0, "M107"},
        {"output_pin fan0", 100.0, "M106 P0 S255"},
        {"output_pin fan2", 50.0, "M106 P2 S128"},
        {"output_pin fan0", 0.0, "M107 P0"},
        {"output_pin aux_blower", 75.0, "SET_PIN PIN=aux_blower VALUE=0.75"},
        {"fan_generic aux_fan", 50.0, "SET_FAN_SPEED FAN=aux_fan SPEED=0.50"},
        {"heater_fan hotend_fan", 100.0, "SET_FAN_SPEED FAN=hotend_fan SPEED=1.00"},
        // Fractions print with two fixed decimals, so a macro comparing the text keeps matching.
        {"output_pin aux", 33.333, "SET_PIN PIN=aux VALUE=0.33"},
        {"output_pin aux", 66.666, "SET_PIN PIN=aux VALUE=0.67"},
        {"output_pin aux", 0.4, "SET_PIN PIN=aux VALUE=0.00"},
        {"output_pin aux", 150.0, "SET_PIN PIN=aux VALUE=1.50"},
        {"fan_generic aux", -10.0, "SET_FAN_SPEED FAN=aux SPEED=-0.10"},
        {"fan_generic aux", 1e7, "SET_FAN_SPEED FAN=aux SPEED=100000.00"},
    };
    for (const Row& row : rows) {
        CAPTURE(row.fan, row.percent);
        CHECK(helix::fan_gcode(row.fan, row.percent) == row.command);
    }
}

// K2's output_pin extruder_fan is driven with the hotend heater. Fan Control
// shows it like a heater_fan, with no dial, and no command is ever built for it.
TEST_CASE("A hotend-area output_pin fan is read-only and never commanded", "[fan][gcode]") {
    using helix::FanType;
    using helix::PrinterFanState;
    for (const char* name :
         {"output_pin extruder_fan", "output_pin hotend_fan", "output_pin Heatbreak_Fan"}) {
        INFO(name);
        CHECK(PrinterFanState::classify_fan_type(name, "") == FanType::HEATER_FAN);
        CHECK_FALSE(
            PrinterFanState::is_fan_controllable(PrinterFanState::classify_fan_type(name, "")));
        CHECK(helix::fan_gcode(name, 50.0).empty());
    }
    // Other output_pin fans stay commandable.
    CHECK(PrinterFanState::classify_fan_type("output_pin aux_fan", "") == FanType::OUTPUT_PIN_FAN);
    CHECK(PrinterFanState::classify_fan_type("output_pin fan1", "") == FanType::OUTPUT_PIN_FAN);
    CHECK(helix::fan_gcode("output_pin aux_fan", 50.0) == "SET_PIN PIN=aux_fan VALUE=0.50");
}

TEST_CASE("The AD5X mainboard fan is automatic; its circulation and part fans are user fans",
          "[fan][1981]") {
    using helix::FanType;
    using helix::PrinterFanState;
    CHECK(PrinterFanState::classify_fan_type("fan_generic pcb_fan", "fan_generic fanM106") ==
          FanType::CONTROLLER_FAN);
    CHECK_FALSE(PrinterFanState::is_fan_controllable(
        PrinterFanState::classify_fan_type("fan_generic pcb_fan", "")));
    // fanM106 holds the part slot, so chamber_fan is the one extra user fan.
    CHECK(PrinterFanState::count_extra_controllable_fans(
              {"heater_fan heat_fan", "fan_generic fanM106", "fan_generic pcb_fan",
               "fan_generic chamber_fan"},
              "fan_generic fanM106") == 1);
}
