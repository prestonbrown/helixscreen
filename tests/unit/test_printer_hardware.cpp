// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_printer_hardware.cpp
 * @brief PrinterHardware's guesses from Klipper object names: each rank and each excluded word.
 */

#include "printer_hardware.h"

#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

namespace {

using Guess = std::string (PrinterHardware::*)() const;

struct Row {
    const char* name;
    std::vector<std::string> names; ///< the heaters, fans or LEDs, whichever the guess reads
    const char* expected;
    std::vector<std::string> sensors = {};
};

void check_guesses(Guess guess, const std::vector<Row>& rows) {
    for (const auto& row : rows) {
        INFO(row.name);
        PrinterHardware hw(row.names, row.sensors, row.names, row.names);
        CHECK((hw.*guess)() == row.expected);
    }
}

} // namespace

TEST_CASE("PrinterHardware::guess_bed_heater", "[printer][guessing]") {
    check_guesses(
        &PrinterHardware::guess_bed_heater,
        {{"heater_bed beats heated_bed", {"heated_bed", "heater_bed", "extruder"}, "heater_bed"},
         {"heated_bed beats a substring", {"extruder", "custom_bed", "heated_bed"}, "heated_bed"},
         {"first name holding bed", {"extruder", "bed_zone1", "bed_zone2"}, "bed_zone1"},
         {"extruder_bed holds bed", {"extruder", "extruder_bed"}, "extruder_bed"},
         {"case matters", {"extruder", "heater_Bed"}, ""},
         {"nothing fits", {"extruder", "chamber_heater"}, ""},
         {"no heaters", {}, ""}});
}

TEST_CASE("PrinterHardware::guess_hotend_heater", "[printer][guessing]") {
    check_guesses(
        &PrinterHardware::guess_hotend_heater,
        {{"extruder beats extruder0", {"heater_bed", "extruder0", "extruder"}, "extruder"},
         {"extruder0 beats extruder1", {"heater_bed", "extruder1", "extruder0"}, "extruder0"},
         {"extruder substring beats hotend", {"heater_bed", "hotend", "extruder2"}, "extruder2"},
         {"first of two extruders", {"heater_bed", "extruder10", "extruder1"}, "extruder10"},
         {"hotend beats e0", {"heater_bed", "e0", "hotend"}, "hotend"},
         {"e0 last", {"heater_bed", "e0"}, "e0"},
         {"a name merely holding e0", {"heater_bed", "e0_heater"}, ""},
         {"bed_extruder is a bed", {"heater_bed", "bed_extruder"}, ""},
         {"case matters", {"heater_bed", "Extruder"}, ""},
         {"no heaters", {}, ""}});
}

TEST_CASE("PrinterHardware::guess_bed_sensor", "[printer][guessing]") {
    check_guesses(&PrinterHardware::guess_bed_sensor,
                  {{"the heater's own thermistor wins",
                    {"extruder", "custom_bed_heater"},
                    "custom_bed_heater",
                    {"temperature_sensor bed_aux"}},
                   {"else the first sensor holding bed",
                    {"extruder"},
                    "temperature_sensor bed_temp",
                    {"temperature_sensor chamber", "temperature_sensor bed_temp", "bed_sensor2"}},
                   {"nothing fits", {"extruder"}, "", {"temperature_sensor mcu"}}});
}

TEST_CASE("PrinterHardware::guess_hotend_sensor", "[printer][guessing]") {
    check_guesses(
        &PrinterHardware::guess_hotend_sensor,
        {{"the heater's own thermistor wins",
          {"heater_bed", "extruder"},
          "extruder",
          {"temperature_sensor extruder_aux"}},
         {"extruder beats hotend",
          {"heater_bed"},
          "extruder_aux",
          {"hotend_thermistor", "extruder_aux"}},
         {"hotend beats e0", {"heater_bed"}, "hotend_thermistor", {"e0_temp", "hotend_thermistor"}},
         {"e0 last", {"heater_bed"}, "e0_thermistor", {"chamber", "e0_thermistor"}},
         {"nothing fits", {"heater_bed"}, "", {"temperature_sensor mcu"}}});
}

TEST_CASE("PrinterHardware::guess_part_cooling_fan", "[printer][guessing]") {
    check_guesses(&PrinterHardware::guess_part_cooling_fan,
                  {{"fan beats part", {"part_cooling_fan", "fan", "controller_fan"}, "fan"},
                   {"part", {"heater_fan hotend_fan", "part_cooling_fan"}, "part_cooling_fan"},
                   {"else the first fan nothing else drives",
                    {"heater_fan hotend_fan", "controller_fan mcu", "nevermore_fan"},
                    "nevermore_fan"},
                   {"no fans", {}, ""}});
}

TEST_CASE("PrinterHardware::guess_chamber_fan", "[printer][guessing]") {
    check_guesses(
        &PrinterHardware::guess_chamber_fan,
        {{"exact name beats filter and nevermore",
          {"filter_fan", "nevermore", "chamber_fan"},
          "chamber_fan"},
         {"chamber beats nevermore", {"nevermore_filter", "chamber_circ"}, "chamber_circ"},
         {"nevermore beats bed_fans", {"fan", "bed_fans", "nevermore"}, "nevermore"},
         {"filter", {"fan", "bed_fans", "carbon_filter_fan"}, "carbon_filter_fan"},
         {"bed_fans is not a chamber fan", {"fan", "heater_fan hotend_fan", "bed_fans"}, ""},
         {"case matters", {"fan", "Chamber_Fan"}, ""},
         {"no fans", {}, ""},
         // A K2 Plus lists every fan with its section, so the first "chamber" wins.
         {"stock K2 Plus",
          {"heater_fan hotend_fan", "output_pin fan0", "heater_fan chamber_fan",
           "temperature_fan chamber_fan", "output_pin extruder_fan"},
          "heater_fan chamber_fan"}});
}

TEST_CASE("PrinterHardware::guess_exhaust_fan", "[printer][guessing]") {
    check_guesses(&PrinterHardware::guess_exhaust_fan,
                  {{"exact name", {"vent_fan", "exhaust_blower", "exhaust_fan"}, "exhaust_fan"},
                   {"exhaust beats external and vent",
                    {"external_fan", "vent_fan", "exhaust_blower"},
                    "exhaust_blower"},
                   {"external beats vent", {"fan", "vent_fan", "external_fan"}, "external_fan"},
                   {"vent", {"fan", "enclosure_ventilation"}, "enclosure_ventilation"},
                   {"case matters", {"fan", "Exhaust_Fan"}, ""},
                   {"nothing fits", {"fan", "heater_fan hotend_fan", "controller_fan"}, ""},
                   {"no fans", {}, ""}});
}

TEST_CASE("PrinterHardware::guess_main_led_strip", "[printer][guessing]") {
    check_guesses(
        &PrinterHardware::guess_main_led_strip,
        {{"case", {"Turtle_Corner_Indicators", "neopixel sb_leds", "case_lights"}, "case_lights"},
         {"chamber", {"neopixel sb_leds", "chamber_leds"}, "chamber_leds"},
         {"light", {"neopixel sb_leds", "led_strip_lights"}, "led_strip_lights"},
         {"light beats the toolhead exclusion",
          {"neopixel toolhead_light"},
          "neopixel toolhead_light"},
         {"skips corner indicators",
          {"Turtle_Corner_Indicators", "neopixel my_strip"},
          "neopixel my_strip"},
         {"skips status", {"status_leds", "neopixel main_strip"}, "neopixel main_strip"},
         {"skips sb_led", {"neopixel sb_led", "neopixel my_strip"}, "neopixel my_strip"},
         {"skips logo", {"neopixel logo_led", "neopixel my_strip"}, "neopixel my_strip"},
         {"skips nozzle", {"neopixel nozzle_led", "neopixel my_strip"}, "neopixel my_strip"},
         {"skips toolhead", {"neopixel toolhead_leds", "neopixel my_strip"}, "neopixel my_strip"},
         {"only excluded ones: the first",
          {"neopixel sb_leds", "neopixel logo_led"},
          "neopixel sb_leds"},
         {"no LEDs", {}, ""}});
}
