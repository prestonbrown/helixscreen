// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "wifi_interface.h"

#include <algorithm>
#include <cstdlib>
#include <fstream>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>
#include <vector>

#include "../catch_amalgamated.hpp"

namespace {

/// Build a throwaway directory tree standing in for /sys, /proc and the
/// wpa_supplicant control directory. Real resolution logic, fake filesystem —
/// this is what makes the two-daemon case testable without the device.
struct FakeRoot {
    std::string base;

    FakeRoot() {
        char tmpl[] = "/tmp/helix-wifi-iface-XXXXXX";
        base = ::mkdtemp(tmpl);
    }
    ~FakeRoot() {
        // Recursive delete via nftw would drag in more headers than this needs;
        // the tree is shallow and fully known to us.
        std::string cmd = "rm -rf '" + base + "'";
        (void)::system(cmd.c_str());
    }

    std::string mkdirs(const std::string& rel) const {
        std::string path = base;
        size_t start = 0;
        std::string sub = rel;
        while (start <= sub.size()) {
            size_t slash = sub.find('/', start);
            std::string piece = sub.substr(0, slash == std::string::npos ? sub.size() : slash);
            ::mkdir((base + "/" + piece).c_str(), 0755);
            if (slash == std::string::npos)
                break;
            start = slash + 1;
        }
        return base + "/" + rel;
    }

    void write(const std::string& rel, const std::string& contents) const {
        const size_t slash = rel.find_last_of('/');
        if (slash != std::string::npos)
            mkdirs(rel.substr(0, slash));
        std::ofstream f(base + "/" + rel, std::ios::binary);
        f.write(contents.data(), static_cast<std::streamsize>(contents.size()));
    }

    /// /proc/<pid>/cmdline is NUL-separated argv.
    void write_cmdline(int pid, const std::vector<std::string>& argv) const {
        std::string blob;
        for (const auto& a : argv) {
            blob += a;
            blob.push_back('\0');
        }
        write("proc/" + std::to_string(pid) + "/cmdline", blob);
    }
};

helix::wifi::Roots roots_for(const FakeRoot& fr) {
    helix::wifi::Roots r;
    r.sys = fr.base + "/sys";
    r.proc = fr.base + "/proc";
    r.ctrl = fr.base + "/run/wpa_supplicant";
    return r;
}

} // namespace

TEST_CASE("resolve_interface picks the associated socket", "[wifi][interface]") {
    FakeRoot fr;
    fr.mkdirs("run/wpa_supplicant");
    fr.write("run/wpa_supplicant/wlan0", "");
    fr.write("run/wpa_supplicant/wlan1", "");
    fr.mkdirs("sys/class/net/wlan0/wireless");
    fr.mkdirs("sys/class/net/wlan1/wireless");
    fr.write_cmdline(100, {"/usr/sbin/wpa_supplicant", "-i", "wlan0", "-c",
                           "/usr/prog/wifi/wpa_supplicant.conf"});

    // wlan1 answers, but is not associated. wlan0 is.
    auto probe = [](const std::string& sock) -> std::string {
        if (sock.find("wlan0") != std::string::npos)
            return "bssid=aa:bb:cc:dd:ee:ff\nwpa_state=COMPLETED\n";
        return "wpa_state=INACTIVE\n";
    };

    const auto iface = helix::wifi::resolve_interface(roots_for(fr), probe);

    REQUIRE(iface.has_value());
    CHECK(iface->netdev == "wlan0");
    CHECK(iface->conf_path == "/usr/prog/wifi/wpa_supplicant.conf");
    CHECK(iface->daemon_pid == 100);
}

TEST_CASE("resolve_interface reads the conf of the daemon it talks to", "[wifi][interface]") {
    // The AD5X reproduction: two daemons, different -c files. The old
    // first-match /proc walk could return either. Resolution must return the
    // one owning the socket we selected.
    FakeRoot fr;
    fr.mkdirs("run/wpa_supplicant");
    fr.write("run/wpa_supplicant/wlan0", "");
    fr.mkdirs("sys/class/net/wlan0/wireless");
    fr.mkdirs("sys/class/net/wlan1/wireless");
    // Lower PID, iterated first by a naive walk, but NOT our daemon.
    fr.write_cmdline(50, {"/usr/sbin/wpa_supplicant", "-i", "wlan1", "-c", "/etc/ap-mode.conf"});
    fr.write_cmdline(90, {"/usr/sbin/wpa_supplicant", "-i", "wlan0", "-c", "/data/station.conf"});

    auto probe = [](const std::string&) { return std::string("wpa_state=COMPLETED\n"); };
    const auto iface = helix::wifi::resolve_interface(roots_for(fr), probe);

    REQUIRE(iface.has_value());
    CHECK(iface->netdev == "wlan0");
    CHECK(iface->conf_path == "/data/station.conf"); // NOT /etc/ap-mode.conf
    CHECK(iface->daemon_pid == 90);
}

TEST_CASE("resolve_interface needs an answering socket, not an association or a conf",
          "[wifi][interface]") {
    struct Row {
        const char* name;
        std::vector<std::string> daemon;
        const char* reply;
        bool found;
        const char* conf;
    };
    const Row rows[] = {
        {"nothing associated",
         {"wpa_supplicant", "-i", "wlan0", "-c", "/etc/wpa.conf"},
         "wpa_state=SCANNING\n",
         true,
         "/etc/wpa.conf"},
        // Persistence then falls back to the HelixScreen-owned store.
        {"daemon launched with -C and no -c",
         {"wpa_supplicant", "-i", "wlan0", "-C", "/run/wpa_supplicant"},
         "wpa_state=COMPLETED\n",
         true,
         ""},
        {"nothing answers", {}, "", false, ""},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        FakeRoot fr;
        fr.mkdirs("run/wpa_supplicant");
        fr.write("run/wpa_supplicant/wlan0", "");
        fr.mkdirs("sys/class/net/wlan0/wireless");
        if (!row.daemon.empty()) {
            fr.write_cmdline(100, row.daemon);
        }
        const auto iface = helix::wifi::resolve_interface(
            roots_for(fr), [&](const std::string&) { return std::string(row.reply); });

        REQUIRE(iface.has_value() == row.found);
        if (row.found) {
            CHECK(iface->netdev == "wlan0");
            CHECK(iface->conf_path == row.conf);
        }
    }
}

TEST_CASE("resolve_interface rejects a socket with no wireless netdev", "[wifi][interface]") {
    FakeRoot fr;
    fr.mkdirs("run/wpa_supplicant");
    fr.write("run/wpa_supplicant/p2p-dev-wlan0", "");
    // No sys/class/net/p2p-dev-wlan0/wireless — not a real station interface.
    auto probe = [](const std::string&) { return std::string("wpa_state=COMPLETED\n"); };

    const auto iface = helix::wifi::resolve_interface(roots_for(fr), probe);
    CHECK_FALSE(iface.has_value());
}

TEST_CASE("find_rfkill_node takes the netdev's own phy, else a wlan switch", "[wifi][interface]") {
    struct Row {
        const char* name;
        const char* phy_link;
        std::vector<std::pair<const char*, const char*>> switches; // node, type
        const char* expected;
    };
    const Row rows[] = {
        {"own phy link", "rfkill2", {{"rfkill0", "bluetooth\n"}}, "rfkill2"},
        {"wlan-typed switch",
         nullptr,
         {{"rfkill0", "bluetooth\n"}, {"rfkill1", "wlan\n"}},
         "rfkill1"},
        {"driver exposes none", nullptr, {}, nullptr},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        FakeRoot fr;
        fr.mkdirs("sys/class/net/wlan0/wireless");
        if (row.phy_link) {
            fr.mkdirs(std::string("sys/class/net/wlan0/phy80211/") + row.phy_link);
        }
        for (const auto& [node, type] : row.switches) {
            fr.write(std::string("sys/class/rfkill/") + node + "/type", type);
        }
        const auto found = helix::wifi::detail::find_rfkill_node(fr.base + "/sys", "wlan0");
        CHECK(found == (row.expected ? fr.base + "/sys/class/rfkill/" + row.expected : ""));
    }
}

TEST_CASE("has_non_wifi_network_path needs an up interface that is not WiFi", "[wifi][interface]") {
    struct Netdev {
        const char* name;
        const char* operstate;
        bool wireless;
    };
    struct Row {
        const char* name;
        std::vector<Netdev> netdevs;
        bool expected;
    };
    const Netdev wlan0{"wlan0", "up\n", true};
    const Row rows[] = {
        {"eth0 up", {wlan0, {"eth0", "up\n", false}}, true},
        {"only lo", {{"lo", "unknown\n", false}}, false},
        {"only the wifi netdev", {wlan0, {"lo", "unknown\n", false}}, false},
        // A second radio shares wlan0's failure domain.
        {"second wireless interface", {wlan0, {"wlan1", "up\n", true}}, false},
        {"eth0 down", {wlan0, {"eth0", "down\n", false}}, false},
        {"down sit0 tunnel", {wlan0, {"sit0", "down\n", false}}, false},
        {"no /sys/class/net", {}, false},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        FakeRoot fr;
        for (const auto& d : row.netdevs) {
            const std::string dir = std::string("sys/class/net/") + d.name;
            if (d.wireless) {
                fr.mkdirs(dir + "/wireless");
            }
            fr.write(dir + "/operstate", d.operstate);
        }
        CHECK(helix::wifi::detail::has_non_wifi_network_path(fr.base + "/sys", "wlan0") ==
              row.expected);
    }
}

TEST_CASE("list_wpa_daemons reads every running supplicant's command line", "[wifi][interface]") {
    struct Daemon {
        int pid;
        const char* iface;
        const char* conf;
    };
    struct Row {
        const char* name;
        std::vector<std::pair<int, std::vector<std::string>>> procs;
        std::vector<Daemon> expected;
    };
    const Row rows[] = {
        {"every daemon, separate and joined arguments, other processes skipped",
         {{100, {"/usr/sbin/wpa_supplicant", "-i", "wlan0", "-c", "/data/station.conf"}},
          {150, {"/usr/bin/klipper"}},
          {160, {"/sbin/sh", "-c", "sleep 1000"}},
          {200, {"/usr/sbin/wpa_supplicant", "-iwlan1", "-c/etc/ap-mode.conf"}}},
         {{100, "wlan0", "/data/station.conf"}, {200, "wlan1", "/etc/ap-mode.conf"}}},
        {"no -i", {{100, {"wpa_supplicant", "-c", "/etc/wpa.conf"}}}, {{100, "", "/etc/wpa.conf"}}},
        {"no -c",
         {{100, {"wpa_supplicant", "-i", "wlan0", "-C", "/run/wpa_supplicant"}}},
         {{100, "wlan0", ""}}},
        {"no processes", {}, {}},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        FakeRoot fr;
        fr.mkdirs("proc");
        for (const auto& [pid, argv] : row.procs) {
            fr.write_cmdline(pid, argv);
        }
        auto daemons = helix::wifi::detail::list_wpa_daemons(fr.base + "/proc");
        // The /proc walk has no order.
        std::sort(daemons.begin(), daemons.end(),
                  [](const auto& a, const auto& b) { return a.pid < b.pid; });
        REQUIRE(daemons.size() == row.expected.size());
        for (size_t i = 0; i < daemons.size(); ++i) {
            CHECK(daemons[i].pid == row.expected[i].pid);
            CHECK(daemons[i].iface == row.expected[i].iface);
            CHECK(daemons[i].conf_path == row.expected[i].conf);
        }
    }

    CHECK(helix::wifi::detail::list_wpa_daemons("/nonexistent/proc").empty());
    CHECK(helix::wifi::detail::list_wpa_daemons("").empty());
}
