// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "bonjour_printers.h"

#include "../catch_amalgamated.hpp"

using namespace helix;

namespace {

BonjourService service(std::string name, std::string host, uint16_t port,
                       std::vector<std::string> addresses) {
    BonjourService s;
    s.instance_name = std::move(name);
    s.hostname = std::move(host);
    s.port = port;
    s.addresses = std::move(addresses);
    return s;
}

} // namespace

TEST_CASE("preferred_ipv4_address picks a LAN IPv4 address first", "[bonjour]") {
    CHECK(preferred_ipv4_address({"fe80::1", "192.168.1.20"}) == "192.168.1.20");
    CHECK(preferred_ipv4_address({"169.254.3.4", "10.0.0.7"}) == "10.0.0.7");
    CHECK(preferred_ipv4_address({"169.254.3.4", "fe80::1"}) == "169.254.3.4");
    // A printer advertised by this host resolves to loopback as well as its LAN address.
    CHECK(preferred_ipv4_address({"::1", "127.0.0.1", "172.16.19.113"}) == "172.16.19.113");
    CHECK(preferred_ipv4_address({"127.0.0.1", "169.254.3.4"}) == "169.254.3.4");
    CHECK(preferred_ipv4_address({"::1", "127.0.0.1"}) == "127.0.0.1");
    CHECK(preferred_ipv4_address({"fe80::1", "2001:db8::5"}).empty());
    CHECK(preferred_ipv4_address({}).empty());
}

TEST_CASE("split_bonjour_service_type separates type and domain", "[bonjour]") {
    auto full = split_bonjour_service_type("_moonraker._tcp.local");
    CHECK(full.type == "_moonraker._tcp");
    CHECK(full.domain == "local.");

    auto dotted = split_bonjour_service_type("_pdl-datastream._tcp.local.");
    CHECK(dotted.type == "_pdl-datastream._tcp");
    CHECK(dotted.domain == "local.");

    auto bare = split_bonjour_service_type("_ipp._tcp");
    CHECK(bare.type == "_ipp._tcp");
    CHECK(bare.domain == "local.");

    auto udp = split_bonjour_service_type("_x._udp.example.com");
    CHECK(udp.type == "_x._udp");
    CHECK(udp.domain == "example.com.");
}

TEST_CASE("bonjour_printers lists only resolved services, once each", "[bonjour]") {
    BonjourService named = service("Voron", "voron.local.", 7125, {"fe80::1", "192.168.1.20"});
    named.txt.model_name = "Voron 2.4";

    const auto printers = bonjour_printers({
        named,
        service("Pending", "", 0, {}),                               // not resolved yet
        service("NoV4", "v6only.local.", 7125, {"fe80::9"}),         // no IPv4 address
        service("Twin", "voron-eth.local.", 7125, {"192.168.1.20"}), // same IP:port
        service("Trident", "trident.local.", 7126, {"192.168.1.30"}),
    });

    REQUIRE(printers.size() == 2);
    CHECK(printers[0].name == "Voron 2.4");
    CHECK(printers[0].hostname == "voron.local.");
    CHECK(printers[0].ip_address == "192.168.1.20");
    CHECK(printers[0].port == 7125);
    CHECK(printers[0].model == "Voron 2.4");
    CHECK(printers[1].name == "trident");
    CHECK(printers[1].ip_address == "192.168.1.30");
    CHECK(printers[1].port == 7126);
}

TEST_CASE("bonjour_printers names a printer from TXT ty, then product", "[bonjour]") {
    BonjourService product_only = service("A", "a.local.", 7125, {"10.0.0.1"});
    product_only.txt.product = "Prusa Core One";
    BonjourService both = service("B", "b.local.", 7125, {"10.0.0.2"});
    both.txt.product = "Generic";
    both.txt.model_name = "Voron 2.4";

    const auto printers = bonjour_printers({product_only, both});
    REQUIRE(printers.size() == 2);
    CHECK(printers[0].name == "Prusa Core One");
    CHECK(printers[1].name == "Voron 2.4");
}

TEST_CASE("discovered_printers_differ compares the set of IP and port", "[bonjour]") {
    const auto a = bonjour_printers({service("A", "a.local.", 7125, {"10.0.0.1"}),
                                     service("B", "b.local.", 7125, {"10.0.0.2"})});
    const auto reversed = bonjour_printers({service("B", "b.local.", 7125, {"10.0.0.2"}),
                                            service("A", "a.local.", 7125, {"10.0.0.1"})});
    const auto moved = bonjour_printers({service("A", "a.local.", 7125, {"10.0.0.1"}),
                                         service("B", "b.local.", 7125, {"10.0.0.3"})});
    CHECK_FALSE(discovered_printers_differ(a, reversed));
    CHECK(discovered_printers_differ(a, moved));
    CHECK(discovered_printers_differ(a, {a[0]}));
}
