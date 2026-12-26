// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "bt_discovery_utils.h"

#include "../catch_amalgamated.hpp"

using namespace helix::bluetooth;

TEST_CASE("is_label_printer_uuid and uuid_is_ble read the first eight characters in any case",
          "[bluetooth][discovery]") {
    struct Row {
        const char* uuid;
        bool printer, ble;
    };
    const Row rows[] = {
        {nullptr, false, false},
        {"", false, false},
        {"00001101-0000-1000-8000-00805f9b34fb", true, false},
        {"00001101", true, false},
        {"00001101-ABCD-1000-8000-00805F9B34FB", true, false},
        {"0000ff00-0000-1000-8000-00805f9b34fb", true, true},
        {"0000ff00", true, true},
        {"0000FF00-ABCD-1000-8000-00805f9b34fb", true, true},
        {"0000fF00", true, true},
        // A2DP audio sink.
        {"0000110b-0000-1000-8000-00805f9b34fb", false, false},
        // One character short of, or off from, a prefix.
        {"00001100-0000-1000-8000-00805f9b34fb", false, false},
        {"00001102-0000-1000-8000-00805f9b34fb", false, false},
        {"0000ff01-0000-1000-8000-00805f9b34fb", false, false},
        {"0000fe00-0000-1000-8000-00805f9b34fb", false, false},
        {"0000110", false, false},
        {"0000ff0", false, false},
        {"0000", false, false},
        {"FFFFFFFF-0000-0000-0000-000000000000", false, false},
    };
    for (const Row& row : rows) {
        CAPTURE(row.uuid ? row.uuid : "(null)");
        CHECK(is_label_printer_uuid(row.uuid) == row.printer);
        CHECK(uuid_is_ble(row.uuid) == row.ble);
    }
}

TEST_CASE("a device name says whether it is a label printer, and which kind",
          "[bluetooth][discovery]") {
    struct Row {
        const char* name;
        bool likely, known_brand, brother, pt, ble, makeid;
    };
    // Columns: likely a label printer, a known brand, Brother, PT, BLE only, MakeID.
    const Row rows[] = {
        {"QL-820NWB", 1, 1, 1, 0, 0, 0},
        {"ql-700", 1, 1, 1, 0, 0, 0},
        {"PT-P710BT", 1, 1, 1, 1, 0, 0},
        {"pt-p300bt", 1, 1, 1, 1, 0, 0},
        {"TD-4550DNWB", 1, 1, 1, 0, 0, 0},
        {"Rj-4250WB", 1, 1, 1, 0, 0, 0},
        {"PhOmEmO M110", 1, 1, 0, 0, 0, 0},
        {"M110", 1, 1, 0, 0, 0, 0},
        {"Q199E45E0775722", 1, 1, 0, 0, 0, 0},
        {"Phomemo-M02", 1, 1, 0, 0, 0, 0},
        {"lw-550", 1, 1, 0, 0, 0, 0},
        {"dYmO LabelWriter", 1, 1, 0, 0, 0, 0},
        {"Munbyn ITPP941", 1, 1, 0, 0, 0, 0},
        {"PM240", 1, 1, 0, 0, 0, 0},
        {"NiImBoT D11", 1, 1, 0, 0, 1, 0},
        {"b21-A4F3", 1, 1, 0, 0, 1, 0},
        {"B18", 1, 1, 0, 0, 1, 0},
        {"B3S", 1, 1, 0, 0, 1, 0},
        {"B1", 1, 1, 0, 0, 1, 0},
        {"d11", 1, 1, 0, 0, 1, 0},
        {"D110 Pro", 1, 1, 0, 0, 1, 0},
        {"MakeID E1", 1, 1, 0, 0, 1, 1},
        {"MAKEID L1", 1, 1, 0, 0, 1, 1},
        {"YichipFPGA-1308", 1, 1, 0, 0, 1, 1},
        {"SUPVAN T50M", 1, 1, 0, 0, 1, 0},
        {"katasymbol", 1, 1, 0, 0, 1, 0},
        {"E10-B1C2", 1, 1, 0, 0, 1, 0},
        {"e16", 1, 1, 0, 0, 1, 0},
        {"T50M Pro", 1, 1, 0, 0, 1, 0},
        // The words alone, anywhere in the name.
        {"THERMAL PRINTER", 1, 0, 0, 0, 0, 0},
        {"label_device_01", 1, 0, 0, 0, 0, 0},
        // Near misses and unrelated devices.
        {nullptr, 0, 0, 0, 0, 0, 0},
        {"", 0, 0, 0, 0, 0, 0},
        {"   ", 0, 0, 0, 0, 0, 0},
        {"MacBook", 0, 0, 0, 0, 0, 0},
        {"Quiet Fan", 0, 0, 0, 0, 0, 0},
        {"M", 0, 0, 0, 0, 0, 0},
        {"M-110", 0, 0, 0, 0, 0, 0},
        {"QL800", 0, 0, 0, 0, 0, 0},
        {"PTX710", 0, 0, 0, 0, 0, 0},
        {"TD4550", 0, 0, 0, 0, 0, 0},
        {"RJ4250", 0, 0, 0, 0, 0, 0},
        {"B2X", 0, 0, 0, 0, 0, 0},
        {"Galaxy Buds Pro", 0, 0, 0, 0, 0, 0},
        {"Philips Hue", 0, 0, 0, 0, 0, 0},
        {"AA:BB:CC:DD:EE:FF", 0, 0, 0, 0, 0, 0},
    };
    for (const Row& row : rows) {
        CAPTURE(row.name ? row.name : "(null)");
        CHECK(is_likely_label_printer(row.name) == row.likely);
        CHECK((find_brand(row.name) != nullptr) == row.known_brand);
        CHECK(is_brother_printer(row.name) == row.brother);
        CHECK(is_brother_pt_printer(row.name) == row.pt);
        CHECK(name_suggests_ble(row.name) == row.ble);
        CHECK(is_makeid_printer(row.name) == row.makeid);
    }
    CHECK(is_tspl_printer("PM240"));
    CHECK_FALSE(is_tspl_printer("M110"));
    CHECK_FALSE(is_tspl_printer(nullptr));
}
