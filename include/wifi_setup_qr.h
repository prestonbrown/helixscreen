// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// What the first-run WiFi setup hint offers to scan while the setup access point is up:
// a WiFi code that joins a phone to the setup network, then, once a phone has joined,
// the setup page's address. Free of LVGL and ESP-IDF so the host suite tests it.

#include <string>

namespace helix {

/// A "WIFI:" payload as phone cameras read it. An empty @p password means an open network.
std::string wifi_qr_payload(const std::string& ssid, const std::string& password = "");

/// Which step of setup the hint is on.
enum class WifiSetupStep {
    JoinNetwork, ///< Nothing has joined the setup network yet.
    OpenPage,    ///< A phone is on the setup network; the next step is the setup page.
};

struct WifiSetupGuide {
    WifiSetupStep step = WifiSetupStep::JoinNetwork;
    std::string qr;  ///< The code's payload.
    std::string url; ///< The setup page, for anyone who types it.
};

/// @p ap_ssid: the setup network. @p portal_ip: the access point's address.
/// @p phone_joined: a device is connected to the setup network.
WifiSetupGuide wifi_setup_guide(const std::string& ap_ssid, const std::string& portal_ip,
                                bool phone_joined);

} // namespace helix
