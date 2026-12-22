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

#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using helix::ui::wifi::wifi_format_band_label;
using helix::ui::wifi::wifi_scan_spans_multiple_bands;

using helix::ui::wifi::wifi_format_band_label;
using helix::ui::wifi::wifi_scan_spans_multiple_bands;

TEST_CASE("wifi_band_flag_from_frequency classifies the WiFi bands", "[wifi][band][1189]") {
    struct Row {
        int mhz;
        uint8_t band;
    };
    const Row rows[] = {
        {2412, WIFI_BAND_2_4GHZ}, {2484, WIFI_BAND_2_4GHZ}, // ch 1, ch 14 (JP)
        {4980, WIFI_BAND_5GHZ},   {5180, WIFI_BAND_5GHZ},   // 4.9GHz allocation, ch 36
        {5825, WIFI_BAND_5GHZ},                             // ch 165
        {5955, WIFI_BAND_6GHZ},   {7115, WIFI_BAND_6GHZ},   // 6E ch 1, ch 233
        {0, WIFI_BAND_NONE},      {-1, WIFI_BAND_NONE},     {900, WIFI_BAND_NONE},
        {3600, WIFI_BAND_NONE},   {9000, WIFI_BAND_NONE},
    };
    for (const auto& row : rows) {
        CAPTURE(row.mhz);
        CHECK(wifi_band_flag_from_frequency(row.mhz) == row.band);
    }
}

TEST_CASE("Merge yields one row per SSID with the strongest BSS and every band",
          "[wifi][band][1189]") {
    constexpr uint8_t kDual = WIFI_BAND_2_4GHZ | WIFI_BAND_5GHZ;
    struct Merged {
        const char* ssid;
        int signal;
        int mhz;
        uint8_t bands;
    };
    struct Row {
        const char* name;
        std::vector<WiFiNetwork> scan;
        std::vector<Merged> expected;
    };
    const Row rows[] = {
        {"stronger 2.4GHz first",
         {{"Home", 82, true, "WPA2", 2437}, {"Home", 54, true, "WPA2", 5745}},
         {{"Home", 82, 2437, kDual}}},
        {"stronger 2.4GHz second",
         {{"Mesh", 30, true, "WPA2", 5180}, {"Mesh", 90, true, "WPA2", 2412}},
         {{"Mesh", 90, 2412, kDual}}},
        {"three same-band BSSes",
         {{"Mesh", 40, true, "WPA2", 2412},
          {"Mesh", 85, true, "WPA2", 2437},
          {"Mesh", 60, true, "WPA2", 2462}},
         {{"Mesh", 85, 2437, WIFI_BAND_2_4GHZ}}},
        {"other SSIDs stay, in first-seen order",
         {{"Alpha", 70, true, "WPA2", 2412},
          {"Beta", 50, false, "Open", 5180},
          {"Alpha", 90, true, "WPA2", 5200},
          {"Gamma", 20, true, "WPA3", 2462}},
         {{"Alpha", 90, 5200, kDual},
          {"Beta", 50, 5180, WIFI_BAND_5GHZ},
          {"Gamma", 20, 2462, WIFI_BAND_2_4GHZ}}},
        {"winner without a frequency keeps the twin's band",
         {{"NoFreq", 70, true, "WPA2"}, {"NoFreq", 40, true, "WPA2", 5180}},
         {{"NoFreq", 70, 0, WIFI_BAND_5GHZ}}},
        {"a lone row without a frequency has no band",
         {{"Solo", 60, true, "WPA2"}},
         {{"Solo", 60, 0, WIFI_BAND_NONE}}},
        {"empty scan", {}, {}},
    };

    for (const auto& row : rows) {
        INFO(row.name);
        const auto merged = wifi_merge_networks_by_ssid(row.scan);
        REQUIRE(merged.size() == row.expected.size());
        for (size_t i = 0; i < merged.size(); ++i) {
            CHECK(merged[i].ssid == row.expected[i].ssid);
            CHECK(merged[i].signal_strength == row.expected[i].signal);
            CHECK(merged[i].frequency_mhz == row.expected[i].mhz);
            CHECK(merged[i].band_mask == row.expected[i].bands);
        }
    }

    // Credentials held for the weaker BSS stay on the merged row.
    std::vector<WiFiNetwork> scan = {{"Home", 30, true, "WPA2", 5180},
                                     {"Home", 90, true, "WPA2", 2412}};
    scan[0].saved = true;
    const auto merged = wifi_merge_networks_by_ssid(scan);
    REQUIRE(merged.size() == 1);
    CHECK(merged[0].saved);
    CHECK(merged[0].security_type == "WPA2");
}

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
