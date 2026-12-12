// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// The platform-free half of Bonjour discovery: turning resolved service instances into
// the printer list. The browse and resolve themselves are platform code
// (ios/ios_mdns_discovery.mm).

#include "mdns_discovery.h"

#include <arpa/inet.h>
#include <cstdint>
#include <string>
#include <vector>

namespace helix {

/// One browsed service instance and what resolving it has found so far.
struct BonjourService {
    std::string instance_name;          ///< e.g. "Voron 2.4"
    std::string hostname;               ///< SRV target, e.g. "voron.local."
    uint16_t port = 0;                  ///< SRV port, host order
    std::vector<std::string> addresses; ///< Every address the host resolved to, either family
    MdnsTxtFields txt;
};

/// Bonjour's service type and domain for a DNS-SD name:
/// "_moonraker._tcp.local" -> {"_moonraker._tcp", "local."}. A name with no domain
/// browses "local.".
struct BonjourServiceType {
    std::string type;
    std::string domain;
};

inline BonjourServiceType split_bonjour_service_type(std::string name) {
    while (!name.empty() && name.back() == '.')
        name.pop_back();
    // The type is the "_service._proto" pair; anything after it is the domain.
    const auto proto = name.find("._tcp");
    const auto proto_udp = name.find("._udp");
    const auto at = proto != std::string::npos ? proto : proto_udp;
    if (at == std::string::npos)
        return {name, "local."};
    const auto type_end = at + 5;
    if (type_end >= name.size())
        return {name, "local."};
    return {name.substr(0, type_end), name.substr(type_end + 1) + "."};
}

/// The address a printer is reached at, best first: an IPv4 address on the LAN, then a
/// link-local one (169.254/16), then loopback (127/8, only right when the printer is this
/// host). IPv6 is never picked: connection URLs take a bare IPv4 host.
inline std::string preferred_ipv4_address(const std::vector<std::string>& addresses) {
    std::string link_local;
    std::string loopback;
    for (const auto& address : addresses) {
        in_addr parsed{};
        if (inet_pton(AF_INET, address.c_str(), &parsed) != 1)
            continue;
        const uint32_t host = ntohl(parsed.s_addr);
        if ((host >> 16) == 0xA9FEu) {
            if (link_local.empty())
                link_local = address;
        } else if ((host >> 24) == 127u) {
            if (loopback.empty())
                loopback = address;
        } else {
            return address;
        }
    }
    return !link_local.empty() ? link_local : loopback;
}

/// The printers a set of services describes, in the order given. A service missing its
/// host, port or an IPv4 address is left out, and a second service at the same IP and
/// port adds nothing.
inline std::vector<DiscoveredPrinter>
bonjour_printers(const std::vector<BonjourService>& services) {
    std::vector<DiscoveredPrinter> printers;
    for (const auto& service : services) {
        if (service.hostname.empty() || service.port == 0)
            continue;
        const std::string ip = preferred_ipv4_address(service.addresses);
        if (ip.empty())
            continue;
        auto printer = make_discovered_printer(mdns_display_name(service.txt, service.hostname),
                                               service.hostname, ip, service.port, service.txt);
        bool duplicate = false;
        for (const auto& known : printers) {
            if (known == printer) {
                duplicate = true;
                break;
            }
        }
        if (!duplicate)
            printers.push_back(std::move(printer));
    }
    return printers;
}

} // namespace helix
