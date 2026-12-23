// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "wifi_interface.h"
#include "wifi_setup_qr.h"

#include <cstdlib>
#include <fstream>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix;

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

// The first-run WiFi hint's code: join the setup network, then open the setup page.

TEST_CASE("a secured network carries WPA and its password", "[setup_qr]") {
    CHECK(wifi_qr_payload("home", "pw") == "WIFI:T:WPA;S:home;P:pw;;");
}

TEST_CASE("the WIFI format's special characters are escaped with a backslash", "[setup_qr]") {
    CHECK(wifi_qr_payload("a;b,c:d\\e\"f") == "WIFI:T:nopass;S:a\\;b\\,c\\:d\\\\e\\\"f;;");
}
