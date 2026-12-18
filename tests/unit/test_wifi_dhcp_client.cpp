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
    std::vector<std::string> orphans_stopped;
    std::vector<pid_t> renewed;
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
        p.stop_orphan = [this](const std::string& iface) { orphans_stopped.push_back(iface); };
        p.renew = [this](pid_t pid) { renewed.push_back(pid); };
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
        keeper.release("wlan0");
        CHECK(sys.stopped == std::vector<pid_t>{4242});
        CHECK(sys.orphans_stopped.empty());
        CHECK(keeper.client_pid() == -1);

        keeper.release("wlan0");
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
        keeper.release("wlan0");
        CHECK(sys.orphans_stopped.empty());
    }

    SECTION("another DHCP client already serves the interface; only a leftover of ours is "
            "stopped") {
        sys.other_client = true;
        DhcpClientKeeper keeper(true, sys.probes(), milliseconds(0));
        CHECK(keeper.on_joined("wlan0", false, kT0) == Outcome::OtherClient);
        keeper.release("wlan0");
        CHECK(sys.stopped.empty());
        CHECK(sys.orphans_stopped == std::vector<std::string>{"wlan0"});
    }

    SECTION("the join already has an address") {
        DhcpClientKeeper keeper(true, sys.probes(), milliseconds(0));
        CHECK(keeper.on_joined("wlan0", true, kT0) == Outcome::HasAddress);
        CHECK_FALSE(keeper.join_pending());
    }

    CHECK(sys.started.empty());
}

TEST_CASE("DHCP keeper renews its client when another link's carrier changes", "[wifi_dhcp]") {
    FakeSystem sys;
    DhcpClientKeeper keeper(true, sys.probes(), milliseconds(0));

    auto at = [](int s) { return kT0 + std::chrono::seconds(s); };
    CHECK_FALSE(keeper.on_other_carriers("eth0=1", at(0))); // no client of ours yet
    REQUIRE(keeper.on_joined("wlan0", false, kT0) == Outcome::Started);

    CHECK_FALSE(keeper.on_other_carriers("eth0=1", at(0))); // the baseline
    CHECK_FALSE(keeper.on_other_carriers("eth0=1", at(1)));
    CHECK_FALSE(keeper.on_other_carriers("eth0=0", at(2))); // one reading is not settled
    CHECK(keeper.on_other_carriers("eth0=0", at(3)));
    CHECK(sys.renewed == std::vector<pid_t>{4242});

    SECTION("a carrier that flaps back before it settles asks nothing") {
        CHECK_FALSE(keeper.on_other_carriers("eth0=1", at(4)));
        CHECK_FALSE(keeper.on_other_carriers("eth0=0", at(5)));
        CHECK_FALSE(keeper.on_other_carriers("eth0=1", at(6)));
        CHECK_FALSE(keeper.on_other_carriers("eth0=0", at(7)));
        CHECK(sys.renewed.size() == 1);
    }
    SECTION("a settled change waits out the gap after the last renew") {
        CHECK_FALSE(keeper.on_other_carriers("eth0=1", at(4)));
        CHECK_FALSE(keeper.on_other_carriers("eth0=1", at(5)));
        CHECK_FALSE(keeper.on_other_carriers("eth0=1", at(12)));
        CHECK(keeper.on_other_carriers("eth0=1", at(13)));
        CHECK(sys.renewed.size() == 2);
    }
    SECTION("no client of ours, nothing to renew") {
        keeper.release("wlan0");
        CHECK_FALSE(keeper.on_other_carriers("eth0=1", at(20)));
        CHECK_FALSE(keeper.on_other_carriers("eth0=1", at(21)));
        CHECK(sys.renewed.size() == 1);
    }
}

TEST_CASE("other_carriers reads every other interface's carrier", "[wifi_dhcp]") {
    namespace fs = std::filesystem;
    const fs::path root = fs::temp_directory_path() /
                          ("helix_dhcp_carrier_" + std::to_string(static_cast<long>(::getpid())));
    fs::remove_all(root);
    auto add = [&](const std::string& name, const char* carrier) {
        fs::create_directories(root / "class/net" / name);
        if (carrier)
            std::ofstream(root / "class/net" / name / "carrier") << carrier << "\n";
    };
    add("wlan0", "1");
    add("lo", "1");
    add("usb0", nullptr); // down: the kernel refuses to read carrier
    add("eth0", "0");
    CHECK(helix::wifi::detail::other_carriers(root.string(), "wlan0") == "eth0=0 usb0=0");
    add("eth0", "1");
    CHECK(helix::wifi::detail::other_carriers(root.string(), "wlan0") == "eth0=1 usb0=0");
    fs::remove_all(root);
}

TEST_CASE("DHCP keeper start failure is reported and owns nothing", "[wifi_dhcp]") {
    FakeSystem sys;
    sys.next_pid = -1;
    DhcpClientKeeper keeper(true, sys.probes(), milliseconds(0));
    CHECK(keeper.on_joined("wlan0", false, kT0) == Outcome::StartFailed);
    CHECK(keeper.client_pid() == -1);
    keeper.release("wlan0");
    CHECK(sys.stopped.empty());
}

TEST_CASE("argv_serves_iface recognizes the DHCP clients serving an interface", "[wifi_dhcp]") {
    using helix::wifi::detail::argv_serves_iface;
    const std::vector<std::string> ifaces{"lo", "eth0", "wlan0"};
    using Argv = std::vector<std::string>;
    // Each row names Argv: gcc 15 finds a bare braced list ambiguous for the tuple.
    const auto [argv, serves] = GENERATE_REF(table<Argv, bool>({
        {Argv{"udhcpc", "-i", "wlan0", "-b"}, true},
        {Argv{"/sbin/udhcpc", "-iwlan0"}, true},
        {Argv{"udhcpc", "--interface=wlan0"}, true},
        {Argv{"udhcpc", "-i", "eth0", "-p", "/var/run/udhcpc.pid"}, false},
        {Argv{"udhcpc", "-b"}, false}, // no interface named: BusyBox serves eth0 by default
        {Argv{"udhcpc", "-fqi", "wlan0"}, true},
        {Argv{"udhcpc", "-bqiwlan0"}, true},
        {Argv{"udhcpc", "-fqi", "eth0", "-s", "wlan0"}, false}, // a value, not the interface
        {Argv{"udhcpc", "-p", "wlan0", "-i", "eth0"}, false},
        {Argv{"udhcpc", "--interface", "wlan0"}, true},
        {Argv{"/bin/busybox", "udhcpc", "-i", "wlan0"}, true},
        {Argv{"busybox", "udhcpc", "-i", "eth0"}, false},
        {Argv{"dhclient", "-pf", "wlan0", "eth0"}, false},
        {Argv{"dhclient", "-v", "-pf", "/run/d.pid", "wlan0"}, true},
        {Argv{"dhclient", "wlan0"}, true},
        {Argv{"dhclient", "eth0"}, false},
        {Argv{"dhcpcd", "-q", "-b"}, true}, // manages every interface
        {Argv{"dhcpcd", "-q", "eth0"}, false},
        {Argv{"dhcpcd", "wlan0"}, true},
        {Argv{"/lib/systemd/systemd-networkd"}, true},
        {Argv{"wpa_supplicant", "-i", "wlan0"}, false},
        {Argv{"sh", "-c", "udhcpc -i wlan0"}, false},
        {Argv{}, false},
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

TEST_CASE("orphan_client_pid adopts only a client with exactly our command line", "[wifi_dhcp]") {
    namespace fs = std::filesystem;
    const fs::path root = fs::temp_directory_path() /
                          ("helix_dhcp_orphan_" + std::to_string(static_cast<long>(::getpid())));
    fs::remove_all(root);
    fs::create_directories(root / "proc/321");
    const std::string pidfile = (root / "udhcpc.pid").string();
    std::ofstream(pidfile) << "321\n";
    auto set_cmdline = [&](const std::string& nul_argv) {
        std::ofstream(root / "proc/321/cmdline", std::ios::binary) << nul_argv;
    };
    using helix::wifi::detail::orphan_client_pid;
    const std::string proc = (root / "proc").string();

    const std::string ours("udhcpc\0-f\0-R\0-i\0wlan0\0-p\0/tmp/helix-udhcpc.wlan0.pid\0", 53);
    set_cmdline(ours);
    CHECK(orphan_client_pid(proc, pidfile, "wlan0", "") == 321);

    SECTION("a recycled pid running something else") {
        set_cmdline(std::string("sleep\0"
                                "100\0",
                                10));
        CHECK(orphan_client_pid(proc, pidfile, "wlan0", "") == -1);
    }
    SECTION("someone else's udhcpc on the same interface") {
        set_cmdline(std::string("udhcpc\0-i\0wlan0\0", 16));
        CHECK(orphan_client_pid(proc, pidfile, "wlan0", "") == -1);
    }
    SECTION("ours with the shipped event script, which the command line must name") {
        const std::string with_script =
            ours + std::string("-s\0/opt/helixscreen/bin/helix-udhcpc.sh\0", 40);
        set_cmdline(with_script);
        CHECK(orphan_client_pid(proc, pidfile, "wlan0", "/opt/helixscreen/bin/helix-udhcpc.sh") ==
              321);
        CHECK(orphan_client_pid(proc, pidfile, "wlan0", "") == -1);
    }
    SECTION("ours, but for another interface") {
        CHECK(orphan_client_pid(proc, pidfile, "wlan1", "") == -1);
    }
    SECTION("no process, or no usable pidfile") {
        fs::remove_all(root / "proc/321");
        CHECK(orphan_client_pid(proc, pidfile, "wlan0", "") == -1);
        std::ofstream(pidfile) << "garbage\n";
        CHECK(orphan_client_pid(proc, pidfile, "wlan0", "") == -1);
        CHECK(orphan_client_pid(proc, (root / "missing.pid").string(), "wlan0", "") == -1);
    }
    fs::remove_all(root);
}

TEST_CASE("the started client stays in the foreground and releases on stop", "[wifi_dhcp]") {
    const auto argv = helix::wifi::detail::dhcp_client_argv("wlan0", "");
    // Backgrounding (-b) would fork away from the pid we hold and stop.
    CHECK(std::find(argv.begin(), argv.end(), "-f") != argv.end());
    CHECK(std::find(argv.begin(), argv.end(), "-b") == argv.end());
    CHECK(helix::wifi::detail::argv_serves_iface(argv, "wlan0", {"wlan0"}));
}
