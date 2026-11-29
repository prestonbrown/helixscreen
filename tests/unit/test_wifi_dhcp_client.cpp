// SPDX-License-Identifier: GPL-3.0-or-later

#include "wifi_dhcp_client.h"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <unistd.h>
#include <vector>

#include "../catch_amalgamated.hpp"

using helix::wifi::DhcpClientKeeper;
using Outcome = DhcpClientKeeper::Outcome;
using std::chrono::milliseconds;

namespace {

/// What the keeper asked of the system, with the answers a case sets.
struct FakeSystem {
    bool other_client = false;
    pid_t next_pid = 4242;
    std::vector<std::string> started;
    std::vector<pid_t> stopped;
    std::vector<pid_t> exited_pids;

    DhcpClientKeeper::Probes probes() {
        DhcpClientKeeper::Probes p;
        p.client_serves = [this](const std::string&) { return other_client; };
        p.start = [this](const std::string& iface) {
            started.push_back(iface);
            return next_pid;
        };
        p.exited = [this](pid_t pid) {
            for (pid_t e : exited_pids)
                if (e == pid)
                    return true;
            return false;
        };
        p.stop = [this](pid_t pid) { stopped.push_back(pid); };
        return p;
    }
};

const auto kT0 = DhcpClientKeeper::Clock::time_point{} + std::chrono::hours(1);
const auto kAfterGrace = kT0 + DhcpClientKeeper::kStartGrace;

} // namespace

TEST_CASE("DHCP keeper starts a client for a join that nothing serves", "[wifi_dhcp]") {
    FakeSystem sys;
    DhcpClientKeeper keeper(true, sys.probes());

    CHECK(keeper.on_joined("wlan0", false, kT0) == Outcome::Waiting);
    CHECK(keeper.on_joined("wlan0", false, kAfterGrace - milliseconds(1)) == Outcome::Waiting);
    CHECK(sys.started.empty());

    CHECK(keeper.on_joined("wlan0", false, kAfterGrace) == Outcome::Started);
    REQUIRE(sys.started == std::vector<std::string>{"wlan0"});
    CHECK(keeper.client_pid() == 4242);

    SECTION("only once per join") {
        CHECK(keeper.on_joined("wlan0", false, kAfterGrace + milliseconds(5000)) ==
              Outcome::AlreadyHandled);
        CHECK(sys.started.size() == 1);
    }

    SECTION("a link that drops keeps our client, and the next join reuses it") {
        keeper.on_link_lost();
        CHECK(sys.stopped.empty());
        const auto rejoined = kAfterGrace + milliseconds(100);
        CHECK(keeper.on_joined("wlan0", false, rejoined) == Outcome::Waiting);
        CHECK(keeper.on_joined("wlan0", false, rejoined + DhcpClientKeeper::kStartGrace) ==
              Outcome::OurClientRuns);
        CHECK(sys.started.size() == 1);
    }

    SECTION("the user ending the join stops our client") {
        keeper.release();
        CHECK(sys.stopped == std::vector<pid_t>{4242});
        CHECK(keeper.client_pid() == -1);

        keeper.release();
        CHECK(sys.stopped.size() == 1);
    }

    SECTION("a client of ours that exited is started again at the next join") {
        sys.exited_pids.push_back(4242);
        keeper.on_link_lost();
        CHECK(keeper.client_pid() == -1);
        sys.next_pid = 5000;
        const auto rejoined = kAfterGrace + milliseconds(10);
        keeper.on_joined("wlan0", false, rejoined);
        CHECK(keeper.on_joined("wlan0", false, rejoined + DhcpClientKeeper::kStartGrace) ==
              Outcome::Started);
        CHECK(keeper.client_pid() == 5000);
        CHECK(sys.stopped.empty());
    }
}

TEST_CASE("DHCP keeper leaves the join alone when something else owns DHCP", "[wifi_dhcp]") {
    FakeSystem sys;

    SECTION("the board leaves DHCP to its firmware") {
        DhcpClientKeeper keeper(false, sys.probes());
        CHECK(keeper.on_joined("wlan0", false, kAfterGrace) == Outcome::Disabled);
        CHECK_FALSE(keeper.join_pending());
    }

    SECTION("another DHCP client already serves the interface, and is never stopped") {
        sys.other_client = true;
        DhcpClientKeeper keeper(true, sys.probes(), milliseconds(0));
        CHECK(keeper.on_joined("wlan0", false, kT0) == Outcome::OtherClient);
        keeper.release();
        CHECK(sys.stopped.empty());
    }

    SECTION("the join already has an address") {
        DhcpClientKeeper keeper(true, sys.probes(), milliseconds(0));
        CHECK(keeper.on_joined("wlan0", true, kT0) == Outcome::HasAddress);
        CHECK_FALSE(keeper.join_pending());
    }

    CHECK(sys.started.empty());
}

TEST_CASE("DHCP keeper start failure is reported and owns nothing", "[wifi_dhcp]") {
    FakeSystem sys;
    sys.next_pid = -1;
    DhcpClientKeeper keeper(true, sys.probes(), milliseconds(0));
    CHECK(keeper.on_joined("wlan0", false, kT0) == Outcome::StartFailed);
    CHECK(keeper.client_pid() == -1);
    keeper.release();
    CHECK(sys.stopped.empty());
}

TEST_CASE("argv_serves_iface recognizes the DHCP clients serving an interface", "[wifi_dhcp]") {
    using helix::wifi::detail::argv_serves_iface;
    const std::vector<std::string> ifaces{"lo", "eth0", "wlan0"};
    const auto [argv, serves] = GENERATE_REF(table<std::vector<std::string>, bool>({
        {{"udhcpc", "-i", "wlan0", "-b"}, true},
        {{"/sbin/udhcpc", "-iwlan0"}, true},
        {{"udhcpc", "--interface=wlan0"}, true},
        {{"udhcpc", "-i", "eth0", "-p", "/var/run/udhcpc.pid"}, false},
        {{"udhcpc", "-b"}, false}, // no interface named: BusyBox serves eth0 by default
        {{"dhclient", "wlan0"}, true},
        {{"dhclient", "eth0"}, false},
        {{"dhcpcd", "-q", "-b"}, true}, // manages every interface
        {{"dhcpcd", "-q", "eth0"}, false},
        {{"dhcpcd", "wlan0"}, true},
        {{"/lib/systemd/systemd-networkd"}, true},
        {{"wpa_supplicant", "-i", "wlan0"}, false},
        {{"sh", "-c", "udhcpc -i wlan0"}, false},
        {{}, false},
    }));
    CAPTURE(argv);
    CHECK(argv_serves_iface(argv, "wlan0", ifaces) == serves);
}

TEST_CASE("dhcp_client_serves scans a process table", "[wifi_dhcp]") {
    namespace fs = std::filesystem;
    const fs::path root = fs::temp_directory_path() /
                          ("helix_dhcp_proc_" + std::to_string(static_cast<long>(::getpid())));
    fs::remove_all(root);
    fs::create_directories(root / "sys/class/net/wlan0");
    fs::create_directories(root / "sys/class/net/eth0");
    auto add_proc = [&](const std::string& pid, const std::string& nul_argv) {
        fs::create_directories(root / "proc" / pid);
        std::ofstream(root / "proc" / pid / "cmdline", std::ios::binary) << nul_argv;
    };
    add_proc("12", std::string("udhcpc\0-i\0eth0\0", 15));
    add_proc("self", std::string("udhcpc\0-i\0wlan0\0", 16)); // not a pid directory
    const std::string proc = (root / "proc").string();
    const std::string sys = (root / "sys").string();

    CHECK_FALSE(helix::wifi::detail::dhcp_client_serves(proc, sys, "wlan0"));
    add_proc("57", std::string("/sbin/udhcpc\0-i\0wlan0\0", 22));
    CHECK(helix::wifi::detail::dhcp_client_serves(proc, sys, "wlan0"));

    fs::remove_all(root);
}

TEST_CASE("the started client stays in the foreground and releases on stop", "[wifi_dhcp]") {
    const auto argv = helix::wifi::detail::dhcp_client_argv("wlan0");
    // Backgrounding (-b) would fork away from the pid we hold and stop.
    CHECK(std::find(argv.begin(), argv.end(), "-f") != argv.end());
    CHECK(std::find(argv.begin(), argv.end(), "-b") == argv.end());
    CHECK(helix::wifi::detail::argv_serves_iface(argv, "wlan0", {"wlan0"}));
}
