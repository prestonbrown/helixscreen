// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_ams_device_detail_rows.cpp
 * @brief The device operations overlay's read-only facts: one row per value a
 *        backend publishes, none for a value it does not.
 */

#include "ui_ams_device_operations_overlay.h"

#include "ams_types.h"

#include <algorithm>
#include <string>
#include <utility>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix;
using helix::ui::ams_device_detail_rows;
using helix::ui::DeviceDetailRow;

namespace {

AmsUnit named_unit(int index, const std::string& name, const std::string& firmware = "",
                   const std::string& serial = "") {
    AmsUnit unit;
    unit.unit_index = index;
    unit.name = name;
    unit.display_name = name;
    unit.firmware_version = firmware;
    unit.serial_number = serial;
    return unit;
}

} // namespace

TEST_CASE("device details: one row per published value, none otherwise",
          "[ams][device_ops][details]") {
    AmsSystemInfo nothing;
    nothing.units.push_back(named_unit(0, "Box"));

    AmsSystemInfo versions;
    versions.units.push_back(named_unit(0, "CFS 1", "1.1.3", "SN123"));
    versions.units.push_back(named_unit(1, "CFS 2", "1.1.2"));

    AmsSystemInfo absent;
    absent.units.push_back(named_unit(0, "CFS 1", "stale"));
    absent.units.back().absent = true;

    AmsSystemInfo totals;
    totals.toolchange_purge_volume = 120.0f;
    totals.spoolman_mode = SpoolmanMode::PULL;
    totals.pending_spool_id = 12;

    AmsSystemInfo unset;
    unset.toolchange_purge_volume = 0.0f;
    unset.spoolman_mode = SpoolmanMode::OFF;
    unset.pending_spool_id = -1;

    using Pairs = std::vector<std::pair<std::string, std::string>>;
    struct Row {
        const char* name;
        AmsSystemInfo info;
        Pairs expected;
    };
    const Row cases[] = {
        {"nothing published", nothing, {}},
        {"firmware and serial",
         versions,
         {{"CFS 1 firmware", "1.1.3"}, {"CFS 1 serial", "SN123"}, {"CFS 2 firmware", "1.1.2"}}},
        {"an absent unit says nothing", absent, {}},
        {"purge volume, Spoolman mode, pending spool",
         totals,
         {{"Toolchange purge", "120 mm\xC2\xB3"}, {"Spoolman", "Pull"}, {"Pending spool", "#12"}}},
        {"unset values", unset, {}},
    };
    for (const auto& c : cases) {
        INFO(c.name);
        const auto rows = ams_device_detail_rows(c.info);
        CHECK(rows.size() == c.expected.size());
        for (const auto& [label, value] : c.expected) {
            CAPTURE(label);
            const auto it =
                std::find_if(rows.begin(), rows.end(), [wanted = label](const DeviceDetailRow& r) {
                    return r.label == wanted;
                });
            REQUIRE(it != rows.end());
            CHECK(it->value == value);
        }
    }
}
