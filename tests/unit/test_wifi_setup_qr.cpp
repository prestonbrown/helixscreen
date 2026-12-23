// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_wifi_setup_qr.cpp
 * @brief The first-run WiFi hint's code: join the setup network, then open the setup page.
 */

#include "wifi_setup_qr.h"

#include "../catch_amalgamated.hpp"

using namespace helix;

TEST_CASE("a secured network carries WPA and its password", "[setup_qr]") {
    CHECK(wifi_qr_payload("home", "pw") == "WIFI:T:WPA;S:home;P:pw;;");
}

TEST_CASE("the WIFI format's special characters are escaped with a backslash", "[setup_qr]") {
    CHECK(wifi_qr_payload("a;b,c:d\\e\"f") == "WIFI:T:nopass;S:a\\;b\\,c\\:d\\\\e\\\"f;;");
}
