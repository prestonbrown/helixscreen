// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// The output_pin classifier (include/printer_discovery.h) goes by name: FAN* is a fan,
// LIGHT/LED/LAMP a light, BEEPER/BUZZER/SPEAKER a speaker, anything else is ignored. That
// is safety logic: output_pin is wired to arbitrary hardware, and the LED and fan UI write
// what they list with SET_PIN. The names below are from printers' objects/list replies.

#include "printer_discovery.h"

#include <algorithm>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using namespace helix;

namespace {

/// True if @p haystack contains exactly @p needle.
bool has(const std::vector<std::string>& haystack, const std::string& needle) {
    return std::find(haystack.begin(), haystack.end(), needle) != haystack.end();
}

} // namespace

TEST_CASE("PrinterDiscovery: real printers' output_pins become lights, fans or neither",
          "[printer_discovery][real_hardware]") {
    struct Row {
        const char* printer;
        std::vector<std::string> objects, leds, fans;
    };
    const Row rows[] = {
        // One SET_PIN primitive drives the chamber light and the fans alike.
        {"Creality K1C",
         {"mcu", "heater_bed", "heater_fan hotend_fan", "output_pin fan0", "output_pin fan1",
          "output_pin fan2", "output_pin LED", "extruder"},
         {"output_pin LED"},
         {"output_pin fan0", "output_pin fan1", "output_pin fan2"}},
        // e0_heat_sw .. e3_heat_sw switch hotend heater power.
        {"Snapmaker U1",
         {"gcode_macro M600", "heater_bed", "fan_generic cavity_fan", "led cavity_led", "fan",
          "heater_fan e0_nozzle_fan", "output_pin e0_heat_sw", "fan_generic e1_fan",
          "output_pin e1_heat_sw", "output_pin e2_heat_sw", "output_pin e3_heat_sw",
          "extruder_offset_calibration", "extruder", "extruder1"},
         {"led cavity_led"},
         {"fan", "fan_generic cavity_fan", "heater_fan e0_nozzle_fan"}},
        {"Voron 2.4 (Kalico)",
         {"neopixel Turtle_Corner_Indicators", "neopixel sb_leds", "neopixel case_lights",
          "led_effect rainbow", "fan_generic bed_fans", "fan", "heater_fan skirt_fan", "extruder"},
         {"neopixel sb_leds", "neopixel case_lights"},
         {"fan", "fan_generic bed_fans", "heater_fan skirt_fan"}},
    };
    for (const Row& row : rows) {
        INFO(row.printer);
        PrinterDiscovery hw;
        hw.parse_objects(nlohmann::json(row.objects));
        CHECK(hw.has_led());
        for (const auto& led : row.leds) {
            CHECK(has(hw.leds(), led));
            CHECK_FALSE(has(hw.fans(), led));
        }
        for (const auto& fan : row.fans) {
            CHECK(has(hw.fans(), fan));
            CHECK_FALSE(has(hw.leds(), fan));
        }
        for (const char* sw : {"output_pin e0_heat_sw", "output_pin e1_heat_sw",
                               "output_pin e2_heat_sw", "output_pin e3_heat_sw"}) {
            CHECK_FALSE(has(hw.leds(), sw));
            CHECK_FALSE(has(hw.fans(), sw));
        }
        // SET_LED_EFFECT is discretionary gcode, so the effect backend must see them.
        CHECK(hw.has_led_effects() == has(row.objects, "led_effect rainbow"));
    }
}

TEST_CASE("PrinterDiscovery: an output_pin gating a sibling fan pin is not a fan",
          "[printer_discovery][enable-pin]") {
    SECTION("an enable pin beside its PWM pin is dropped") {
        PrinterDiscovery hw;
        hw.parse_objects(nlohmann::json::array({"output_pin fan0_en", "output_pin FAN1_ENABLE",
                                                "output_pin fan0", "output_pin fan1"}));
        CHECK_FALSE(has(hw.fans(), "output_pin fan0_en"));
        CHECK_FALSE(has(hw.fans(), "output_pin FAN1_ENABLE"));
        CHECK(has(hw.fans(), "output_pin fan0"));
        CHECK(has(hw.fans(), "output_pin fan1"));
    }

    SECTION("a chain of enable pins is dropped whatever the object order") {
        PrinterDiscovery hw;
        hw.parse_objects(nlohmann::json::array(
            {"output_pin fan", "output_pin fan_en", "output_pin fan2", "output_pin fan_en_en"}));
        CHECK_FALSE(has(hw.fans(), "output_pin fan_en"));
        CHECK_FALSE(has(hw.fans(), "output_pin fan_en_en"));
        CHECK(has(hw.fans(), "output_pin fan2"));
    }

    SECTION("a lone enable pin may be the only control, so it stays") {
        PrinterDiscovery hw;
        hw.parse_objects(
            nlohmann::json::array({"output_pin exhaust_fan_enable", "output_pin chamber_fan_en"}));
        CHECK(has(hw.fans(), "output_pin exhaust_fan_enable"));
        CHECK(has(hw.fans(), "output_pin chamber_fan_en"));
    }
}
