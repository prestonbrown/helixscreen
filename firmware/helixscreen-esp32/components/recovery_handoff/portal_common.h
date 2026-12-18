// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// What the HelixScreen app's setup portal (helixapp/provisioning_esp.cpp) and the recovery app's
// WiFi portal (helixscreen-recovery/main/recovery_wifi.cpp) share: the access point's name, the
// form fields they read, the credentials they accept, and the DNS catch-all that makes a phone
// open the form on its own.

#include <cstdint>
#include <string>

struct esp_netif_obj;

namespace helix::esp::portal {

/// The setup access point's address, 4.3.2.1. Not a private range on purpose: current Android
/// skips its captive-portal check when the probe host resolves to a private address and reports
/// "no internet" instead of opening the sign-in page. WLED uses the same address.
inline constexpr std::uint32_t kSetupIpHostOrder = 0x04030201;

/// Where put_ap_at() left the access point.
enum class ApAddress {
    Moved,   ///< At the new address, handing out leases there.
    KeptOld, ///< Its DHCP server would not start at the new address; back at the old one.
    NoDhcp,  ///< Its DHCP server would not start at either; joining phones get no lease.
};

/// The log line's words for @p where.
const char* ap_address_name(ApAddress where);

/// Moves the SoftAP @p ap_netif to @p ip_host_order (a /24 with itself as gateway) and has its
/// DHCP server name that address as the DNS server, so a joining phone's lookups reach the
/// portal's DNS. A DHCP server that will not restart is tried once more, then the old address
/// goes back so a phone still gets a lease. Call it before the access point starts, so no
/// phone holds a lease from the old range.
ApAddress put_ap_at(esp_netif_obj* ap_netif, std::uint32_t ip_host_order);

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
