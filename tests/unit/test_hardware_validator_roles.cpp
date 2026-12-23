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
