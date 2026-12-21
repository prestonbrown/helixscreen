// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "host_identity.h"

#include <cctype>
#include <string>
#include <unistd.h>

#include "../catch_amalgamated.hpp"

TEST_CASE("host_identity — localhost strings", "[host_identity]") {
    REQUIRE(helix::is_moonraker_on_same_host("localhost"));
    REQUIRE(helix::is_moonraker_on_same_host("127.0.0.1"));
    REQUIRE(helix::is_moonraker_on_same_host("::1"));
    REQUIRE(helix::is_moonraker_on_same_host(""));
}

TEST_CASE("host_identity — loopback literals are case-insensitive", "[host_identity]") {
    // DNS names are case-insensitive, so a host spelled "LocalHost" in config is
    // the same machine; a literal compare answers false here.
    REQUIRE(helix::is_moonraker_on_same_host("LOCALHOST"));
    REQUIRE(helix::is_moonraker_on_same_host("LocalHost"));
}

TEST_CASE("host_identity — loopback-lookalikes are not same-host", "[host_identity]") {
    // Substrings of a loopback literal must not pass.
    REQUIRE_FALSE(helix::is_moonraker_on_same_host("127.0.0.1.example.invalid"));
}

TEST_CASE("host_identity — gethostname matches", "[host_identity]") {
    char buf[256] = {};
    REQUIRE(gethostname(buf, sizeof(buf)) == 0);
    REQUIRE(helix::is_moonraker_on_same_host(buf));

    std::string upper = buf;
    for (auto& c : upper)
        c = static_cast<char>(toupper(static_cast<unsigned char>(c)));
    REQUIRE(helix::is_moonraker_on_same_host(upper));
}

TEST_CASE("host_identity — local interface IP matches", "[host_identity]") {
    REQUIRE(helix::is_moonraker_on_same_host("127.0.0.1"));
}

TEST_CASE("host_identity — clearly remote is not same-host", "[host_identity]") {
    REQUIRE_FALSE(helix::is_moonraker_on_same_host("192.0.2.1"));
    REQUIRE_FALSE(helix::is_moonraker_on_same_host("printer.invalid"));
}

TEST_CASE("extract_host_from_websocket_url parses scheme URLs", "[host_identity]") {
    // Standard WebSocket URLs (ws://)
    REQUIRE(helix::extract_host_from_websocket_url("ws://192.168.1.100:7125/websocket") ==
            "192.168.1.100");
    REQUIRE(helix::extract_host_from_websocket_url("ws://localhost:7125/websocket") == "localhost");
    REQUIRE(helix::extract_host_from_websocket_url("ws://127.0.0.1:7125/websocket") == "127.0.0.1");
    REQUIRE(helix::extract_host_from_websocket_url("ws://printer.local:7125/websocket") ==
            "printer.local");

    // Secure WebSocket URLs (wss://)
    REQUIRE(helix::extract_host_from_websocket_url("wss://printer.local:7125/websocket") ==
            "printer.local");
    REQUIRE(helix::extract_host_from_websocket_url("wss://localhost:7125/websocket") ==
            "localhost");
    REQUIRE(helix::extract_host_from_websocket_url("wss://127.0.0.1:7125/websocket") ==
            "127.0.0.1");
    REQUIRE(helix::extract_host_from_websocket_url("wss://192.168.1.100:7125/websocket") ==
            "192.168.1.100");

    // With different ports
    REQUIRE(helix::extract_host_from_websocket_url("ws://localhost:80/websocket") == "localhost");
    REQUIRE(helix::extract_host_from_websocket_url("ws://192.168.1.100:8080/websocket") ==
            "192.168.1.100");
    REQUIRE(helix::extract_host_from_websocket_url("ws://10.0.0.5:7125") == "10.0.0.5");

    // IPv6 URLs (bracketed format)
    REQUIRE(helix::extract_host_from_websocket_url("ws://[::1]:7125/websocket") == "::1");
    REQUIRE(helix::extract_host_from_websocket_url("wss://[::1]:7125/websocket") == "::1");

    REQUIRE(helix::extract_host_from_websocket_url("ws://myhost/websocket") == "myhost");

    // Edge cases
    REQUIRE(helix::extract_host_from_websocket_url("").empty());
    REQUIRE(helix::extract_host_from_websocket_url("invalid").empty());
    REQUIRE(helix::extract_host_from_websocket_url("http://192.168.1.100:8080/")
                .empty()); // unknown scheme
    REQUIRE(helix::extract_host_from_websocket_url("http://not-websocket:7125").empty());
}

TEST_CASE("extract_host_from_websocket_url edge cases", "[host_identity]") {
    SECTION("malformed IPv6 brackets") {
        // Missing closing bracket
        REQUIRE(helix::extract_host_from_websocket_url("ws://[::1:7125/websocket").empty());

        // Empty brackets
        REQUIRE(helix::extract_host_from_websocket_url("ws://[]:7125/websocket").empty());
    }

    SECTION("URLs without port") {
        REQUIRE(helix::extract_host_from_websocket_url("ws://localhost/websocket") == "localhost");
        REQUIRE(helix::extract_host_from_websocket_url("ws://192.168.1.100/path") ==
                "192.168.1.100");
    }

    SECTION("bare hostname") {
        REQUIRE(helix::extract_host_from_websocket_url("ws://localhost") == "localhost");
    }
}

TEST_CASE("extract_host_from_url reads http and websocket URLs", "[host_identity]") {
    CHECK(helix::extract_host_from_url("http://192.168.1.100:7125") == "192.168.1.100");
    CHECK(helix::extract_host_from_url("https://printer.local/moonraker") == "printer.local");
    CHECK(helix::extract_host_from_url("http://[::1]:7125") == "::1");
    CHECK(helix::extract_host_from_url("ws://localhost:7125/websocket") == "localhost");
    CHECK(helix::extract_host_from_url("ftp://printer.local").empty());
    CHECK(helix::extract_host_from_url("").empty());
}

TEST_CASE("is_loopback_host names this machine's loopback only", "[host_identity]") {
    CHECK(helix::is_loopback_host("localhost"));
    CHECK(helix::is_loopback_host("LocalHost"));
    CHECK(helix::is_loopback_host("127.0.0.1"));
    CHECK(helix::is_loopback_host("::1"));
    CHECK(helix::is_loopback_host("127.0.0.2"));
    CHECK(helix::is_loopback_host("127.255.255.254"));
    CHECK_FALSE(helix::is_loopback_host("127.example.com"));
    CHECK_FALSE(helix::is_loopback_host("1127.0.0.1"));
    CHECK_FALSE(helix::is_loopback_host("192.168.1.5"));
    CHECK_FALSE(helix::is_loopback_host("localhost.example.com"));
}

TEST_CASE("moonraker_connect_host reaches this machine's Moonraker over loopback",
          "[host_identity]") {
    const std::string lan = "192.168.1.5";

    SECTION("a LAN address of this machine, with Moonraker on the wildcard or loopback") {
        CHECK(helix::moonraker_connect_host(lan, true, {"0.0.0.0:7125"}) == "127.0.0.1");
        CHECK(helix::moonraker_connect_host(lan, true, {"127.0.0.1:7125"}) == "127.0.0.1");
        CHECK(helix::moonraker_connect_host(lan, true, {"192.168.1.5:7125", "0.0.0.0:7125"}) ==
              "127.0.0.1");
    }
    SECTION("nothing listening yet: Moonraker is still starting on its default wildcard") {
        CHECK(helix::moonraker_connect_host(lan, true, {}) == "127.0.0.1");
    }
    SECTION("a Moonraker bound only to the LAN address keeps that address") {
        CHECK(helix::moonraker_connect_host(lan, true, {"192.168.1.5:7125"}) == lan);
        CHECK(helix::moonraker_connect_host(lan, true, {"[::]:7125"}) == lan);
        CHECK(helix::moonraker_connect_host(lan, true, {"[::1]:7125"}) == lan);
    }
    SECTION("another machine keeps its address") {
        CHECK(helix::moonraker_connect_host(lan, false, {"0.0.0.0:7125"}) == lan);
        CHECK(helix::moonraker_connect_host("printer.local", false, {}) == "printer.local");
    }
    SECTION("a loopback or empty host stays as saved") {
        CHECK(helix::moonraker_connect_host("localhost", true, {"0.0.0.0:7125"}) == "localhost");
        CHECK(helix::moonraker_connect_host("::1", true, {"0.0.0.0:7125"}) == "::1");
        CHECK(helix::moonraker_connect_host("", true, {"0.0.0.0:7125"}).empty());
    }
}

TEST_CASE("names_this_machine reads this machine's name and addresses, not loopback",
          "[host_identity]") {
    char buf[256] = {};
    REQUIRE(gethostname(buf, sizeof(buf)) == 0);
    CHECK(helix::names_this_machine(buf));
    const std::string lan = helix::select_lan_ipv4(helix::local_interface_ips());
    if (!lan.empty()) {
        CHECK(helix::names_this_machine(lan));
    }
    CHECK_FALSE(helix::names_this_machine("192.0.2.1"));
    CHECK_FALSE(helix::names_this_machine("printer.invalid"));
    CHECK_FALSE(helix::names_this_machine(""));
}
