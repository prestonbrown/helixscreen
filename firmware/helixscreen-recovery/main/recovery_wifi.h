// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// WiFi for the recovery app: joins the network the HelixScreen app saved (NVS namespace "wifi",
// keys "ssid" and "psk", which WifiBackendEsp reads and writes), and runs the setup portal that
// saves one when there is none.

#include <functional>
#include <string>

namespace helix::recovery_wifi {

/// Starts the driver (station and access point interfaces). Call once.
void init();

/// Whether NVS holds a network to join.
bool saved();

/// Joins the saved network. False, with @p error, when there is none or it does not answer
/// within @p timeout_ms.
bool connect_saved(int timeout_ms, std::string& error);

/// What the portal shows on the panel: the access point to join and the address to open, or
/// the last join error.
struct PortalStatus {
    std::string ap_ssid;
    std::string address;
    std::string error; ///< empty until a join failed
};

/// Opens access point "HelixScreen-XXXX" with a form at http://192.168.4.1 that takes a network
/// and password, and answers every DNS name with that address so a phone opens the form itself.
/// Each submission is tried as a station join; the first that joins is saved to NVS. Every
/// @p saved_retry_ms the saved network, if any, is tried as well. True once a network is joined;
/// false after @p timeout_ms with none. @p show is called whenever the status changes.
bool run_portal(const std::function<void(const PortalStatus&)>& show, int timeout_ms,
                int saved_retry_ms);

} // namespace helix::recovery_wifi
