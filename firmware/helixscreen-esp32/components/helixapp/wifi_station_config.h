// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// The WiFi driver's station credential fields, filled without ESP-IDF types so the host suite
// tests the rule (tests/unit/test_esp32_wifi_station_config.cpp).

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string_view>

namespace helix::esp {

/// The driver's SSID and password field sizes (wifi_sta_config_t).
inline constexpr std::size_t kWifiSsidField = 32;
inline constexpr std::size_t kWifiPasswordField = 64;

/// Fills the driver field @p field of @p cap bytes with @p value, zero-padded. The fields need no
/// terminator: a 32-character SSID and a 64-character hex PSK (the raw key) each fill theirs
/// exactly. False, with the field left zeroed, when @p value does not fit.
inline bool copy_wifi_field(std::uint8_t* field, std::size_t cap, std::string_view value) {
    std::memset(field, 0, cap);
    if (value.size() > cap) {
        return false;
    }
    std::memcpy(field, value.data(), value.size());
    return true;
}

} // namespace helix::esp
