// SPDX-License-Identifier: GPL-3.0-or-later
//
// TEST_MIRROR_OK: exercises the shipped ESP32 header unmodified --
//                 firmware/helixscreen-esp32/components/helixapp/wifi_station_config.h. That
//                 is production firmware code; this gate only scans include/ and src/, so
//                 a firmware/ include reads to it as no include at all.

/**
 * @file test_esp32_wifi_station_config.cpp
 * @brief The K-Touch's WiFi credential fields take a full-length SSID and a 64-hex PSK.
 */

#include "firmware/helixscreen-esp32/components/helixapp/wifi_station_config.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <string>

#include "../catch_amalgamated.hpp"

using helix::esp::copy_wifi_field;

TEST_CASE("WiFi station fields: a 64-hex PSK and a 32-character SSID are copied whole",
          "[esp32][wifi]") {
    std::array<std::uint8_t, helix::esp::kWifiPasswordField> password{};
    const std::string raw_key(64, 'a');
    REQUIRE(copy_wifi_field(password.data(), password.size(), raw_key));
    CHECK(std::string(password.begin(), password.end()) == raw_key);

    std::array<std::uint8_t, helix::esp::kWifiSsidField> ssid{};
    const std::string longest(32, 's');
    REQUIRE(copy_wifi_field(ssid.data(), ssid.size(), longest));
    CHECK(std::string(ssid.begin(), ssid.end()) == longest);
}

TEST_CASE("WiFi station fields: a short value is zero-padded, a long one refused",
          "[esp32][wifi]") {
    std::array<std::uint8_t, helix::esp::kWifiPasswordField> password;
    password.fill(0x77);
    REQUIRE(copy_wifi_field(password.data(), password.size(), "hunter22"));
    CHECK(std::string(reinterpret_cast<const char*>(password.data())) == "hunter22");
    CHECK(std::all_of(password.begin() + 8, password.end(), [](std::uint8_t b) { return b == 0; }));

    CHECK_FALSE(copy_wifi_field(password.data(), password.size(), std::string(65, 'a')));
    CHECK(std::all_of(password.begin(), password.end(), [](std::uint8_t b) { return b == 0; }));
}
