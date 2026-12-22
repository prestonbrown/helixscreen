// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "device_display_name.h"

#include "../catch_amalgamated.hpp"

using namespace helix;

TEST_CASE("get_display_name()", "[device_display_name]") {
    struct Row {
        const char* raw;
        DeviceType type;
        const char* shown;
    };
    constexpr auto kFan = DeviceType::FAN;
    constexpr auto kLed = DeviceType::LED;
    constexpr auto kHeater = DeviceType::HEATER;
    constexpr auto kTemp = DeviceType::TEMP_SENSOR;
    constexpr auto kSensor = DeviceType::FILAMENT_SENSOR;
    constexpr auto kPower = DeviceType::POWER_DEVICE;
    constexpr auto kMacro = DeviceType::MACRO;
    constexpr auto kOther = DeviceType::GENERIC;
    const Row rows[] = {
        // Direct mappings
        {"fan", kFan, "Part Cooling Fan"},
        {"heater_bed", kHeater, "Bed Heater"},
        {"extruder", kHeater, "Hotend Heater"},
        {"extruder", kTemp, "Hotend Temperature"},
        {"heater_bed", kTemp, "Bed Temperature"},
        // The suffix follows the type
        {"chamber", kFan, "Chamber Fan"},
        {"chamber", kTemp, "Chamber Temperature"},
        {"chamber", kLed, "Chamber LED"},
        {"chamber", kHeater, "Chamber Heater"},
        {"entry", kSensor, "Entry Sensor"},
        {"chamber", kOther, "Chamber"},
        // Klipper section prefixes are stripped
        {"heater_fan hotend_fan", kFan, "Hotend Fan"},
        {"controller_fan electronics", kFan, "Electronics Fan"},
        {"fan_generic nevermore", kFan, "Nevermore Fan"},
        {"neopixel chamber_led", kLed, "Chamber LED"},
        {"led status", kLed, "Status LED"},
        {"dotstar case_light", kLed, "Case Light"},
        {"filament_switch_sensor runout", kSensor, "Runout Sensor"},
        {"filament_motion_sensor encoder", kSensor, "Encoder Sensor"},
        {"temperature_sensor raspberry_pi", kTemp, "Raspberry Pi Temperature"},
        {"heater_generic chamber", kHeater, "Chamber Heater"},
        // No suffix the name already says
        {"part_cooling", kFan, "Part Cooling"},
        {"fan_generic bed_fans", kFan, "Bed Fans"},
        {"status_led", kLed, "Status LED"},
        {"neopixel sb_leds", kLed, "Sb LEDs"},
        {"chamber_lights", kLed, "Chamber Lights"},
        {"filament_runout", kSensor, "Filament Runout Sensor"},
        {"filament_runout_sensor", kSensor, "Filament Runout Sensor"},
        {"bed_heater", kHeater, "Bed Heater"},
        {"chamber_temp", kTemp, "Chamber Temperature"},
        {"ambient_temperature", kTemp, "Ambient Temperature"},
        // Acronyms and abbreviations
        {"printer_psu", kPower, "Printer PSU"},
        {"usb_hub", kPower, "USB Hub"},
        {"gpio_relay", kPower, "GPIO Relay"},
        {"ac_inlet", kPower, "AC Inlet"},
        {"dc_output", kPower, "DC Output"},
        {"ams_hub", kOther, "AMS Hub"},
        {"afc_unit", kOther, "AFC Unit"},
        {"ercf_gear", kOther, "ERCF Gear"},
        {"mmu_selector", kOther, "MMU Selector"},
        {"mcu_temp", kTemp, "MCU Temperature"},
        {"cpu_temp", kTemp, "CPU Temperature"},
        {"aux_relay", kPower, "Auxiliary Relay"},
        {"enc_heater", kHeater, "Enclosure Heater"},
        {"cam_light", kLed, "Camera Light"},
        // Macros take no suffix
        {"LOAD_FILAMENT", kMacro, "LOAD FILAMENT"},
        {"_HEAT_NOZZLE", kMacro, "HEAT NOZZLE"},
        {"HELIX_LOAD_FILAMENT", kMacro, "LOAD FILAMENT"},
        {"home_all", kMacro, "Home All"},
        // Edges
        {"", kFan, ""},
        {"neopixel", kLed, "NeoPixel"},
        {"x", kFan, "X Fan"},
        {"led_strip_2", kLed, "LED Strip 2"},
    };
    for (const Row& row : rows) {
        CAPTURE(row.raw, static_cast<int>(row.type));
        CHECK(get_display_name(row.raw, row.type) == row.shown);
    }
}

TEST_CASE("extract_device_suffix() strips a known section prefix", "[device_display_name]") {
    struct Row {
        const char* raw;
        const char* suffix;
    };
    const Row rows[] = {
        {"heater_fan hotend", "hotend"},
        {"filament_switch_sensor runout", "runout"},
        {"extruder", "extruder"},
        {"unknown_prefix something", "unknown_prefix something"},
        {"", ""},
    };
    for (const Row& row : rows) {
        CAPTURE(row.raw);
        CHECK(extract_device_suffix(row.raw) == row.suffix);
    }
}

TEST_CASE("prettify_name() makes words of a config name", "[device_display_name][prettify]") {
    struct Row {
        const char* raw;
        const char* pretty;
    };
    const Row rows[] = {
        {"chamber", "Chamber"},
        {"part_cooling_fan", "Part Cooling Fan"},
        {"case-light", "Case Light"},
        {"HoTeNd_FaN", "Hotend Fan"},
        {"LED_STRIP", "LED STRIP"},
        {"_hidden_macro", "Hidden Macro"},
        {"HELIX_LOAD_FILAMENT", "LOAD FILAMENT"},
        {"NeoPixel_rgbw", "NeoPixel RGBW"},
        {"aux_gpio_relay", "Auxiliary GPIO Relay"},
    };
    for (const Row& row : rows) {
        CAPTURE(row.raw);
        CHECK(prettify_name(row.raw) == row.pretty);
    }
}
