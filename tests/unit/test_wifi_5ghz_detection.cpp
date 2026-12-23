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
