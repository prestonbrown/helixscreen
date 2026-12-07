// SPDX-License-Identifier: GPL-3.0-or-later
//
// Safe hostname resolution for embedded 32-bit ARM/MIPS glibc builds (AD5M, CC1,
// SonicPad, K1). There getaddrinfo() can SIGSEGV inside __check_pf(), and the
// statically linked armv7 build aborts in dlopen when NSS loads the host's own
// libnss_*.so and libc. On those platforms this uses libhv's direct UDP DNS
// resolver and fails closed on error. Elsewhere (Pi/aarch64, desktop) it falls
// through to getaddrinfo(). This is the one file that may call into NSS
// (scripts/check_source_rules.py --rule nss-lookup).

#pragma once

#include <arpa/inet.h>
#include <cstring>
#include <netdb.h>
#include <netinet/in.h>
#include <string>
#include <sys/socket.h>
#include <vector>

#if defined(__GLIBC__) && (defined(__arm__) || defined(__mips__))
extern "C" {
#include "base/dns_resolv.h" // libhv's direct UDP DNS resolver
}
#endif

namespace helix {

/// Resolve hostname + port to a connected-ready sockaddr_in.
/// Returns 0 on success, non-zero on failure.
inline int safe_resolve(const std::string& host, int port, struct sockaddr_in& addr) {
    std::memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(static_cast<uint16_t>(port));

    // Try numeric address first (no DNS needed)
    if (inet_pton(AF_INET, host.c_str(), &addr.sin_addr) == 1) {
        return 0;
    }

#if defined(__GLIBC__) && (defined(__arm__) || defined(__mips__))
    // On embedded 32-bit glibc, getaddrinfo() can SIGSEGV inside __check_pf/
    // gaih_inet even when libnss_dns.so loads (seen as an AD5M crash,
    // fault_addr 0x62). Use direct UDP DNS resolution and fail closed if it
    // doesn't succeed — falling through to getaddrinfo() reintroduces the
    // very crash this function was written to prevent.
    {
        struct in_addr resolved;
        if (dns_resolv_resolve(host.c_str(), &resolved) == 0) {
            addr.sin_addr = resolved;
            return 0;
        }
        return -1;
    }
#else
    // Standard resolution (safe on desktop/Pi)
    struct addrinfo hints {
    }, *result = nullptr;
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    int err = getaddrinfo(host.c_str(), nullptr, &hints, &result);
    if (err != 0 || !result) {
        return err ? err : -1;
    }
    auto* sin = reinterpret_cast<struct sockaddr_in*>(result->ai_addr);
    addr.sin_addr = sin->sin_addr;
    freeaddrinfo(result);
    return 0;
#endif
}

#ifndef ESP_PLATFORM
// The firmware's lwIP has no NI_NUMERICHOST, nor INET6_ADDRSTRLEN without LWIP_IPV6,
// and the one caller, the plugin backend, is not in the firmware.

/// Every address @p host resolves to, in canonical numeric form; empty when it does not
/// resolve. An IPv6 literal comes back in inet_ntop's form, so every spelling of one
/// address compares equal. On the platforms safe_resolve() guards a name gives at most
/// one IPv4 address, from the same resolver a libhv connect uses.
inline std::vector<std::string> safe_resolve_ips(const std::string& host) {
    std::vector<std::string> ips;
    if (host.empty()) {
        return ips;
    }
    char buf[INET6_ADDRSTRLEN] = {};
    struct in6_addr v6;
    if (inet_pton(AF_INET6, host.c_str(), &v6) == 1) {
        if (inet_ntop(AF_INET6, &v6, buf, sizeof(buf))) {
            ips.emplace_back(buf);
        }
        return ips;
    }
#if defined(__GLIBC__) && (defined(__arm__) || defined(__mips__))
    struct sockaddr_in addr;
    if (safe_resolve(host, 0, addr) == 0 && inet_ntop(AF_INET, &addr.sin_addr, buf, sizeof(buf))) {
        ips.emplace_back(buf);
    }
#else
    struct addrinfo hints {
    }, *result = nullptr;
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    if (getaddrinfo(host.c_str(), nullptr, &hints, &result) != 0) {
        return ips;
    }
    for (struct addrinfo* ai = result; ai; ai = ai->ai_next) {
        if (getnameinfo(ai->ai_addr, ai->ai_addrlen, buf, sizeof(buf), nullptr, 0,
                        NI_NUMERICHOST) == 0) {
            ips.emplace_back(buf);
        }
    }
    freeaddrinfo(result);
#endif
    return ips;
}
#endif // ESP_PLATFORM

} // namespace helix
