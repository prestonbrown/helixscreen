// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_gcode_classify.cpp
 * @brief The busy guard's G-code classifier: default-allow.
 *
 * Discretionary commands (fan, temp, non-homing moves, LED) are held while the printer
 * runs a blocking op so they do not queue and time out. Everything else is sent.
 */

#include "../../include/gcode_classify.h"

#include <string>

#include "../catch_amalgamated.hpp"

using namespace helix;

TEST_CASE("G-code classifier: what is held while busy, what moves, what the toast names",
          "[gcode][classify][move][noun][1129]") {
    struct Row {
        const char* script;
        bool held;
        bool moves;
        const char* noun; ///< nullptr: not held, so never named
    };
    const Row rows[] = {
        {"M106", true, false, "fan change"},
        {"m106", true, false, "fan change"},
        {"M106 S255", true, false, "fan change"},
        {"M107", true, false, "fan change"},
        {"set_fan_speed FAN=fan0 SPEED=1.0", true, false, "fan change"},
        {"M104 S200", true, false, "temperature change"},
        {"m140 s60", true, false, "temperature change"},
        {"M109 S200", true, false, "temperature change"},
        {"M190 S60", true, false, "temperature change"},
        {"M141 S50", true, false, "temperature change"},
        {"SET_HEATER_TEMPERATURE HEATER=extruder TARGET=200", true, false, "temperature change"},
        {"SET_TEMPERATURE_FAN_TARGET TEMPERATURE_FAN=chamber TARGET=40", true, false,
         "temperature change"},
        {"G0 X10", true, true, nullptr},
        {"g1 x10 y10 f3000", true, true, nullptr},
        // move_axis wraps a relative jog in G91 / G90; all three lines must be held.
        {"G91\nG0 X10 F3000\nG90", true, true, nullptr},
        {"G90", true, false, "change"},
        {"g91", true, false, "change"},
        {"set_led LED=my_led RED=1", true, false, "LED change"},
        {"SET_LED_EFFECT EFFECT=rainbow STOP=1", true, false, "LED change"},
        // SET_PIN also drives output_pin fans, so it is not named as an LED.
        {"SET_PIN PIN=case_light VALUE=1.0000", true, false, "change"},
        {"M220 S100", true, false, "speed change"},
        {"M221 S95", true, false, "flow change"},
        {"M117 Hello", true, false, "display message"},
        // Comments and blank lines; the first meaningful line names the toast.
        {"M106 S128 ; cool", true, false, "fan change"},
        {"M106 S255\n\n  \n; a note\nM104 S200", true, false, "fan change"},
        {"G91\nM106 S255", true, false, "fan change"},
        {"G1 X10\nM106 S128", true, true, nullptr},
        {"M106 S255\nG0 X10", true, true, nullptr},
        // Recovery, probe control, calibration and macros are always sent.
        {"G28", false, false, nullptr},
        {"g28", false, false, nullptr},
        {"M112", false, false, nullptr},
        {"EMERGENCY_STOP", false, false, nullptr},
        {"M84", false, false, nullptr},
        {"M18", false, false, nullptr},
        {"PAUSE", false, false, nullptr},
        {"RESUME", false, false, nullptr},
        {"CANCEL_PRINT", false, false, nullptr},
        {"FIRMWARE_RESTART", false, false, nullptr},
        {"RESTART", false, false, nullptr},
        {"TESTZ", false, false, nullptr},
        {"ACCEPT", false, false, nullptr},
        {"ABORT", false, false, nullptr},
        // z-offset calibration sends these mid-probe.
        {"SET_GCODE_OFFSET Z=0.100", false, false, nullptr},
        {"SET_GCODE_OFFSET Z_ADJUST=-0.010", false, false, nullptr},
        {"BED_MESH_CALIBRATE", false, false, nullptr},
        {"QUAD_GANTRY_LEVEL", false, false, nullptr},
        {"PROBE_ACCURACY", false, false, nullptr},
        {"MY_CUSTOM_MACRO", false, false, nullptr},
        {"START_PRINT", false, false, nullptr},
        // Whole tokens only.
        {"M1090", false, false, nullptr},
        {"M1060", false, false, nullptr},
        {"G10", false, false, nullptr},
        {"G100 X1", false, false, nullptr},
        {"M10", false, false, nullptr},
        {"M2200 S1", false, false, nullptr},
        {"M1170", false, false, nullptr},
        {"SET_FAN_SPEED_EXTRA FAN=x", false, false, nullptr},
        {"SET_LEDX R=1", false, false, nullptr},
        {"SET_PIN_EXTRA PIN=x", false, false, nullptr},
        {"", false, false, "change"},
        {"   \n  \t ", false, false, nullptr},
        {"; only a comment", false, false, nullptr},
        // One sent line lets the whole script through.
        {"M106 S255\nG28", false, false, nullptr},
        {"G28 ; home first\nM106 S255", false, false, nullptr},
        {"M104 S200\nTESTZ\nM106 S128", false, false, nullptr},
    };
    for (const auto& r : rows) {
        INFO("'" << r.script << "'");
        CHECK(is_discretionary_gcode(r.script) == r.held);
        CHECK(gcode_contains_move(r.script) == r.moves);
        if (r.noun) {
            CHECK(discretionary_gcode_noun(r.script) == std::string(r.noun));
        }
    }
}
