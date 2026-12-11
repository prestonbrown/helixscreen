// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ethernet_backend.h"

#ifdef HELIX_ENABLE_MOCKS
#include "env_knobs.h"
#include "ethernet_backend_mock.h"
#endif
#include "platform_build.h"
#include "runtime_config.h"

#include <spdlog/spdlog.h>

#ifdef HELIX_MACOS_BUILD
#include "ethernet_backend_macos.h"
#elif !defined(HELIX_SANDBOXED_APP_BUILD)
#include "ethernet_backend_linux.h"
#include "ethernet_backend_netd.h"
#include "netd_protocol.h"
#endif

#if !defined(HELIX_MACOS_BUILD) && !defined(HELIX_SANDBOXED_APP_BUILD)
#include <cerrno>
#include <cstring>
#include <dirent.h>
#include <fstream>
#include <linux/netlink.h>
#include <linux/rtnetlink.h>
#include <memory>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

namespace {

// Shared classification tables — see helix::ethernet::is_ethernet_interface.
// Reject first (loopback is equality-matched by the caller), then accept.

constexpr const char* const kRejectPrefixes[] = {
    "wlan",   "wlp", "wlx",    // WiFi
    "docker", "br-", "virbr",  // Virtual bridges
    "bridge",                  // Bridges spelled out (busybox ifconfig)
    "veth",                    // Container virtual Ethernet pairs
    "tun",    "tap",           // VPN / tunnels
    "bond",                    // Bonded interfaces (aggregate, not physical)
    "ppp",                     // Point-to-point (cellular, dial-up)
    "can",                     // CAN bus
    "sit",    "gre", "ip6tnl", // IP-over-IP tunnels
};

constexpr const char* const kEthernetPrefixes[] = {
    "eth", // Traditional kernel naming (eth0, eth1, ...)
    "eno", // systemd onboard / firmware index (eno1, ...)
    "enp", // systemd PCI bus/slot (enp3s0, ...)
    "enP", // Rockchip / Orange Pi PCI domain (enP4p65s0, ...)
    "ens", // systemd hot-plug slot (ens33, ...)
    "end", // RK3588 / NanoPi / some Radxa boards (end0, ...)
    "enx", // systemd MAC-based (USB NICs: enx001122334455)
    "em",  // biosdevname (older Dell / Fedora: em1, em2)
};

bool starts_with_any(const std::string& name, const char* const* prefixes, size_t count) {
    for (size_t i = 0; i < count; ++i) {
        const size_t len = std::strlen(prefixes[i]);
        if (name.compare(0, len, prefixes[i]) == 0)
            return true;
    }
    return false;
}

} // namespace

namespace helix::ethernet {

bool is_ethernet_interface(const std::string& name, const std::string& sysfs_root) {
    if (name.empty() || name == "lo")
        return false;
    if (starts_with_any(name, kRejectPrefixes, std::size(kRejectPrefixes)))
        return false;
    // Fast-accept well-known physical naming schemes without sysfs, so the
    // classification also works where sysfs is unavailable (containers).
    if (starts_with_any(name, kEthernetPrefixes, std::size(kEthernetPrefixes)))
        return true;

    // Unknown naming scheme — probe sysfs: a real backing device, not
    // wireless, ARPHRD_ETHER. This is the tier that catches kernel-renamed
    // NICs on embedded boards.
    const std::string base = sysfs_root + "/class/net/" + name;
    struct stat st {};
    if (::stat((base + "/device").c_str(), &st) != 0)
        return false;
    if (::stat((base + "/wireless").c_str(), &st) == 0)
        return false;
    std::ifstream type_file(base + "/type");
    if (!type_file.is_open())
        return false;
    int arp_type = -1;
    type_file >> arp_type;
    if (arp_type != 1)
        return false;
    spdlog::debug("[Ethernet] Accepted interface via sysfs probe: {}", name);
    return true;
}

std::vector<std::string> scan_sysfs_interfaces(const std::string& sysfs_root) {
    std::vector<std::string> ethernet_interfaces;
    const std::string net_dir = sysfs_root + "/class/net";

    auto dir_deleter = [](DIR* d) {
        if (d)
            closedir(d);
    };
    std::unique_ptr<DIR, decltype(dir_deleter)> dir(opendir(net_dir.c_str()), dir_deleter);
    if (!dir) {
        spdlog::trace("[Ethernet] Cannot open {}", net_dir);
        return ethernet_interfaces;
    }

    struct dirent* entry;
    while ((entry = readdir(dir.get())) != nullptr) {
        if (entry->d_name[0] == '.')
            continue; // "." and ".."
        if (is_ethernet_interface(entry->d_name, sysfs_root))
            ethernet_interfaces.emplace_back(entry->d_name);
    }
    return ethernet_interfaces;
}

} // namespace helix::ethernet

namespace helix::net {

namespace {

/// A non-blocking rtnetlink socket subscribed to link and IPv4 address changes.
class KernelLinkEvents : public LinkEvents {
  public:
    explicit KernelLinkEvents(int fd) : fd_(fd) {}
    ~KernelLinkEvents() override {
        ::close(fd_);
    }
    KernelLinkEvents(const KernelLinkEvents&) = delete;
    KernelLinkEvents& operator=(const KernelLinkEvents&) = delete;

    bool poll() override {
        bool any = false;
        char buf[4096];
        for (;;) {
            const ssize_t n = ::recv(fd_, buf, sizeof(buf), MSG_DONTWAIT);
            if (n > 0) {
                any = true;
                continue;
            }
            // ENOBUFS: the kernel dropped notifications because nobody read
            // them in time, which is itself news that something changed.
            if (n < 0 && errno == ENOBUFS) {
                any = true;
                continue;
            }
            return any;
        }
    }

  private:
    int fd_;
};

} // namespace

std::unique_ptr<LinkEvents> open_kernel_link_events() {
    const int fd = ::socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC | SOCK_NONBLOCK, NETLINK_ROUTE);
    if (fd < 0) {
        spdlog::debug("[LinkEvents] rtnetlink socket unavailable: {}", std::strerror(errno));
        return nullptr;
    }
    sockaddr_nl addr{};
    addr.nl_family = AF_NETLINK;
    addr.nl_groups = RTMGRP_LINK | RTMGRP_IPV4_IFADDR;
    if (::bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
        spdlog::debug("[LinkEvents] rtnetlink bind failed: {}", std::strerror(errno));
        ::close(fd);
        return nullptr;
    }
    return std::make_unique<KernelLinkEvents>(fd);
}

} // namespace helix::net
#endif // !HELIX_MACOS_BUILD && !HELIX_SANDBOXED_APP_BUILD

#if defined(HELIX_MACOS_BUILD) || defined(HELIX_SANDBOXED_APP_BUILD)
std::unique_ptr<helix::net::LinkEvents> helix::net::open_kernel_link_events() {
    return nullptr;
}
#endif

std::unique_ptr<EthernetBackend> EthernetBackend::create() {
    // In test mode, always use mock unless --real-ethernet was specified
#ifdef HELIX_ENABLE_MOCKS
    if (get_runtime_config()->should_mock_ethernet()) {
        spdlog::debug("[EthernetBackend] Test mode: using mock backend");
        // With no link, a --test run shows the Wi-Fi state of the screens that
        // prefer a wired connection. Unset, the default stays what a test
        // fixture left it.
        if (helix::env_flag("HELIX_MOCK_ETHERNET_DOWN")) {
            EthernetBackendMock::set_default_connected(false);
        }
        return std::make_unique<EthernetBackendMock>();
    }
#endif

#ifdef HELIX_MACOS_BUILD
    // macOS: Use native backend (handles missing interface gracefully)
    spdlog::debug("[EthernetBackend] Creating macOS backend");
    auto backend = std::make_unique<EthernetBackendMacOS>();

    if (backend->has_interface()) {
        spdlog::debug("[EthernetBackend] macOS backend initialized (interface found)");
    } else {
        spdlog::info("[EthernetBackend] No Ethernet interface found");
    }
    return backend;
#elif defined(HELIX_SANDBOXED_APP_BUILD)
    // Android or iOS app: Ethernet managed by the OS
    spdlog::info("[EthernetBackend] App build - Ethernet not managed natively");
    return nullptr;
#else
    // Linux: when the printer's network daemon owns the network, interface
    // truth comes from it (a daemon enforcing single-transport downs eth0,
    // which ioctls then misread as "no cable"); otherwise ask the OS.
    if (helix::netd::available()) {
        spdlog::debug("[EthernetBackend] Creating netd backend");
        auto backend = std::make_unique<EthernetBackendNetd>();

        if (backend->has_interface()) {
            spdlog::debug("[EthernetBackend] netd backend initialized (interface found)");
        } else {
            spdlog::info("[EthernetBackend] No Ethernet interface found");
        }
        return backend;
    }

    // Linux: Use native backend (handles missing interface gracefully)
    spdlog::debug("[EthernetBackend] Creating Linux backend");
    auto backend = std::make_unique<EthernetBackendLinux>();

    if (backend->has_interface()) {
        spdlog::debug("[EthernetBackend] Linux backend initialized (interface found)");
    } else {
        spdlog::info("[EthernetBackend] No Ethernet interface found");
    }
    return backend;
#endif
}

namespace helix::ethernet {

bool is_link_connected(bool has_ip, const std::string& operstate) {
    return has_ip && operstate != "down";
}

EthernetInfo select_interface(const std::vector<InterfaceState>& interfaces) {
    EthernetInfo info;
    if (interfaces.empty()) {
        info.status = "No Ethernet interface";
        spdlog::debug("[EthernetBackend] No Ethernet interface found");
        return info;
    }

    auto has_ip = [](const InterfaceState& iface) {
        return !iface.ip.empty() && iface.ip != "0.0.0.0" && iface.ip != "127.0.0.1";
    };

    const InterfaceState* up = nullptr;
    const InterfaceState* addressed = nullptr;
    for (const auto& iface : interfaces) {
        if (iface.operstate == "up" && has_ip(iface)) {
            up = &iface;
            break;
        }
        if (!addressed && is_link_connected(has_ip(iface), iface.operstate)) {
            addressed = &iface;
        }
    }
    const InterfaceState& selected = up ? *up : addressed ? *addressed : interfaces.front();

    info.interface = selected.name;
    info.mac_address = selected.mac;
    info.connected = is_link_connected(has_ip(selected), selected.operstate);
    if (info.connected) {
        info.ip_address = selected.ip;
        info.status = "Connected";
        spdlog::debug("[EthernetBackend] Ethernet connected: {} ({}, operstate: {})",
                      info.interface, info.ip_address, selected.operstate);
    } else if (selected.operstate == "down") {
        info.status = "No cable";
        spdlog::debug("[EthernetBackend] Ethernet cable disconnected: {} (operstate: {})",
                      info.interface, selected.operstate);
    } else {
        info.status = "No connection";
        spdlog::debug("[EthernetBackend] Ethernet interface {} has no IP (operstate: {})",
                      info.interface, selected.operstate);
    }
    return info;
}

} // namespace helix::ethernet
