// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#include "enclosure_top.h"
#include "printer_discovery.h"

#include <optional>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using helix::PrinterDiscovery;
using nlohmann::json;
using namespace helix::enclosure_top;

namespace {

PrinterDiscovery hardware_with_objects(const std::vector<std::string>& names) {
    PrinterDiscovery hw;
    json objects = json::array();
    for (const auto& n : names) {
        objects.push_back(n);
    }
    hw.parse_objects(objects);
    return hw;
}

/// The object set a real U1 capture lists around its purifier.
PrinterDiscovery u1_hardware() {
    return hardware_with_objects({"purifier", "fm175xx_reader", "tool", "extruder"});
}

} // namespace

TEST_CASE("enclosure top: detected by its status object beside a firmware marker",
          "[enclosure_top]") {
    const PrinterDiscovery u1 = u1_hardware();
    const PrinterDiscovery none = hardware_with_objects({"extruder", "fan_generic purifier_fan"});
    // "purifier" is a generic name another Klipper module can publish.
    const PrinterDiscovery bare = hardware_with_objects({"purifier", "extruder"});

    CHECK(firmware_reports_enclosure_top(u1));
    // Only the one field is subscribed: the object's fan readings change every tick.
    CHECK(required_status_objects(u1) == json{{"purifier", {"power_detected"}}});
    CHECK_FALSE(firmware_reports_enclosure_top(none));
    CHECK(required_status_objects(none).empty());
    CHECK_FALSE(firmware_reports_enclosure_top(bare));
    CHECK(required_status_objects(bare).empty());

    struct Row {
        const PrinterDiscovery& hw;
        const char* status;
        std::optional<bool> fitted; ///< none = the frame says nothing
    };
    const Row rows[] = {
        {bare, R"({"purifier":{"power_detected":true}})", std::nullopt},
        // The shape a U1 with its top fitted reports.
        {u1,
         R"({"purifier":{"power_detected":true,"power_det_value":2.5,"mode":0,
             "inner_fan_rpm":0.0,"exhaust_fan":{}}})",
         true},
        {u1, R"({"purifier":{"power_detected":false}})", false},
        // Delta frames carry only what changed; silence is not a removal.
        {u1, "{}", std::nullopt},
        {u1, R"({"extruder":{"temperature":200.0}})", std::nullopt},
        {u1, R"({"purifier":{"inner_fan_rpm":1200.0}})", std::nullopt},
        {u1, "[]", std::nullopt},
        // Wrong types say nothing either.
        {u1, R"({"purifier":{"power_detected":1}})", std::nullopt},
        {u1, R"({"purifier":{"power_detected":"true"}})", std::nullopt},
        {u1, R"({"purifier":{"power_detected":null}})", std::nullopt},
        {u1, R"({"purifier":true})", std::nullopt},
    };
    for (const Row& row : rows) {
        CAPTURE(row.status);
        CHECK(fitted_from_status(row.hw, json::parse(row.status, nullptr, false)) == row.fitted);
    }
}
