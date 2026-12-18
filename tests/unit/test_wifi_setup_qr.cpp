// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_wifi_setup_qr.cpp
 * @brief The first-run WiFi hint's code: join the setup network, then open the setup page.
 */

#include "wifi_setup_qr.h"

#include "../catch_amalgamated.hpp"

using namespace helix;

TEST_CASE("an open setup network is a nopass WIFI payload", "[setup_qr]") {
    CHECK(wifi_qr_payload("HelixScreen-8CFD") == "WIFI:T:nopass;S:HelixScreen-8CFD;;");
}

TEST_CASE("a secured network carries WPA and its password", "[setup_qr]") {
    CHECK(wifi_qr_payload("home", "pw") == "WIFI:T:WPA;S:home;P:pw;;");
}

TEST_CASE("the WIFI format's special characters are escaped with a backslash", "[setup_qr]") {
    CHECK(wifi_qr_payload("a;b,c:d\\e\"f") == "WIFI:T:nopass;S:a\\;b\\,c\\:d\\\\e\\\"f;;");
}

TEST_CASE("before a phone joins, the code joins the setup network", "[setup_qr]") {
    const WifiSetupGuide g = wifi_setup_guide("HelixScreen-8CFD", "4.3.2.1", false);
    CHECK(g.step == WifiSetupStep::JoinNetwork);
    CHECK(g.qr == "WIFI:T:nopass;S:HelixScreen-8CFD;;");
    CHECK(g.url == "http://4.3.2.1");
}

TEST_CASE("once a phone has joined the setup network the code opens the setup page", "[setup_qr]") {
    const WifiSetupGuide g = wifi_setup_guide("HelixScreen-8CFD", "4.3.2.1", true);
    CHECK(g.step == WifiSetupStep::OpenPage);
    CHECK(g.qr == "http://4.3.2.1/");
    CHECK(g.url == "http://4.3.2.1");
}
