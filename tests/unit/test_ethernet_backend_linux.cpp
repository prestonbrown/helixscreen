// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * EthernetBackendLinux::get_info() over a controlled interface listing and a
 * fixture sysfs tree, so the path from the kernel's answers to the reported
 * status is pinned end to end.
 */

// Subject TU is Linux-only (ethernet_backend_linux.cpp guards __APPLE__ too).
#if !defined(__APPLE__) && !defined(__ANDROID__)

#include "ethernet_backend_linux.h"
#include "ipv4_config_system.h"

#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <utility>
#include <vector>

#include "../catch_amalgamated.hpp"

namespace {

/// A sysfs root under /tmp holding class/net/<iface>/operstate files.
struct FakeSysfs {
    std::string root;

    FakeSysfs() {
        char tmpl[] = "/tmp/helix_eth_sysfs_XXXXXX";
        char* d = ::mkdtemp(tmpl);
        REQUIRE(d != nullptr);
        root = d;
    }
    ~FakeSysfs() {
        std::error_code ec;
        std::filesystem::remove_all(root, ec);
    }

    void set_operstate(const std::string& iface, const std::string& state) {
        const std::string dir = root + "/class/net/" + iface;
        std::filesystem::create_directories(dir);
        std::ofstream(dir + "/operstate") << state << "\n";
    }
};

EthernetInfo info_for(const FakeSysfs& sysfs, std::vector<helix::ethernet::InterfaceState> listed) {
    EthernetBackendLinux backend;
    backend.set_sources_for_test(
        [listed](std::vector<helix::ethernet::InterfaceState>& rows) {
            rows = listed;
            return 0;
        },
        sysfs.root);
    return backend.get_info();
}

} // namespace

TEST_CASE("Linux Ethernet get_info reads cable state from sysfs over the listed address",
          "[network][ethernet_link]") {
    struct Row {
        const char* name;
        std::vector<std::pair<const char*, const char*>> operstate;
        std::vector<helix::ethernet::InterfaceState> listed;
        bool connected;
        const char* status;
        const char* ip; ///< a disconnected port shows no leftover address
    };
    const helix::ethernet::InterfaceState eth{"eth0", "192.168.1.50", "aa:bb:cc:dd:ee:ff", ""};
    const Row rows[] = {
        {"operstate down", {{"eth0", "down"}}, {eth}, false, "No cable", ""},
        {"operstate up", {{"eth0", "up"}}, {eth}, true, "Connected", "192.168.1.50"},
        {"WiFi in the listing is skipped",
         {{"eth0", "down"}, {"wlan0", "up"}},
         {{"wlan0", "10.0.0.9", "", ""}, eth},
         false,
         "No cable",
         ""},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        FakeSysfs sysfs;
        for (const auto& [iface, state] : row.operstate) {
            sysfs.set_operstate(iface, state);
        }
        const EthernetInfo info = info_for(sysfs, row.listed);
        CHECK(info.interface == "eth0");
        CHECK(info.connected == row.connected);
        CHECK(info.status == row.status);
        CHECK(info.ip_address == row.ip);
    }

    FakeSysfs sysfs;
    EthernetBackendLinux backend;
    backend.set_sources_for_test([](std::vector<helix::ethernet::InterfaceState>&) { return -1; },
                                 sysfs.root);
    const EthernetInfo failed = backend.get_info();
    CHECK_FALSE(failed.connected);
    CHECK(failed.status == "Error querying interfaces");
}

TEST_CASE("static IPv4 is offered only through NetworkManager", "[network][ipv4]") {
    // With no store to work through, every call says so
    helix::net::Ipv4Config config;
    helix::net::Ipv4Snapshot snapshot;
    CHECK_FALSE(helix::net::store_supported(nullptr));
    CHECK(helix::net::store_read(nullptr, "eth0", {}, config).status ==
          helix::net::Ipv4Result::Status::NotSupported);
    CHECK(helix::net::store_prepare(nullptr, "eth0", {}, config, snapshot).status ==
          helix::net::Ipv4Result::Status::NotSupported);

    EthernetBackendLinux backend;
    CHECK(backend.supports_ipv4_config() == helix::net::network_manager_active());
}

#endif // !__APPLE__ && !__ANDROID__
