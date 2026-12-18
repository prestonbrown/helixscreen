// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// What the HelixScreen app's setup portal (helixapp/provisioning_esp.cpp) and the recovery app's
// WiFi portal (helixscreen-recovery/main/recovery_wifi.cpp) share: the access point's name, the
// form fields they read, the credentials they accept, and the DNS catch-all that makes a phone
// open the form on its own.

#include <cstdint>
#include <string>

namespace helix::esp::portal {

/// "HelixScreen-XXXX", from the last two bytes of the SoftAP MAC.
std::string ap_ssid();

/// Reads form field @p key from the urlencoded @p body and decodes it. False when the field is
/// missing, longer than 192 bytes as sent, or decodes to a control character.
bool extract_field(const std::string& body, const char* key, std::string& out);

/// Why @p ssid and @p psk cannot be a WiFi network, or null when they can: an SSID of 1-32
/// bytes, and a password that is empty (open), 5 or 13 characters (WEP), 8-63 characters, or
/// 64 hex digits (WPA).
const char* credentials_error(const std::string& ssid, const std::string& psk);

/// A UDP socket on port 53 of the SoftAP's address @p ap_ip_be (network order) whose reads time
/// out after @p recv_timeout_ms, or -1. Bound to that address alone, it never answers queries
/// that reach the station side.
int open_dns_socket(std::uint32_t ap_ip_be, int recv_timeout_ms);

/// Answers one DNS query on @p sock, if one arrives before the timeout, with @p ap_ip_be (network
/// order) for every name, so any domain a phone probes lands on the portal.
void dns_pump_once(int sock, std::uint32_t ap_ip_be);

} // namespace helix::esp::portal
