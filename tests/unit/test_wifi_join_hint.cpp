// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_wifi_join_hint.cpp
 * @brief A failed Wi-Fi join names the likely cause the network and this
 *        screen's radio can tell: a WPA3-only network, or a 2.4 GHz-only radio
 *        that a band-steering router may turn away.
 */

#include "../../include/wifi_backend.h"
#include "../../include/wifi_ui_utils.h"

#include "../catch_amalgamated.hpp"

using helix::ui::wifi::JoinFailureHint;
using helix::ui::wifi::wifi_join_failure_hint;
using helix::ui::wifi::wifi_with_join_hint;

namespace {
WiFiNetwork scanned(const char* ssid, bool wpa3_only) {
    WiFiNetwork n(ssid, 70, true, "WPA3", 2412);
    n.wpa3_only = wpa3_only;
    return n;
}
} // namespace

TEST_CASE("a failed join hints at what the network or the radio rules out", "[wifi][join_hint]") {
    const std::vector<WiFiNetwork> scan{scanned("Sae", true), scanned("Mixed", false)};

    SECTION("a WPA3-only network names WPA3, whatever the radio") {
        CHECK(wifi_join_failure_hint(WiFiResult::AUTHENTICATION_FAILED, scan, "Sae", false) ==
              JoinFailureHint::Wpa3Only);
        CHECK(wifi_join_failure_hint(WiFiResult::CONNECTION_FAILED, scan, "Sae", true) ==
              JoinFailureHint::Wpa3Only);
    }

    SECTION("a radio that reported no 5 GHz band names band steering") {
        CHECK(wifi_join_failure_hint(WiFiResult::TIMEOUT, scan, "Mixed", true) ==
              JoinFailureHint::Band24Only);
        // A network missing from the scan still gets the radio's hint.
        CHECK(wifi_join_failure_hint(WiFiResult::UNKNOWN_ERROR, scan, "Gone", true) ==
              JoinFailureHint::Band24Only);
    }

    SECTION("a dual-band or undetected radio on a WPA2 network has nothing to add") {
        CHECK(wifi_join_failure_hint(WiFiResult::AUTHENTICATION_FAILED, scan, "Mixed", false) ==
              JoinFailureHint::None);
    }

    SECTION("failures the network's setup cannot explain get no hint") {
        for (WiFiResult r : {WiFiResult::PERMISSION_DENIED, WiFiResult::NETWORK_NOT_FOUND,
                             WiFiResult::UNRESPONSIVE}) {
            CAPTURE(static_cast<int>(r));
            CHECK(wifi_join_failure_hint(r, scan, "Sae", true) == JoinFailureHint::None);
        }
    }
}

TEST_CASE("a join hint goes on its own line after the failure", "[wifi][join_hint]") {
    CHECK(wifi_with_join_hint("Failed", JoinFailureHint::None) == "Failed");
    for (JoinFailureHint hint : {JoinFailureHint::Wpa3Only, JoinFailureHint::Band24Only}) {
        const std::string text = wifi_with_join_hint("Failed", hint);
        CHECK(text.rfind("Failed\n", 0) == 0);
        CHECK(text.size() > std::string("Failed\n").size());
    }
    CHECK(wifi_with_join_hint("Failed", JoinFailureHint::Wpa3Only) !=
          wifi_with_join_hint("Failed", JoinFailureHint::Band24Only));
}

TEST_CASE("an SSID is WPA3-only only when every BSS is", "[wifi][join_hint]") {
    auto merged = wifi_merge_networks_by_ssid({scanned("Home", true), scanned("Home", false)});
    REQUIRE(merged.size() == 1);
    CHECK_FALSE(merged[0].wpa3_only);
    merged = wifi_merge_networks_by_ssid({scanned("Home", true), scanned("Home", true)});
    CHECK(merged[0].wpa3_only);
}
