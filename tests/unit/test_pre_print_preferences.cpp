// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_pre_print_preferences.cpp
 * @brief Provider table for firmwares that store pre-print settings themselves
 *
 * The rule these all serve: absence is silence. A frame that does not mention a
 * setting is not a report that the setting is off, and an objects list we have
 * not received cannot prove a firmware lacks the store.
 */

#include "pre_print_preferences.h"
#include "printer_discovery.h"

#include <map>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using namespace helix;

namespace {

PrinterDiscovery hardware_with_objects(const std::vector<std::string>& names) {
    PrinterDiscovery hw;
    nlohmann::json objects = nlohmann::json::array();
    for (const auto& n : names) {
        objects.push_back(n);
    }
    hw.parse_objects(objects);
    return hw;
}

nlohmann::json prefs_frame(const nlohmann::json& fields) {
    nlohmann::json status = nlohmann::json::object();
    status["print_task_config"] = fields;
    return status;
}

} // namespace

TEST_CASE("pre-print preferences: only a printer reporting the store has a provider",
          "[preprint][preferences]") {
    const PrinterDiscovery u1 =
        hardware_with_objects({"print_task_config", "machine_state_manager"});
    CHECK(preprint_prefs::firmware_persists_options(u1));
    CHECK(preprint_prefs::provider_name(u1) == "Snapmaker U1");
    CHECK(preprint_prefs::required_status_objects(u1) ==
          std::vector<std::string>{"print_task_config"});

    // Before parse_objects() the object lists are unknown, not empty.
    const PrinterDiscovery undiscovered;
    REQUIRE_FALSE(undiscovered.objects_reported());
    for (const auto& hw :
         {hardware_with_objects({"bed_mesh", "quad_gantry_level"}), undiscovered}) {
        CHECK_FALSE(preprint_prefs::firmware_persists_options(hw));
        CHECK(preprint_prefs::provider_name(hw).empty());
        CHECK(preprint_prefs::required_status_objects(hw).empty());
        CHECK(
            preprint_prefs::read_persisted_defaults(hw, prefs_frame({{"auto_bed_leveling", true}}))
                .empty());
    }
}

TEST_CASE("pre-print preferences: stored settings map onto option ids", "[preprint][preferences]") {
    // Moonraker sends deltas: a field a frame omits is left out, never reported off.
    // The stored shaper setting has no option to seed.
    struct Row {
        const char* frame;
        std::map<std::string, bool> options;
    };
    const Row rows[] = {
        {R"({"print_task_config": {"auto_bed_leveling": true, "shaper_calibrate": true,
             "flow_calibrate": true, "time_lapse_camera": false}})",
         {{"bed_mesh", true}, {"flow_calibrate", true}, {"u1_timelapse", false}}},
        {R"({"print_task_config": {"flow_calibrate": true}})", {{"flow_calibrate", true}}},
        {R"({"print_task_config": {"auto_bed_leveling": 1, "flow_calibrate": 0}})",
         {{"bed_mesh", true}, {"flow_calibrate", false}}},
        {R"({"toolhead": {"homed_axes": "xyz"}})", {}},
    };
    const PrinterDiscovery u1 = hardware_with_objects({"print_task_config"});
    for (const Row& row : rows) {
        INFO(row.frame);
        const auto got =
            preprint_prefs::read_persisted_defaults(u1, nlohmann::json::parse(row.frame));
        CHECK(std::map<std::string, bool>(got.begin(), got.end()) == row.options);
    }
}
