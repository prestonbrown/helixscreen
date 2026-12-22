// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "host_identity.h"

#include <cctype>
#include <string>
#include <unistd.h>

#include "../catch_amalgamated.hpp"

TEST_CASE("host_identity — which hosts are this machine", "[host_identity]") {
    const struct {
        const char* host;
        bool same;
    } rows[] = {
        {"localhost", true},
        {"LocalHost", true}, // DNS names are case-insensitive
        {"127.0.0.1", true},
        {"::1", true},
        {"", true},
        {"127.0.0.1.example.invalid", false}, // a loopback substring is not loopback
        {"192.0.2.1", false},
        {"printer.invalid", false},
    };
    for (const auto& row : rows) {
        INFO("'" << row.host << "'");
        CHECK(helix::is_moonraker_on_same_host(row.host) == row.same);
    }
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

TEST_CASE("extract_host_from_websocket_url reads the host of a ws or wss URL", "[host_identity]") {
    const struct {
        const char* url;
        const char* host; // empty: refused
    } rows[] = {
        {"ws://192.168.1.100:7125/websocket", "192.168.1.100"},
        {"wss://printer.local:7125/websocket", "printer.local"},
        {"ws://10.0.0.5:7125", "10.0.0.5"},
        {"ws://myhost/websocket", "myhost"},
        {"ws://localhost", "localhost"},
        {"wss://[::1]:7125/websocket", "::1"},
        {"ws://[::1:7125/websocket", ""},
        {"ws://[]:7125/websocket", ""},
        {"", ""},
        {"invalid", ""},
        {"http://192.168.1.100:8080/", ""},
    };
    for (const auto& row : rows) {
        INFO("'" << row.url << "'");
        CHECK(helix::extract_host_from_websocket_url(row.url) == row.host);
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
