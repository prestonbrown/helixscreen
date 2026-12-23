// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_wifi_band_merge.cpp
 * @brief Band preservation across scan-result deduplication (helixscreen#1189)
 *
 * A dual-band router broadcasts one SSID twice and 2.4GHz usually wins on RSSI.
 * The list shows one row per SSID carrying the union of every band it was seen on.
 */

#include "../../include/wifi_backend.h"
#include "../../include/wifi_ui_utils.h"

#include <vector>

#include "../catch_amalgamated.hpp"

using helix::ui::wifi::wifi_format_band_label;
using helix::ui::wifi::wifi_scan_spans_multiple_bands;

using helix::ui::wifi::wifi_format_band_label;
using helix::ui::wifi::wifi_scan_spans_multiple_bands;

TEST_CASE("wifi_format_band_label renders a compact badge", "[wifi][band][1189]") {
    CHECK(wifi_format_band_label(WIFI_BAND_NONE).empty());
    CHECK(wifi_format_band_label(WIFI_BAND_2_4GHZ) == "2.4G");
    CHECK(wifi_format_band_label(WIFI_BAND_5GHZ) == "5G");
    CHECK(wifi_format_band_label(WIFI_BAND_6GHZ) == "6G");
    CHECK(wifi_format_band_label(WIFI_BAND_2_4GHZ | WIFI_BAND_5GHZ) == "2.4/5G");
    CHECK(wifi_format_band_label(WIFI_BAND_5GHZ | WIFI_BAND_6GHZ) == "5/6G");
    CHECK(wifi_format_band_label(WIFI_BAND_2_4GHZ | WIFI_BAND_5GHZ | WIFI_BAND_6GHZ) == "2.4/5/6G");
}

TEST_CASE("Band badges are only offered when the scan spans bands", "[wifi][band][1189]") {
    struct Row {
        const char* name;
        std::vector<WiFiNetwork> scan;
        bool offered;
    };
    std::vector<WiFiNetwork> one_dual = {{"Only", 80, true, "WPA2", 2412}};
    one_dual[0].band_mask = WIFI_BAND_2_4GHZ | WIFI_BAND_5GHZ;
    const Row rows[] = {
        {"2.4GHz only", {{"A", 80, true, "WPA2", 2412}, {"B", 60, true, "WPA2", 2437}}, false},
        {"two bands", {{"A", 80, true, "WPA2", 2412}, {"B", 60, true, "WPA2", 5180}}, true},
        {"one dual-band SSID", one_dual, true},
        {"no frequency reported", {{"A", 80, true, "WPA2"}, {"B", 60, true, "WPA2"}}, false},
        {"empty scan", {}, false},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        CHECK(wifi_scan_spans_multiple_bands(row.scan) == row.offered);
    }
}
