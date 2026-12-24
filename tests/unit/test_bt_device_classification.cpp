// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_bt_device_classification.cpp
 * @brief The is_scanner decision discovery reports for each device (#779):
 * classify_device() is what bt_discovery.cpp calls.
 */

#include "bt_discovery_utils.h"
#include "bt_scanner_discovery_utils.h"

#include "../catch_amalgamated.hpp"

using namespace helix::bluetooth;

TEST_CASE("classify_device tells a barcode scanner from a label printer",
          "[bluetooth][scanner][classification]") {
    const std::string spp = "00001101-0000-1000-8000-00805f9b34fb";
    const std::string hid = "00001124-0000-1000-8000-00805f9b34fb";
    const std::string hogp = "00001812-0000-1000-8000-00805f9b34fb";
    struct Row {
        const char* name;
        std::vector<std::string> uuids;
        bool scanner;
    };
    const Row rows[] = {
        {"CT10 Barcode Scanner", {hid}, true},
        {"Wireless Scanner", {hogp}, true},
        {"CT10 Barcode Scanner", {}, true},
        // A paired scanner with a generic name must stay out of the label printer list.
        {"SomeGenericName", {hid}, true},
        {"Tera HW0002", {}, true},
        {"Netum C750", {}, true},
        {"Symcode MJ-2877", {}, true},
        {"Inateck BCST-70", {}, true},
        {"Eyoyo EY-015", {}, true},
        {"QL-820NWB", {spp}, false},
        {"Brother QL-820NWB", {}, false},
        {"Phomemo M110", {}, false},
        {"Niimbot B21", {}, false},
        // The printer UUID and the printer brand both outrank HID.
        {"Unknown Device", {spp, hid}, false},
        {"Phomemo M110", {hid}, false},
        {"Galaxy Buds Pro", {}, false},
        {"Logitech MX Master", {}, false},
    };
    for (const Row& row : rows) {
        CAPTURE(row.name, row.uuids);
        CHECK(classify_device(row.name, row.uuids).is_scanner() == row.scanner);
    }

    // A nameless device with no known UUID (Battery) has no traits at all.
    const auto none = classify_device(nullptr, {"0000180f-0000-1000-8000-00805f9b34fb"});
    CHECK_FALSE(none.printer_uuid);
    CHECK_FALSE(none.printer_name);
    CHECK_FALSE(none.scanner);
}
