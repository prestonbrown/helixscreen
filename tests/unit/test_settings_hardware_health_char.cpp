// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_settings_hardware_health_char.cpp
 * @brief HardwareValidationResult's headline badge rollup
 *
 * @see include/hardware_validator.h - HardwareIssue, HardwareValidationResult
 */

#include "hardware_validator.h"

#include <string>

#include "../catch_amalgamated.hpp"

using namespace helix;

TEST_CASE("HardwareValidationResult - headline_level rollup", "[hardware][validator]") {
    SECTION("a clean result is OK") {
        HardwareValidationResult result;

        REQUIRE(result.headline_level() == HardwareStatusLevel::OK);
    }

    SECTION("newly discovered hardware is INFO but still asks for attention") {
        HardwareValidationResult result;
        result.newly_discovered.push_back(HardwareIssue::info(
            "filament_switch_sensor runout", HardwareType::FILAMENT_SENSOR, "Detected"));

        REQUIRE(result.max_severity() == HardwareIssueSeverity::INFO);
        REQUIRE(result.headline_level() == HardwareStatusLevel::ATTENTION);
    }

    SECTION("missing configured hardware asks for attention") {
        HardwareValidationResult result;
        result.expected_missing.push_back(
            HardwareIssue::warning("fan part", HardwareType::FAN, "Not found"));

        REQUIRE(result.headline_level() == HardwareStatusLevel::ATTENTION);
    }

    SECTION("missing core hardware is CRITICAL") {
        HardwareValidationResult result;
        result.critical_missing.push_back(
            HardwareIssue::critical("extruder", HardwareType::HEATER, "Missing"));

        REQUIRE(result.headline_level() == HardwareStatusLevel::CRITICAL);
    }

    SECTION("critical outranks every lesser issue") {
        HardwareValidationResult result;
        result.newly_discovered.push_back(
            HardwareIssue::info("neopixel chamber", HardwareType::LED, "Detected"));
        result.expected_missing.push_back(
            HardwareIssue::warning("fan part", HardwareType::FAN, "Not found"));
        result.critical_missing.push_back(
            HardwareIssue::critical("heater_bed", HardwareType::HEATER, "Missing"));

        REQUIRE(result.headline_level() == HardwareStatusLevel::CRITICAL);
    }
}
