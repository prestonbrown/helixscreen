// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "host_identity.h"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <initializer_list>
#include <mutex>
#include <string>
#if !defined(HELIX_PLATFORM_ESP32)
// Interface enumeration only; newlib has no ifaddrs and the URL parsing below
// needs none of it.
#include <arpa/inet.h>
#include <ifaddrs.h>
#include <netdb.h>
#include <netinet/in.h>
#include <sys/socket.h>
#endif
#include "text_io.h"

#include <unistd.h>
#include <unordered_map>

namespace helix {
namespace {

std::mutex g_cache_mutex;
std::unordered_map<std::string, bool> g_cache;

bool is_loopback_literal(std::string_view host) {
    if (host.empty())
        return true;
    const std::string h = helix::text_io::to_lower(host);
    return h == "localhost" || h == "127.0.0.1" || h == "::1";
}

#if defined(HELIX_PLATFORM_ESP32)
// IDF has no gethostname(). A firmware panel is never the machine klipper runs
// on, so co-location is false there by construction rather than by measurement.
bool matches_own_hostname(std::string_view) {
    return false;
}
#else
bool matches_own_hostname(std::string_view host) {
    const std::string own = helix::local_hostname();
    return !own.empty() && helix::text_io::to_lower(host) == helix::text_io::to_lower(own);
}
#endif

#if defined(HELIX_PLATFORM_ESP32)
// newlib has no ifaddrs; a single-NIC firmware cannot be reached at one of its
// own addresses under a different name, so the hostname check above settles it.
bool matches_local_interface_ip(std::string_view) {
    return false;
}
#else
bool matches_local_interface_ip(std::string_view host) {
    in_addr v4{};
    in6_addr v6{};
    const std::string h(host);
    const bool is_v4 = inet_pton(AF_INET, h.c_str(), &v4) == 1;
    const bool is_v6 = !is_v4 && inet_pton(AF_INET6, h.c_str(), &v6) == 1;
    if (!is_v4 && !is_v6)
        return false;

    ifaddrs* ifap = nullptr;
    if (getifaddrs(&ifap) != 0)
        return false;

    bool found = false;
    for (auto* p = ifap; p; p = p->ifa_next) {
        if (!p->ifa_addr)
            continue;
        if (is_v4 && p->ifa_addr->sa_family == AF_INET) {
            auto* sin = reinterpret_cast<sockaddr_in*>(p->ifa_addr);
            if (sin->sin_addr.s_addr == v4.s_addr) {
                found = true;
                break;
            }
        } else if (is_v6 && p->ifa_addr->sa_family == AF_INET6) {
            auto* sin6 = reinterpret_cast<sockaddr_in6*>(p->ifa_addr);
            if (std::memcmp(&sin6->sin6_addr, &v6, sizeof(v6)) == 0) {
                found = true;
                break;
            }
        }
    }
    freeifaddrs(ifap);
    return found;
}
#endif

} // namespace

std::string local_hostname() {
#if defined(HELIX_PLATFORM_ESP32)
    return {};
#else
    char buf[256] = {};
    if (gethostname(buf, sizeof(buf) - 1) != 0) {
        return {};
    }
    return buf;
#endif
}

bool is_moonraker_on_same_host(std::string_view host) {
    std::string key(host);
    {
        std::lock_guard<std::mutex> lock(g_cache_mutex);
        auto it = g_cache.find(key);
        if (it != g_cache.end())
            return it->second;
    }

    const bool result = is_loopback_literal(host) || names_this_machine(host);

    std::lock_guard<std::mutex> lock(g_cache_mutex);
    g_cache.emplace(std::move(key), result);
    return result;
}

bool names_this_machine(std::string_view host) {
    return !host.empty() && (matches_own_hostname(host) || matches_local_interface_ip(host));
}

std::string moonraker_connect_host(const std::string& saved_host, bool names_this_machine,
                                   const std::vector<std::string>& listeners) {
    if (!names_this_machine || saved_host.empty() || is_loopback_literal(saved_host)) {
        return saved_host;
    }
    const auto reaches_loopback = [](const std::string& listener) {
        return listener.rfind("0.0.0.0:", 0) == 0 || listener.rfind("127.", 0) == 0;
    };
    if (!listeners.empty() && std::none_of(listeners.begin(), listeners.end(), reaches_loopback)) {
        return saved_host;
    }
    return "127.0.0.1";
}

void invalidate_host_identity_cache() {
    std::lock_guard<std::mutex> lock(g_cache_mutex);
    g_cache.clear();
}

namespace {

/// The host of @p url when it starts with one of @p schemes ("ws://", ...).
std::string extract_host_for_schemes(const std::string& url,
                                     std::initializer_list<std::string_view> schemes) {
    std::string remainder;
    for (std::string_view scheme : schemes) {
        if (url.compare(0, scheme.size(), scheme) == 0) {
            remainder = url.substr(scheme.size());
            break;
        }
    }
    if (remainder.empty()) {
        return ""; // Empty input, unknown scheme, or nothing after it
    }

    // Handle IPv6 addresses in brackets [::1]
    if (remainder[0] == '[') {
        auto close_bracket = remainder.find(']');
        if (close_bracket != std::string::npos) {
            // Return content between brackets (the IPv6 address)
            return remainder.substr(1, close_bracket - 1);
        }
        return ""; // Malformed IPv6
    }

    // The host ends at the port separator, or at the path when there is no port.
    const std::string authority = remainder.substr(0, remainder.find('/'));
    return authority.substr(0, authority.find(':'));
}

} // namespace

std::string extract_host_from_websocket_url(const std::string& url) {
    return extract_host_for_schemes(url, {"ws://", "wss://"});
}

std::string extract_host_from_url(const std::string& url) {
    return extract_host_for_schemes(url, {"http://", "https://", "ws://", "wss://"});
}

bool is_loopback_host(std::string_view host) {
    return !host.empty() && is_loopback_literal(host);
}

std::string canonical_ip(std::string ip) {
    if (auto pct = ip.find('%'); pct != std::string::npos)
        ip.resize(pct);
    if (ip.rfind("::ffff:", 0) == 0 && ip.find('.') != std::string::npos)
        ip.erase(0, 7);
    return ip;
}

std::vector<std::string> local_interface_ips() {
    std::vector<std::string> ips;
#if !defined(HELIX_PLATFORM_ESP32)
    ifaddrs* list = nullptr;
    if (getifaddrs(&list) != 0)
        return ips;
    char buf[NI_MAXHOST];
    for (ifaddrs* ifa = list; ifa; ifa = ifa->ifa_next) {
        if (!ifa->ifa_addr)
            continue;
        int family = ifa->ifa_addr->sa_family;
        if (family != AF_INET && family != AF_INET6)
            continue;
        socklen_t len = family == AF_INET ? sizeof(sockaddr_in) : sizeof(sockaddr_in6);
        if (getnameinfo(ifa->ifa_addr, len, buf, sizeof(buf), nullptr, 0, NI_NUMERICHOST) == 0)
            ips.push_back(canonical_ip(buf));
    }
    freeifaddrs(list);
#endif
    return ips;
}

std::string select_lan_ipv4(const std::vector<std::string>& ips) {
    for (const auto& ip : ips) {
        const bool v4 = ip.find(':') == std::string::npos && ip.find('.') != std::string::npos;
        if (!v4 || ip.rfind("127.", 0) == 0 || ip.rfind("169.254.", 0) == 0 ||
            ip.rfind("0.", 0) == 0) {
            continue;
        }
        return ip;
    }
    return {};
}

} // namespace helix
