// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_printer_discovery_info.cpp
 * @brief PrinterDiscovery::apply_printer_info, shared by the desktop and ESP32 discovery
 */

#include "printer_discovery.h"

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using namespace helix;

TEST_CASE("apply_printer_info takes the version and marks only Kalico",
          "[printer_discovery][versions]") {
    struct Row {
        const char* reply; ///< a printer.info result, trimmed to the fields read
        const char* version;
        bool kalico;
        const char* firmware;
    };
    const Row rows[] = {
        {R"({"app": "Kalico", "state": "ready", "software_version": "v2026.07.00-0-g30c65e09-dirty"})",
         "v2026.07.00-0-g30c65e09-dirty", true, "Kalico"},
        {R"({"app": "Klipper", "software_version": "v0.13.0-100-gabcdef12"})",
         "v0.13.0-100-gabcdef12", false, "Klipper"},
    };
    for (const Row& row : rows) {
        CAPTURE(row.reply);
        PrinterDiscovery hw;
        hw.apply_printer_info(nlohmann::json::parse(row.reply));
        CHECK(hw.software_version() == row.version);
        CHECK(hw.is_kalico() == row.kalico);
        CHECK(std::string(hw.firmware_name()) == row.firmware);
    }
}

TEST_CASE("apply_printer_info reads a missing or malformed version as unknown",
          "[printer_discovery][versions]") {
    PrinterDiscovery hw;
    hw.set_software_version("stale");

    hw.apply_printer_info(nlohmann::json::parse(R"({"software_version": 42, "app": 7})"));
    CHECK(hw.software_version() == "unknown");
    CHECK_FALSE(hw.is_kalico());

    hw.set_software_version("stale");
    hw.apply_printer_info(nlohmann::json::array());
    CHECK(hw.software_version() == "unknown");
}

TEST_CASE("apply_printer_info survives parse_objects only when applied after it",
          "[printer_discovery][versions]") {
    PrinterDiscovery hw;
    hw.apply_printer_info(nlohmann::json::parse(R"({"app": "Kalico", "software_version": "v1"})"));
    hw.parse_objects(nlohmann::json::array({"extruder", "heater_bed"}));
    CHECK(hw.software_version().empty());
    CHECK_FALSE(hw.is_kalico());

    hw.apply_printer_info(nlohmann::json::parse(R"({"app": "Kalico", "software_version": "v1"})"));
    CHECK(hw.software_version() == "v1");
    CHECK(hw.is_kalico());
}
