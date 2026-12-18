// SPDX-License-Identifier: GPL-3.0-or-later
#include "wifi_setup_qr.h"

namespace helix {

namespace {

// The WIFI: format escapes its own delimiters, the backslash and the quote.
std::string escape(const std::string& s) {
    std::string out;
    for (char c : s) {
        if (c == '\\' || c == ';' || c == ',' || c == ':' || c == '"') {
            out += '\\';
        }
        out += c;
    }
    return out;
}

} // namespace

std::string wifi_qr_payload(const std::string& ssid, const std::string& password) {
    if (password.empty()) {
        return "WIFI:T:nopass;S:" + escape(ssid) + ";;";
    }
    return "WIFI:T:WPA;S:" + escape(ssid) + ";P:" + escape(password) + ";;";
}

WifiSetupGuide wifi_setup_guide(const std::string& ap_ssid, const std::string& portal_ip,
                                bool phone_joined) {
    WifiSetupGuide g;
    g.url = "http://" + portal_ip;
    if (phone_joined) {
        g.step = WifiSetupStep::OpenPage;
        g.qr = g.url + "/";
    } else {
        g.step = WifiSetupStep::JoinNetwork;
        g.qr = wifi_qr_payload(ap_ssid);
    }
    return g;
}

} // namespace helix
