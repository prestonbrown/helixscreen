// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_hardware_validator_roles.cpp
 * @brief TDD tests for registry-driven role validation in HardwareValidator.
 *
 * Production flow: fan and heater roles are resolved+persisted to config (pre-heal)
 * by FanRoleConfig::from_config and the heater heal block in the discovery sequence,
 * BEFORE HardwareValidator::validate() runs. When a pre-heal fires, validate() sees
 * Tier 0 Resolved and stays silent. A role naming hardware the inventory has seen
 * and discovery no longer reports surfaces as expected_missing.
 *
 * Populate pattern: MoonrakerClientMock::set_fans/set_heaters + client.hardware()
 * Config pattern:   local Config with v3 format via setup_printer_data()
 */

#include "../test_helpers/config_test_access.h"
#include "config.h"
#include "hardware_role_registry.h"
#include "hardware_validator.h"
#include "moonraker_client_mock.h"
#include "printer_discovery.h"

#include <algorithm>

#include "../catch_amalgamated.hpp"

using json = nlohmann::json;
using namespace helix;

// Local test fixture (separate name from helix::HardwareValidatorConfigFixture
// in test_hardware_validator.cpp to avoid ODR collision)
namespace helix {
class RoleValidatorFixture {
  protected:
    Config config;
    MoonrakerClientMock client;

    void setup_printer_data(const json& printer_data) {
        helix::setup_printer_data(config, printer_data);
    }

    void setup_minimal(const json& fans_node = json::object(),
                       const json& heaters_node = json::object(),
                       const json& ignored_list = json::array()) {
        json inventory = json::object();
        for (const auto& name : ignored_list) {
            inventory[name.get<std::string>()] = "ignored";
        }
        json printer = {{"moonraker_host", "127.0.0.1"},
                        {"moonraker_port", 7125},
                        {"hardware", {{"inventory", inventory}}}};
        if (!fans_node.empty())
            printer["fans"] = fans_node;
        if (!heaters_node.empty())
            printer["heaters"] = heaters_node;
        setup_printer_data(printer);
    }
};
} // namespace helix

// Pre-heal + validate: stale role healed upstream → validator stays silent

// Unresolved role naming hardware never reported: nothing to warn about

TEST_CASE_METHOD(helix::RoleValidatorFixture,
                 "validator stays silent for a role naming hardware this printer never reported",
                 "[hwvalidate][roles]") {
    // Stale role: fans/part is "output_pin fan0", which the inventory has never
    // seen. No fans at all are discovered, so nothing can stand in for it.
    setup_minimal(
        /*fans_node=*/{{"part", "output_pin fan0"}},
        /*heaters_node=*/json::object(),
        /*ignored_list=*/{});

    client.set_heaters({"extruder", "heater_bed"});
    client.set_fans({}); // empty: no canonical "fan", no heuristic match

    HardwareValidator v;
    auto result = v.validate(&config, client.hardware());

    CHECK(std::none_of(result.expected_missing.begin(), result.expected_missing.end(),
                       [](const auto& issue) {
                           return issue.hardware_name == "output_pin fan0" &&
                                  issue.hardware_type == HardwareType::FAN;
                       }));
}

// Resolved: configured role still live → no issue emitted

TEST_CASE_METHOD(helix::RoleValidatorFixture, "validator emits no issue when all roles resolve",
                 "[hwvalidate][roles]") {
    setup_minimal(
        /*fans_node=*/{{"part", "fan"}, {"hotend", "heater_fan hotend_fan"}},
        /*heaters_node=*/{{"bed", "heater_bed"}, {"hotend", "extruder"}},
        /*ignored_list=*/{});

    client.set_heaters({"extruder", "heater_bed"});
    client.set_fans({"fan", "heater_fan hotend_fan"});

    HardwareValidator v;
    auto result = v.validate(&config, client.hardware());

    // No roles in expected_missing or newly_discovered from the registry loop.
    REQUIRE(result.expected_missing.empty());
    bool any_role_issue = false;
    for (const auto& issue : result.newly_discovered)
        if (issue.hardware_type == HardwareType::FAN || issue.hardware_type == HardwareType::HEATER)
            any_role_issue = true;
    REQUIRE_FALSE(any_role_issue);
}

// Pre-heal + validate: stale heater role healed upstream → validator stays silent

// load_seen_hardware: every fan and heater the inventory has an entry for

TEST_CASE_METHOD(helix::RoleValidatorFixture,
                 "load_seen_hardware reads the fans and heaters of the inventory",
                 "[hwvalidate][roles][2044]") {
    setup_minimal();
    config.set<json>(config.df() + "hardware/inventory", {{"extruder", "seen"},
                                                          {"heater_bed", "acknowledged"},
                                                          {"fan", "seen"},
                                                          {"fan_generic chamber", "new"},
                                                          {"neopixel lights", "acknowledged"}});

    const helix::SeenHardware seen = HardwareValidator::load_seen_hardware(&config);

    const std::vector<std::string> fans = {"fan", "fan_generic chamber"};
    const std::vector<std::string> heaters = {"extruder", "heater_bed"};
    CHECK(seen.fans == fans);
    CHECK(seen.heaters == heaters);
}
