// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_settings_hardware_health_char.cpp
 * @brief HardwareValidationResult's headline badge rollup
 *
 * @see include/hardware_validator.h - HardwareIssue, HardwareValidationResult
 */

#include "hardware_validator.h"

#include "../catch_amalgamated.hpp"

using namespace helix;

TEST_CASE("HardwareValidationResult - headline_level rollup", "[hardware][validator]") {
    struct Row {
        const char* name;
        bool discovered;
        bool missing;
        bool critical;
        HardwareStatusLevel level;
    };
    static constexpr Row kRows[] = {
        {"clean", false, false, false, HardwareStatusLevel::OK},
        {"newly discovered only", true, false, false, HardwareStatusLevel::INFO},
        {"configured hardware missing", false, true, false, HardwareStatusLevel::ATTENTION},
        {"core hardware missing", false, false, true, HardwareStatusLevel::CRITICAL},
        {"critical outranks the rest", true, true, true, HardwareStatusLevel::CRITICAL},
    };
    for (const Row& r : kRows) {
        INFO(r.name);
        HardwareValidationResult result;
        if (r.discovered) {
            result.newly_discovered.push_back(
                HardwareIssue::info("neopixel chamber", HardwareType::LED, "Detected"));
        }
        if (r.missing) {
            result.expected_missing.push_back(
                HardwareIssue::warning("fan part", HardwareType::FAN, "Not found"));
        }
        if (r.critical) {
            result.critical_missing.push_back(
                HardwareIssue::critical("heater_bed", HardwareType::HEATER, "Missing"));
        }
        CHECK(result.headline_level() == r.level);
    }
}
