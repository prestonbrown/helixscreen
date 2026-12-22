// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_wifi_5ghz_detection.cpp
 * @brief Unit tests for WiFi 5GHz capability detection parsing functions
 */

#include "../../include/wifi_5ghz_detection.h"
#include "../../include/wifi_backend.h"

#include "../catch_amalgamated.hpp"

TEST_CASE("wifi_parse_freq_list_has_5ghz: any frequency of 5000 or above means 5 GHz",
          "[wifi][5ghz]") {
    struct Row {
        const char* text;
        bool has_5ghz;
    };
    const Row rows[] = {
        {"2412 2417 2422 2427 2432 2437 2442 2447 2452 2457 2462", false},
        {"2412 2437 5180 5240", true},
        {"5180", true},
        {"", false},
        {"FAIL", false},
        {"UNKNOWN COMMAND", false},
        {"2412 abc 5180 xyz", true},
        {"2412 abc 2437 xyz", false},
        {"2412\t5180\t5240", true},
        {"2412   5180   5240", true},
        {"  2412 5180  \n", true},
        {"\t 2412 \t 2437 \n", false},
    };
    for (const Row& row : rows) {
        INFO("\"" << row.text << "\"");
        CHECK(wifi_parse_freq_list_has_5ghz(row.text) == row.has_5ghz);
    }
}

// wifi_parse_iw_phy_has_5ghz Tests

static const char* kIwOutputDualBand = "Band 1:\n"
                                       "    Frequencies:\n"
                                       "        * 2412 MHz [1] (20.0 dBm)\n"
                                       "        * 2437 MHz [6] (20.0 dBm)\n"
                                       "        * 2462 MHz [11] (20.0 dBm)\n"
                                       "Band 2:\n"
                                       "    Frequencies:\n"
                                       "        * 5180 MHz [36] (20.0 dBm)\n"
                                       "        * 5240 MHz [48] (20.0 dBm)\n";

static const char* kIwOutput24Only = "Band 1:\n"
                                     "    Frequencies:\n"
                                     "        * 2412 MHz [1] (20.0 dBm)\n"
                                     "        * 2417 MHz [2] (20.0 dBm)\n"
                                     "        * 2422 MHz [3] (20.0 dBm)\n"
                                     "        * 2427 MHz [4] (20.0 dBm)\n"
                                     "        * 2432 MHz [5] (20.0 dBm)\n"
                                     "        * 2437 MHz [6] (20.0 dBm)\n"
                                     "        * 2442 MHz [7] (20.0 dBm)\n"
                                     "        * 2447 MHz [8] (20.0 dBm)\n"
                                     "        * 2452 MHz [9] (20.0 dBm)\n"
                                     "        * 2457 MHz [10] (20.0 dBm)\n"
                                     "        * 2462 MHz [11] (20.0 dBm)\n";

TEST_CASE("wifi_parse_iw_phy_has_5ghz: reads the MHz lines", "[wifi][5ghz]") {
    struct Row {
        const char* name;
        const char* output;
        bool has_5ghz;
    };
    const Row rows[] = {
        {"dual band", kIwOutputDualBand, true},
        {"2.4 GHz only", kIwOutput24Only, false},
        {"empty", "", false},
        {"truncated", "Band 1:\n    Frequenc", false},
        {"no MHz markers", "some random text\nwithout frequency data\n", false},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        CHECK(wifi_parse_iw_phy_has_5ghz(row.output) == row.has_5ghz);
    }
}

TEST_CASE("wifi_parse_nm_wifi_properties_has_5ghz: only a 5 GHz yes counts", "[wifi][5ghz]") {
    struct Row {
        const char* props;
        bool has_5ghz;
    };
    const Row rows[] = {
        {"WIFI-PROPERTIES.FREQ:5GHZ:yes", true},
        {"WIFI-PROPERTIES.FREQ:2GHZ:yes\nWIFI-PROPERTIES.FREQ:5GHZ:yes\nWIFI-PROPERTIES.WFD:no\n",
         true},
        {"Supports 5 GHz band", true},
        {"WIFI-PROPERTIES.FREQ:5GHZ:no", false},
        {"", false},
        {"WIFI-PROPERTIES.FREQ:2GHZ:yes\nWIFI-PROPERTIES.WFD:no\n", false},
    };
    for (const Row& row : rows) {
        INFO(row.props);
        CHECK(wifi_parse_nm_wifi_properties_has_5ghz(row.props) == row.has_5ghz);
    }
}

TEST_CASE("radio_bands: only a radio that reports no 5 GHz band is 2.4 GHz-only", "[wifi][5ghz]") {
    const std::string iw_24 = "\tFrequencies:\n\t\t* 2412 MHz [1] (20.0 dBm)\n"
                              "\t\t* 2462 MHz [11] (20.0 dBm)\n";
    const std::string iw_dual = iw_24 + "\t\t* 5180 MHz [36] (23.0 dBm)\n";

    SECTION("nmcli reports 5 GHz") {
        const auto bands = helix::wifi::radio_bands("WIFI-PROPERTIES.5GHZ:yes\n", -1, "");
        CHECK(bands.supports_5ghz);
        CHECK_FALSE(bands.known_24ghz_only);
    }
    SECTION("nmcli reports no 5 GHz") {
        const auto bands = helix::wifi::radio_bands("WIFI-PROPERTIES.5GHZ:no\n", 1, "");
        CHECK_FALSE(bands.supports_5ghz);
        CHECK(bands.known_24ghz_only);
    }
    SECTION("iw lists only 2.4 GHz channels") {
        const auto bands = helix::wifi::radio_bands("", 0, iw_24);
        CHECK_FALSE(bands.supports_5ghz);
        CHECK(bands.known_24ghz_only);
    }
    SECTION("iw lists a 5 GHz channel") {
        const auto bands = helix::wifi::radio_bands("", 0, iw_dual);
        CHECK(bands.supports_5ghz);
        CHECK_FALSE(bands.known_24ghz_only);
    }
    SECTION("both probes failed: nothing is known") {
        const auto bands = helix::wifi::radio_bands("", 127, "");
        CHECK_FALSE(bands.supports_5ghz);
        CHECK_FALSE(bands.known_24ghz_only);
    }
    SECTION("iw ran but printed no channel list: nothing is known") {
        const auto bands = helix::wifi::radio_bands("", 0, "Wiphy phy0\n");
        CHECK_FALSE(bands.known_24ghz_only);
    }
}
