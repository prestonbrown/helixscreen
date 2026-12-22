// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_wifi_backend_wpa.cpp
 * @brief Protocol-level tests for WifiBackendWpaSupplicant against a fake
 *        wpa_supplicant control socket (prestonbrown/helixscreen#1407).
 *
 * The backend's control/monitor connections are AF_UNIX SOCK_DGRAM wpa_ctrl
 * handles; the fake (tests/test_helpers/wpa_fake_supplicant.h) is one bound
 * DGRAM endpoint answering the command protocol and pushing unsolicited
 * monitor events. These are the first tests that drive a SUCCESSFUL init of
 * this backend — the #1036 regression used a bound-but-silent socket, which
 * can only pin the failure path.
 *
 * The contract under test is stated on WifiBackend::trigger_scan
 * (include/wifi_backend.h): a success return obligates an eventual
 * SCAN_COMPLETE. The wpa backend's only producer of that event is the
 * unsolicited CTRL-EVENT-SCAN-RESULTS on the monitor connection — when the
 * connection dies mid-scan, or a FAIL-BUSY reply rides an in-flight scan
 * that never completes, nothing else can release the manager's scheduler
 * latch. The watchdog bounds the wait.
 */

// Subject TU is Linux-only (wifi_backend_wpa_supplicant.h guards __APPLE__ too).
#if !defined(__APPLE__)

#include "../test_helpers/config_dir_guard.h"
#include "../test_helpers/wpa_fake_supplicant.h"
#include "netd_test_server.h" // helix_test::EnvVarGuard
#include "wifi_backend_wpa_supplicant.h"
#include "wifi_regdomain.h"
#include "wifi_saved_config.h"
#include "wifi_wpa_ctrl_io.h"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>

#include "../catch_amalgamated.hpp"

using namespace helix;

namespace {

constexpr int kWatchdogMs = 250;

struct WpaFakeFixture {
    char dir_template[32];
    std::string dir;
    std::optional<helix_test::WpaFakeSupplicant> fake;

    WpaFakeFixture() {
        std::strcpy(dir_template, "/tmp/helix_wpa_fake_XXXXXX");
        char* d = ::mkdtemp(dir_template);
        REQUIRE(d != nullptr);
        dir = d;
        // Emplaced here, not member-initialized: the fake needs the dir the
        // ctor body just created.
        fake.emplace(dir);
        REQUIRE(fake->start());
        env_guard.emplace(dir);
        // Hermetic hardware: without this the suite needs a real wlan-named
        // interface, which CI runners do not have.
        net_sysfs_guard.emplace(dir);
        proc_root_guard.emplace(dir);
        // Hermetic regulatory domain: no iw unless a case installs a fake one.
        helix::wifi::regdomain::set_iw_for_test("");
    }

    ~WpaFakeFixture() {
        helix::wifi::regdomain::reset_iw_for_test();
        proc_root_guard.reset();
        net_sysfs_guard.reset();
        env_guard.reset();
        fake.reset();
        ::rmdir(dir.c_str());
    }

    std::optional<helix_test::WpaSocketDirGuard> env_guard;
    std::optional<helix_test::WpaNetSysfsGuard> net_sysfs_guard;
    std::optional<helix_test::WpaProcRootGuard> proc_root_guard;
};

/// Counts SCAN_COMPLETE dispatches from a backend under test.
struct ScanEventCounter {
    std::mutex m;
    std::condition_variable cv;
    int count = 0;

    void register_with(WifiBackend& backend) {
        backend.register_event_callback("SCAN_COMPLETE", [this](const std::string&) {
            std::lock_guard<std::mutex> lock(m);
            ++count;
            cv.notify_all();
        });
    }

    bool wait_for(int target, int timeout_ms = 5000) {
        std::unique_lock<std::mutex> lock(m);
        return cv.wait_for(lock, std::chrono::milliseconds(timeout_ms),
                           [this, target] { return count >= target; });
    }

    int get() {
        std::lock_guard<std::mutex> lock(m);
        return count;
    }
};

} // namespace

TEST_CASE("wpa scan watchdog resolves a scan whose event never comes", "[network][wpa][1407]") {
    WpaFakeFixture fx;
    WifiBackendWpaSupplicant backend(kWatchdogMs);
    REQUIRE(backend.start().success());
    REQUIRE(backend.is_running());

    ScanEventCounter events;
    events.register_with(backend);

    // The daemon accepts the SCAN but the monitor connection is about to die
    // in spirit: no CTRL-EVENT-SCAN-RESULTS will ever arrive. (The fake
    // simply never pushes one.)
    WiFiError result = backend.trigger_scan();
    REQUIRE(result.success());
    // One snapshot: two commands() calls would return two distinct vectors,
    // and mixing their iterators is UB.
    const std::vector<std::string> cmds = fx.fake->commands();
    REQUIRE(1 == std::count(cmds.begin(), cmds.end(), "SCAN"));

    // Pre-#1407 this wait timed out forever: nothing else in the backend
    // could discharge the obligation, and the manager's scheduler latched.
    REQUIRE(events.wait_for(1, 10 * kWatchdogMs));
}

TEST_CASE("wpa ctrl request outcomes", "[network][wpa][2066]") {
    using helix::wifi::detail::classify_ctrl_request;
    using helix::wifi::detail::CtrlRequestOutcome;
    CHECK(classify_ctrl_request(0) == CtrlRequestOutcome::Reply);
    CHECK(classify_ctrl_request(-2) == CtrlRequestOutcome::TimedOut);
    CHECK(classify_ctrl_request(-1) == CtrlRequestOutcome::Failed);
    // A send refused for a socket that is gone never reached a daemon. A
    // later error, or a send failing for another reason, is not that.
    using helix::wifi::kWpaCtrlNotSent;
    CHECK(classify_ctrl_request(kWpaCtrlNotSent, ECONNREFUSED) == CtrlRequestOutcome::PeerGone);
    CHECK(classify_ctrl_request(kWpaCtrlNotSent, ENOTCONN) == CtrlRequestOutcome::PeerGone);
    CHECK(classify_ctrl_request(kWpaCtrlNotSent, EMSGSIZE) == CtrlRequestOutcome::Failed);
    CHECK(classify_ctrl_request(-1, ECONNREFUSED) == CtrlRequestOutcome::Failed);
    CHECK(classify_ctrl_request(-2, ECONNREFUSED) == CtrlRequestOutcome::TimedOut);
}

// A datagram already queued on the control connection was sent before the
// next request and cannot be its reply. Read as one, SCAN "fails" with the
// text of whatever command it belonged to (#2066).
TEST_CASE("wpa a stale reply on the control socket is not the next command's answer",
          "[network][wpa][2066]") {
    WpaFakeFixture fx;
    WifiBackendWpaSupplicant backend(kWatchdogMs);
    REQUIRE(backend.start().success());

    fx.fake->set_trailing_datagram("PING", "bssid=70:f8:2b:66:9c:60\nwpa_state=COMPLETED\n");
    REQUIRE(backend.send_command("PING") == "PONG");
    for (int i = 0; i < 200 && fx.fake->trailing_sent() == 0; ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    REQUIRE(fx.fake->trailing_sent() == 1);
    // Delivery is synchronous on AF_UNIX, but let the datagram settle in the queue.
    std::this_thread::sleep_for(std::chrono::milliseconds(20));

    WiFiError scan = backend.trigger_scan();
    CHECK(scan.success());
    CHECK(scan.technical_msg.find("wpa_state") == std::string::npos);
    backend.stop();
}

// wpa_ctrl waits 10 s for a reply, so this case does too. The daemon answers
// the timed-out request after the client gave up; that late answer must reach
// no live connection, and the next command must read its own reply.
TEST_CASE("wpa a reply that arrives after its request timed out does not poison the next",
          "[network][wpa][2066][slow]") {
    WpaFakeFixture fx;
    WifiBackendWpaSupplicant backend(kWatchdogMs);
    REQUIRE(backend.start().success());

    fx.fake->set_reply("STATUS", "wpa_state=COMPLETED\n");
    fx.fake->delay_next_reply("STATUS", 10500);
    CHECK(backend.send_command("STATUS").empty());

    for (int i = 0; i < 300 && fx.fake->late_replies_sent() == 0; ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    REQUIRE(fx.fake->late_replies_sent() == 1);
    CHECK(fx.fake->late_replies_delivered() == 0);

    CHECK(backend.send_command("PING") == "PONG");
    backend.stop();
}

TEST_CASE("wpa SCAN_RESULTS event disarms the watchdog", "[network][wpa][1407]") {
    WpaFakeFixture fx;
    WifiBackendWpaSupplicant backend(kWatchdogMs);
    REQUIRE(backend.start().success());

    ScanEventCounter events;
    events.register_with(backend);

    REQUIRE(backend.trigger_scan().success());

    // The real resolution path: the monitor event arrives long before the
    // bound.
    fx.fake->push_event("<3>CTRL-EVENT-SCAN-RESULTS \n");
    REQUIRE(events.wait_for(1, kWatchdogMs));

    // Past the watchdog bound the completion must not fire a second time.
    std::this_thread::sleep_for(std::chrono::milliseconds(4 * kWatchdogMs));
    REQUIRE(events.get() == 1);
}

TEST_CASE("wpa stop with a scan outstanding stays silent and reusable", "[network][wpa][1407]") {
    WpaFakeFixture fx;
    WifiBackendWpaSupplicant backend(kWatchdogMs);
    REQUIRE(backend.start().success());

    ScanEventCounter events;
    events.register_with(backend);

    // A scan is accepted and left unresolved — outstanding when stop() lands.
    REQUIRE(backend.trigger_scan().success());

    backend.stop();
    REQUIRE_FALSE(backend.is_running());

    // No synthetic completion from teardown: the owner resolves the scheduler
    // when IT stops the backend (the #1405 division). The wpa event loop
    // deliberately stays alive across stop(), so an uncleared watchdog would
    // fire here — this is the assertion that catches it.
    std::this_thread::sleep_for(std::chrono::milliseconds(4 * kWatchdogMs));
    REQUIRE(events.get() == 0);

    // The internal single-flight flag was cleared: after start() reuse, a
    // new scan is accepted and completes normally.
    REQUIRE(backend.start().success());
    REQUIRE(backend.trigger_scan().success());
    fx.fake->push_event("<3>CTRL-EVENT-SCAN-RESULTS \n");
    REQUIRE(events.wait_for(1));
}

TEST_CASE("wpa reads the configured country, and FAIL as none", "[network][wpa][wifi_country]") {
    WpaFakeFixture fx;
    WifiBackendWpaSupplicant backend(kWatchdogMs);
    REQUIRE(backend.start().success());

    std::string code = "stale";
    fx.fake->set_reply("GET country", "DE");
    REQUIRE(backend.get_country(code).success());
    CHECK(code == "DE");

    // wpa_supplicant answers FAIL when no country= is configured: the world domain.
    fx.fake->set_reply("GET country", "FAIL\n");
    REQUIRE(backend.get_country(code).success());
    CHECK(code.empty());
}

TEST_CASE("wpa reports the kernel's domain when iw can read it", "[network][wpa][wifi_country]") {
    WpaFakeFixture fx;
    WifiBackendWpaSupplicant backend(kWatchdogMs);
    CHECK_FALSE(backend.supports_country());
    REQUIRE(backend.start().success());
    CHECK(backend.supports_country());

    // A domain set outside wpa_supplicant (cfg80211's ieee80211_regdom): its
    // own config has none, the kernel has DE.
    const std::string iw = fx.dir + "/fake_iw";
    {
        std::FILE* f = std::fopen(iw.c_str(), "w");
        REQUIRE(f != nullptr);
        std::fputs("#!/bin/sh\n[ \"$1 $2\" = \"reg get\" ] || exit 1\n"
                   "printf 'global\\ncountry DE: DFS-ETSI\\n'\n",
                   f);
        std::fclose(f);
        REQUIRE(::chmod(iw.c_str(), 0755) == 0);
    }
    helix::wifi::regdomain::set_iw_for_test(iw);
    fx.fake->set_reply("GET country", "FAIL\n");

    std::string code;
    REQUIRE(backend.get_country(code).success());
    CHECK(code == "DE");

    helix::wifi::regdomain::set_iw_for_test("");
    ::unlink(iw.c_str());
}

TEST_CASE("wpa set_country sends SET country, then SAVE_CONFIG", "[network][wpa][wifi_country]") {
    WpaFakeFixture fx;
    WifiBackendWpaSupplicant backend(kWatchdogMs);
    REQUIRE(backend.start().success());

    REQUIRE(backend.set_country("us").success());
    const std::vector<std::string> cmds = fx.fake->commands();
    const auto set = std::find(cmds.begin(), cmds.end(), "SET country US");
    REQUIRE(set != cmds.end());
    CHECK(std::find(set, cmds.end(), "SAVE_CONFIG") != cmds.end());

    // A code outside ISO 3166 never reaches the control socket.
    const size_t before = fx.fake->commands().size();
    CHECK(backend.set_country("ZZ").result == WiFiResult::INVALID_PARAMETERS);
    CHECK(fx.fake->commands().size() == before);
}

TEST_CASE("wpa REGDOM-CHANGE reaches the manager as REGDOM_CHANGE",
          "[network][wpa][wifi_country]") {
    // Declared before the backend so they outlive its event thread.
    std::mutex m;
    std::condition_variable cv;
    std::string seen;

    WpaFakeFixture fx;
    WifiBackendWpaSupplicant backend(kWatchdogMs);
    REQUIRE(backend.start().success());

    backend.register_event_callback("REGDOM_CHANGE", [&](const std::string& data) {
        std::lock_guard<std::mutex> lock(m);
        seen = data;
        cv.notify_all();
    });

    fx.fake->push_event("<3>CTRL-EVENT-REGDOM-CHANGE init=USER type=COUNTRY alpha2=US");
    std::unique_lock<std::mutex> lock(m);
    REQUIRE(cv.wait_for(lock, std::chrono::seconds(5), [&] { return !seen.empty(); }));
    CHECK(seen.find("alpha2=US") != std::string::npos);
}

// A hidden AP broadcasts no SSID, so it never matches the supplicant's
// beacon-based scan selection: the join only completes when the backend asks
// for a directed probe via scan_ssid=1. The visible join must not ask, or
// every ordinary connect pays a full-channel probe sweep.
// Vendor firmwares relocate the control interface (-O); the backend finds it
// from the daemon's command line in the process table it was pointed at.
TEST_CASE("wpa finds a relocated control directory from the daemon's -O", "[network][wpa]") {
    WpaFakeFixture fx;
    fx.env_guard.reset(); // no HELIX_WPA_SOCKET_DIR: the -O path is the only route
    const std::string pid_dir = fx.dir + "/proc/4242";
    REQUIRE(std::filesystem::create_directories(pid_dir));
    {
        std::FILE* f = std::fopen((pid_dir + "/cmdline").c_str(), "wb");
        REQUIRE(f != nullptr);
        const std::string argv = std::string("/usr/sbin/wpa_supplicant") + '\0' + "-B" + '\0' +
                                 "-O" + '\0' + fx.dir + '\0';
        std::fwrite(argv.data(), 1, argv.size(), f);
        std::fclose(f);
    }

    WifiBackendWpaSupplicant backend(kWatchdogMs);
    CHECK(backend.start().success());
    backend.stop();
}

// The standard control directory is root:netdev 0750, so a service user
// outside netdev cannot list it. That is a permission problem with a fix the
// user can apply, not a missing daemon.
TEST_CASE("wpa reports an unreadable control directory as permission denied", "[network][wpa]") {
    if (::geteuid() == 0) {
        SKIP("root reads a mode-0000 directory, so the denial cannot be staged");
    }
    // The backend always also searches the standard system directories, so a
    // host running a real supplicant would answer with its socket instead.
    for (const char* system_dir :
         {"/run/wpa_supplicant", "/var/run/wpa_supplicant", "/etc/wifi/wpa_supplicant/sockets"}) {
        if (std::filesystem::exists(system_dir)) {
            SKIP("host has a real wpa_supplicant control directory: " << system_dir);
        }
    }
    WpaFakeFixture fx;
    const std::string locked = fx.dir + "/locked";
    REQUIRE(std::filesystem::create_directory(locked));
    REQUIRE(::chmod(locked.c_str(), 0) == 0);
    fx.env_guard.emplace(locked);

    WifiBackendWpaSupplicant backend(kWatchdogMs);
    backend.set_silent(true);
    WiFiError result = backend.start();
    ::chmod(locked.c_str(), 0700);
    ::rmdir(locked.c_str());

    CHECK(result.result == WiFiResult::PERMISSION_DENIED);
}

namespace {
/// A wlan rfkill switch at <base>/sys/class/rfkill/rfkill0 whose `soft` file
/// reads `soft` and cannot be written, like the root-owned 0644 sysfs file a
/// non-root service user sees. The fixture's sysfs guard removes it; this only
/// restores write permission first.
struct ReadOnlyRfkill {
    std::string dir;
    ReadOnlyRfkill(const std::string& base, const char* soft) {
        dir = base + "/sys/class/rfkill/rfkill0";
        REQUIRE(std::filesystem::create_directories(dir));
        std::FILE* t = std::fopen((dir + "/type").c_str(), "w");
        REQUIRE(t != nullptr);
        std::fputs("wlan\n", t);
        std::fclose(t);
        std::FILE* f = std::fopen((dir + "/soft").c_str(), "w");
        REQUIRE(f != nullptr);
        std::fputs(soft, f);
        std::fclose(f);
        REQUIRE(::chmod((dir + "/soft").c_str(), 0444) == 0);
    }
    ~ReadOnlyRfkill() {
        ::chmod((dir + "/soft").c_str(), 0644);
    }
};
} // namespace

// Radio off on an unwritable switch is association-only, so radio on must be
// too: refusing it leaves the toggle stuck off for good.
TEST_CASE("wpa radio on succeeds over an unwritable rfkill switch that is not blocked",
          "[network][wpa][radio]") {
    if (::geteuid() == 0) {
        SKIP("root writes a mode-0444 file, so the unwritable switch cannot be staged");
    }
    WpaFakeFixture fx;
    ReadOnlyRfkill rfkill(fx.dir, "0\n");

    WifiBackendWpaSupplicant backend(kWatchdogMs);
    REQUIRE(backend.start().success());

    REQUIRE(backend.set_radio_enabled(false).success());
    REQUIRE_FALSE(backend.is_radio_enabled());

    WiFiError on = backend.set_radio_enabled(true);
    CHECK(on.success());
    CHECK(backend.is_radio_enabled());
    backend.stop();
}

TEST_CASE("wpa radio on still refuses a switch that stays soft-blocked", "[network][wpa][radio]") {
    if (::geteuid() == 0) {
        SKIP("root writes a mode-0444 file, so the unwritable switch cannot be staged");
    }
    WpaFakeFixture fx;
    ReadOnlyRfkill rfkill(fx.dir, "1\n");

    WifiBackendWpaSupplicant backend(kWatchdogMs);
    REQUIRE(backend.start().success());

    WiFiError on = backend.set_radio_enabled(true);
    CHECK(on.result == WiFiResult::RF_KILL_BLOCKED);
    CHECK_FALSE(backend.is_radio_enabled());
    backend.stop();
}

TEST_CASE("wpa hidden join sends scan_ssid 1; a visible join omits it", "[network][wpa][hidden]") {
    WpaFakeFixture fx;

    // Arm before start(): the backend reconciles HelixScreen's own network
    // store at start, and the connect path saves credentials there when
    // SAVE_CONFIG cannot be verified against the fake. Pointing it at a
    // throwaway dir keeps both off the developer's real config dir.
    const std::string cfg_dir = fx.dir + "/cfg";
    std::filesystem::create_directories(cfg_dir);
    helix_test::EnvVarGuard config_dir("HELIX_CONFIG_DIR");
    config_dir.set(cfg_dir);

    WifiBackendWpaSupplicant backend(kWatchdogMs);
    REQUIRE(backend.start().success());
    REQUIRE(backend.is_running());

    REQUIRE(backend.connect_network("StealthNet", "pw12345", /*is_hidden=*/true).success());
    const std::vector<std::string> hidden_cmds = fx.fake->commands();
    REQUIRE(1 == std::count(hidden_cmds.begin(), hidden_cmds.end(), "SET_NETWORK 0 scan_ssid 1"));

    // commands() accumulates across both joins, so the visible assertions
    // look only at what arrived after the hidden join's slice.
    const size_t after_hidden = fx.fake->commands().size();
    REQUIRE(backend.connect_network("VisibleNet", "pw12345", /*is_hidden=*/false).success());
    const std::vector<std::string> all_cmds = fx.fake->commands();
    const std::vector<std::string> visible_cmds(all_cmds.begin() + static_cast<long>(after_hidden),
                                                all_cmds.end());
    CHECK(0 == std::count(visible_cmds.begin(), visible_cmds.end(), "SET_NETWORK 0 scan_ssid 1"));
    // The visible join really ran end to end, so the zero above is not an
    // empty slice.
    REQUIRE(1 == std::count(visible_cmds.begin(), visible_cmds.end(),
                            "SET_NETWORK 0 ssid \"VisibleNet\""));

    std::error_code ec;
    std::filesystem::remove_all(cfg_dir, ec);
}

// The monitor connection must still be open when it detaches. libhv and
// wpa_ctrl each close the descriptor they hold, so if they shared one the
// DETACH would go out on an already-closed (or, worse, reused) fd and never
// reach the daemon - and the second close would hit whatever reused it.
TEST_CASE("wpa teardown detaches the monitor connection while it is still open",
          "[network][wpa][1293]") {
    WpaFakeFixture fx;
    auto detaches = [&fx] {
        const std::vector<std::string> cmds = fx.fake->commands();
        return std::count(cmds.begin(), cmds.end(), "DETACH");
    };

    SECTION("stop() with the event loop running") {
        WifiBackendWpaSupplicant backend(kWatchdogMs);
        REQUIRE(backend.start().success());
        REQUIRE(backend.is_running());
        REQUIRE(detaches() == 0);

        backend.stop();
        CHECK(detaches() == 1);
    }

    SECTION("destroying a backend that is still running") {
        {
            WifiBackendWpaSupplicant backend(kWatchdogMs);
            REQUIRE(backend.start().success());
            REQUIRE(backend.is_running());
            REQUIRE(detaches() == 0);
        }
        CHECK(detaches() == 1);
    }
}

namespace {

std::string scan_results(const std::vector<std::string>& rows) {
    std::string raw = "bssid / frequency / signal level / flags / ssid\n";
    for (const auto& row : rows) {
        raw += row + "\n";
    }
    return raw;
}

} // namespace

TEST_CASE("wpa scan results skip a hidden network shown as zero bytes",
          "[network][wpa][hidden_ssid]") {
    WpaFakeFixture fx;
    fx.fake->set_reply("SCAN_RESULTS",
                       scan_results({"aa:bb:cc:dd:ee:01\t2412\t-50\t[WPA2-PSK-CCMP][ESS]\tHome",
                                     "aa:bb:cc:dd:ee:02\t2437\t-60\t[WPA2-PSK-CCMP][ESS]\t"
                                     "\\x00\\x00\\x00\\x00\\x00\\x00"}));
    WifiBackendWpaSupplicant backend(kWatchdogMs);
    REQUIRE(backend.start().success());

    std::vector<WiFiNetwork> networks;
    REQUIRE(backend.get_scan_results(networks).success());
    REQUIRE(networks.size() == 1);
    CHECK(networks[0].ssid == "Home");
}

TEST_CASE("wpa learns 5 GHz support from a scan that sees a 5 GHz network",
          "[network][wpa][wifi_band]") {
    WpaFakeFixture fx;
    WifiBackendWpaSupplicant backend(kWatchdogMs);
    REQUIRE(backend.start().success());
    // The fake's frequency list names no 5 GHz channel and no iw is installed,
    // so init leaves the radio at 2.4 GHz only.
    REQUIRE_FALSE(backend.supports_5ghz());

    std::vector<WiFiNetwork> networks;
    fx.fake->set_reply("SCAN_RESULTS", scan_results({"aa:bb:cc:dd:ee:01\t2412\t-50\t[ESS]\tSlow"}));
    REQUIRE(backend.get_scan_results(networks).success());
    CHECK_FALSE(backend.supports_5ghz());

    fx.fake->set_reply("SCAN_RESULTS", scan_results({"aa:bb:cc:dd:ee:01\t2412\t-50\t[ESS]\tSlow",
                                                     "aa:bb:cc:dd:ee:02\t5180\t-70\t[ESS]\tFast"}));
    REQUIRE(backend.get_scan_results(networks).success());
    CHECK(backend.supports_5ghz());
}

TEST_CASE("wpa status reads the kernel's address when STATUS carries none",
          "[network][wpa][wifi_status_ip][wifi_dhcp_pending]") {
    WpaFakeFixture fx;
    fx.fake->set_reply("STATUS", "wpa_state=COMPLETED\nssid=Home\nfreq=2412\n");
    WifiBackendWpaSupplicant backend(kWatchdogMs);
    std::vector<std::string> asked;
    backend.set_ipv4_lookup_for_test([&asked](const std::string& netdev) {
        asked.push_back(netdev);
        return std::string("192.168.1.77");
    });
    REQUIRE(backend.start().success());

    WifiBackend::ConnectionStatus status = backend.get_status();
    REQUIRE(status.connected);
    CHECK(status.ip_address == "192.168.1.77");
    CHECK_FALSE(status.awaiting_ipv4);
    REQUIRE_FALSE(asked.empty());
    CHECK(asked.back() == "wlan0");

    SECTION("joined with no address anywhere is awaiting one") {
        backend.set_ipv4_lookup_for_test([](const std::string&) { return std::string(); });
        status = backend.get_status();
        CHECK(status.connected);
        CHECK(status.awaiting_ipv4);
    }

    SECTION("an address in STATUS is kept and the kernel is not asked") {
        fx.fake->set_reply("STATUS", "wpa_state=COMPLETED\nssid=Home\nip_address=10.0.0.5\n");
        asked.clear();
        status = backend.get_status();
        CHECK(status.ip_address == "10.0.0.5");
        CHECK_FALSE(status.awaiting_ipv4);
        CHECK(asked.empty());
    }

    SECTION("a link that is not associated reports no address") {
        fx.fake->set_reply("STATUS", "wpa_state=SCANNING\n");
        asked.clear();
        status = backend.get_status();
        CHECK_FALSE(status.connected);
        CHECK_FALSE(status.awaiting_ipv4);
        CHECK(status.ip_address.empty());
        CHECK(asked.empty());
    }

    SECTION("a dropped link drops the address STATUS still prints") {
        fx.fake->set_reply("STATUS", "wpa_state=SCANNING\nssid=Home\nip_address=10.0.0.5\n");
        asked.clear();
        status = backend.get_status();
        CHECK_FALSE(status.connected);
        CHECK_FALSE(status.awaiting_ipv4);
        CHECK(status.ip_address.empty());
        CHECK(asked.empty());
    }
}

TEST_CASE("wpa a join with no address starts a DHCP client; a disconnect stops it",
          "[network][wpa][wifi_dhcp]") {
    WpaFakeFixture fx;
    helix::ConfigDirGuard config_dir("wpa_dhcp_forget");
    fx.fake->set_reply("STATUS", "wpa_state=COMPLETED\nssid=Home\nfreq=2412\n");
    WifiBackendWpaSupplicant backend(kWatchdogMs);
    backend.set_ipv4_lookup_for_test([](const std::string&) { return std::string(); });

    std::mutex m;
    std::vector<std::string> started;
    std::vector<pid_t> stopped;
    std::vector<pid_t> renewed;
    helix::wifi::DhcpClientKeeper::Probes probes;
    probes.client_serves = [](const std::string&) { return false; };
    probes.start = [&](const std::string& iface) {
        std::lock_guard<std::mutex> lock(m);
        started.push_back(iface);
        return pid_t{777};
    };
    probes.exited = [](pid_t) { return false; };
    probes.stop = [&](pid_t pid) {
        std::lock_guard<std::mutex> lock(m);
        stopped.push_back(pid);
    };
    probes.renew = [&](pid_t pid) {
        std::lock_guard<std::mutex> lock(m);
        renewed.push_back(pid);
    };
    const std::string eth_carrier = fx.dir + "/sys/class/net/eth0/carrier";
    std::filesystem::create_directories(fx.dir + "/sys/class/net/eth0");
    std::ofstream(eth_carrier) << "1\n";
    backend.set_dhcp_keeper_for_test(std::make_unique<helix::wifi::DhcpClientKeeper>(
        true, std::move(probes), std::chrono::milliseconds(0)));
    REQUIRE(backend.start().success());

    auto started_count = [&]() {
        std::lock_guard<std::mutex> lock(m);
        return started.size();
    };
    auto wait_started = [&](size_t n) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
        while (started_count() < n && std::chrono::steady_clock::now() < deadline)
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        return started_count() >= n;
    };

    REQUIRE(backend.get_status().awaiting_ipv4);
    REQUIRE(wait_started(1));
    CHECK(started.front() == "wlan0");

    SECTION("a link that drops on its own keeps the client") {
        fx.fake->set_reply("STATUS", "wpa_state=SCANNING\n");
        CHECK_FALSE(backend.get_status().connected);
        std::lock_guard<std::mutex> lock(m);
        CHECK(stopped.empty());
    }

    SECTION("pulling the Ethernet cable makes the client renew") {
        // The watch's first reading is the baseline: give it time to take it.
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        std::ofstream(eth_carrier) << "0\n";
        // Two settled readings, a second apart.
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(6);
        bool renewed_once = false;
        while (!renewed_once && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
            std::lock_guard<std::mutex> lock(m);
            renewed_once = renewed == std::vector<pid_t>{777};
        }
        CHECK(renewed_once);
    }

    SECTION("the user's disconnect stops the client we started") {
        REQUIRE(backend.disconnect_network().success());
        std::lock_guard<std::mutex> lock(m);
        CHECK(stopped == std::vector<pid_t>{777});
    }

    SECTION("forgetting the joined network stops it, even by a name STATUS escapes") {
        fx.fake->set_reply("STATUS", "wpa_state=COMPLETED\nid=1\nssid=Caf\\xc3\\xa9\n");
        fx.fake->set_reply("LIST_NETWORKS", "network id / ssid / bssid / flags\n"
                                            "0\tOther\tany\t\n"
                                            "1\tCaf\\xc3\\xa9\tany\t[CURRENT]\n");
        SECTION("another saved network leaves it running") {
            REQUIRE(backend.forget_network("Other").success());
            std::lock_guard<std::mutex> lock(m);
            CHECK(stopped.empty());
        }
        SECTION("the joined one") {
            REQUIRE(backend.forget_network("Caf\xc3\xa9").success());
            std::lock_guard<std::mutex> lock(m);
            CHECK(stopped == std::vector<pid_t>{777});
        }
    }

    SECTION("turning Wi-Fi off stops it") {
        REQUIRE(backend.set_radio_enabled(false).success());
        std::lock_guard<std::mutex> lock(m);
        CHECK(stopped == std::vector<pid_t>{777});
    }

    backend.stop();
}

TEST_CASE("wpa_ssid_text escapes an SSID the way wpa_supplicant prints it", "[network][wpa]") {
    using helix::wifi::detail::wpa_ssid_text;
    CHECK(wpa_ssid_text("Home Net") == "Home Net");
    CHECK(wpa_ssid_text("Caf\xc3\xa9") == "Caf\\xc3\\xa9");
    CHECK(wpa_ssid_text("a\"b\\c\td\x1b") == "a\\\"b\\\\c\\td\\e");
    CHECK(helix::wifi::detail::find_network_id(
              "network id / ssid / bssid / flags\n3\tCaf\\xc3\\xa9\tany\t\n", "Caf\xc3\xa9") ==
          "3");
}

TEST_CASE("wpa shows a scanned name's real bytes and joins with them", "[network][wpa][2218]") {
    WpaFakeFixture fx;
    const std::string cfg_dir = fx.dir + "/cfg";
    std::filesystem::create_directories(cfg_dir);
    helix_test::EnvVarGuard config_dir("HELIX_CONFIG_DIR");
    config_dir.set(cfg_dir);
    // As wpa_supplicant prints them: UTF-8 bytes as \xNN, a quote and a
    // backslash escaped.
    fx.fake->set_reply("SCAN_RESULTS",
                       scan_results({"aa:bb:cc:dd:ee:01\t2412\t-50\t[ESS]\tCaf\\xc3\\xa9",
                                     "aa:bb:cc:dd:ee:02\t2437\t-60\t[ESS]\ta\\\"b\\\\c",
                                     "aa:bb:cc:dd:ee:03\t2462\t-70\t[ESS]\tPlain",
                                     // A NUL inside a name: C strings would cut it short.
                                     "aa:bb:cc:dd:ee:04\t2412\t-55\t[ESS]\tab\\x00cd"}));
    WifiBackendWpaSupplicant backend(kWatchdogMs);
    REQUIRE(backend.start().success());

    std::vector<WiFiNetwork> networks;
    REQUIRE(backend.get_scan_results(networks).success());
    std::vector<std::string> names;
    for (const auto& n : networks)
        names.push_back(n.ssid);
    std::sort(names.begin(), names.end());
    REQUIRE(names == std::vector<std::string>{"Caf\xc3\xa9", "Plain", "a\"b\\c"});

    auto joined_with = [&](const std::string& ssid) {
        const size_t before = fx.fake->commands().size();
        REQUIRE(backend.connect_network(ssid, "", false).success());
        const auto all = fx.fake->commands();
        std::vector<std::string> cmds(all.begin() + static_cast<long>(before), all.end());
        for (const auto& c : cmds)
            if (c.rfind("SET_NETWORK 0 ssid ", 0) == 0)
                return c;
        return std::string();
    };
    CHECK(joined_with("Caf\xc3\xa9") == "SET_NETWORK 0 ssid 436166c3a9");
    CHECK(joined_with("a\"b\\c") == "SET_NETWORK 0 ssid 6122625c63");
    CHECK(joined_with("Plain") == "SET_NETWORK 0 ssid \"Plain\"");
    CHECK(backend.connect_network(std::string("ab\0cd", 5), "", false).result ==
          WiFiResult::INVALID_PARAMETERS);

    std::error_code ec;
    std::filesystem::remove_all(cfg_dir, ec);
}

TEST_CASE("wpa_ssid_from_text undoes wpa_supplicant's escapes", "[network][wpa][2218]") {
    using helix::wifi::detail::wpa_ssid_from_text;
    CHECK(wpa_ssid_from_text("Home") == "Home");
    CHECK(wpa_ssid_from_text("Caf\\xc3\\xa9") == "Caf\xc3\xa9");
    CHECK(wpa_ssid_from_text("a\\\"b\\\\c\\td\\e\\n\\r") == "a\"b\\c\td\x1b\n\r");
    CHECK(wpa_ssid_from_text("tail\\") == "tail\\");     // nothing to escape
    CHECK(wpa_ssid_from_text("bad\\xZZ") == "bad\\xZZ"); // not a hex byte
    const std::string odd("q\"\\\x01\xff", 5);
    CHECK(wpa_ssid_from_text(helix::wifi::detail::wpa_ssid_text(odd)) == odd);
}

TEST_CASE("wpa config check finds a name saved in hex", "[network][wpa][2218]") {
    using helix::wifi::detail::wpa_config_has_network;
    CHECK(wpa_config_has_network("network={\n\tssid=436166c3a9\n}\n", "Caf\xc3\xa9"));
    CHECK_FALSE(wpa_config_has_network("network={\n\tssid=436166c3a9aa\n}\n", "Caf\xc3\xa9"));
    CHECK(wpa_config_has_network("network={\n\tssid=\"Home\"\n}\n", "Home"));
}

// Saved networks: joining without a password, and falling back after a join

namespace {

constexpr int kJoinWatchdogMs = 50;

constexpr const char* kTwoSavedNetworks = "network id / ssid / bssid / flags\n"
                                          "0\tHome\tany\t[CURRENT]\n"
                                          "1\tHotspot\tany\t\n";

/// The commands the fake received from index @p from on.
std::vector<std::string> commands_since(helix_test::WpaFakeSupplicant& fake, size_t from) {
    const auto all = fake.commands();
    return {all.begin() + static_cast<long>(std::min(from, all.size())), all.end()};
}

bool has_command(const std::vector<std::string>& cmds, const std::string& cmd) {
    return std::find(cmds.begin(), cmds.end(), cmd) != cmds.end();
}

/// Index of @p cmd in @p cmds, or cmds.size() when it is absent.
size_t command_position(const std::vector<std::string>& cmds, const std::string& cmd) {
    return static_cast<size_t>(std::find(cmds.begin(), cmds.end(), cmd) - cmds.begin());
}

/// A wpa fixture with HelixScreen's own network store pointed at a throwaway
/// dir: the backend reconciles that store at start.
struct SavedNetworkFixture : WpaFakeFixture {
    std::string cfg_dir;
    helix_test::EnvVarGuard config_dir{"HELIX_CONFIG_DIR"};

    SavedNetworkFixture() {
        cfg_dir = dir + "/cfg";
        std::filesystem::create_directories(cfg_dir);
        config_dir.set(cfg_dir);
        fake->set_reply("LIST_NETWORKS", kTwoSavedNetworks);
    }
    ~SavedNetworkFixture() {
        std::error_code ec;
        std::filesystem::remove_all(cfg_dir, ec);
    }
};

} // namespace

TEST_CASE("wpa LIST_NETWORKS helpers", "[network][wpa][wifi_saved]") {
    using namespace helix::wifi::detail;
    CHECK(list_network_ids(kTwoSavedNetworks) == std::vector<std::string>{"0", "1"});
    CHECK(list_network_ids("").empty());

    // What SELECT_NETWORK leaves: one enabled, the rest disabled.
    CHECK(networks_left_selected("network id / ssid / bssid / flags\n"
                                 "0\tHome\tany\t[DISABLED]\n"
                                 "1\tHotspot\tany\t[CURRENT]\n"));
    CHECK_FALSE(networks_left_selected(kTwoSavedNetworks));
    // Everything disabled is radio-off, which is not repaired.
    CHECK_FALSE(networks_left_selected("network id / ssid / bssid / flags\n"
                                       "0\tHome\tany\t[DISABLED]\n"
                                       "1\tHotspot\tany\t[DISABLED]\n"));
    // A transient back-off is not a disabled network.
    CHECK_FALSE(networks_left_selected("network id / ssid / bssid / flags\n"
                                       "0\tHome\tany\t[TEMP-DISABLED]\n"
                                       "1\tHotspot\tany\t[CURRENT]\n"));

    CHECK(event_network_id(
              "<3>CTRL-EVENT-CONNECTED - Connection to aa:bb:cc:dd:ee:ff completed [id=12 "
              "id_str=]") == "12");
    CHECK(event_network_id("<3>CTRL-EVENT-CONNECTED - Connection completed").empty());
    // A rejected key names its entry with " id=", after an SSID that holds "id=" too.
    CHECK(event_network_id("<3>CTRL-EVENT-SSID-TEMP-DISABLED id=2 ssid=\"Kid=4\" "
                           "auth_failures=1 duration=10 reason=WRONG_KEY") == "2");

    CHECK(status_joined_network_id("bssid=aa:bb\nfreq=2412\nssid=Home\nid=3\nmode=station\n"
                                   "wpa_state=COMPLETED\n") == "3");
    CHECK(status_joined_network_id("wpa_state=SCANNING\nid=3\n").empty());
    CHECK(status_joined_ssid("bssid=aa:bb\nssid=Caf\\xc3\\xa9\nwpa_state=COMPLETED\n") ==
          "Caf\xc3\xa9");
}

TEST_CASE("wpa priority_to_lead puts the joined network strictly first",
          "[network][wpa][wifi_saved]") {
    using helix::wifi::detail::priority_to_lead;
    CHECK(priority_to_lead({{"0", 0}, {"1", 0}}, "1") == std::optional<int>(1));
    CHECK(priority_to_lead({{"0", 5}, {"1", 2}, {"2", 7}}, "1") == std::optional<int>(8));
    // Already strictly highest: nothing to change.
    CHECK(priority_to_lead({{"0", 1}, {"1", 4}}, "1") == std::nullopt);
    // A tie is not a lead.
    CHECK(priority_to_lead({{"0", 4}, {"1", 4}}, "1") == std::optional<int>(5));
    // The only network has no one to lead.
    CHECK(priority_to_lead({{"1", 0}}, "1") == std::nullopt);
}

TEST_CASE("wpa scan results mark the networks wpa_supplicant has saved",
          "[network][wpa][wifi_saved]") {
    SavedNetworkFixture fx;
    fx.fake->set_reply("SCAN_RESULTS",
                       scan_results({"aa:bb:cc:dd:ee:01\t2412\t-50\t[WPA2-PSK-CCMP][ESS]\tHome",
                                     "aa:bb:cc:dd:ee:02\t2437\t-60\t[WPA2-PSK-CCMP][ESS]\tCafe"}));
    WifiBackendWpaSupplicant backend(kWatchdogMs, kJoinWatchdogMs);
    REQUIRE(backend.start().success());

    std::vector<WiFiNetwork> networks;
    REQUIRE(backend.get_scan_results(networks).success());
    REQUIRE(networks.size() == 2);
    for (const auto& net : networks) {
        CAPTURE(net.ssid);
        CHECK(net.saved == (net.ssid == "Home"));
    }
    backend.stop();
}

TEST_CASE("wpa saved join uses the stored entry and never rewrites its key",
          "[network][wpa][wifi_saved]") {
    SavedNetworkFixture fx;
    WifiBackendWpaSupplicant backend(kWatchdogMs, kJoinWatchdogMs);
    REQUIRE(backend.start().success());

    SECTION("a saved network is enabled and selected as stored") {
        const size_t before = fx.fake->commands().size();
        REQUIRE(backend.connect_saved_network("Hotspot").success());
        const auto cmds = commands_since(*fx.fake, before);
        CHECK(has_command(cmds, "ENABLE_NETWORK 1"));
        CHECK(has_command(cmds, "SELECT_NETWORK 1"));
        for (const auto& c : cmds) {
            CAPTURE(c);
            CHECK(c.rfind("SET_NETWORK", 0) != 0);
            CHECK(c != "ADD_NETWORK");
        }
    }

    SECTION("the network already joined answers at once instead of re-selecting") {
        std::atomic<int> connected{0};
        backend.register_event_callback("CONNECTED", [&](const std::string&) { ++connected; });
        fx.fake->set_reply("STATUS", "ssid=Home\nid=0\nwpa_state=COMPLETED\n");
        const size_t before = fx.fake->commands().size();
        REQUIRE(backend.connect_saved_network("Home").success());
        REQUIRE(helix_test::wait_until([&] { return connected.load() == 1; }, 5000));
        CHECK_FALSE(has_command(commands_since(*fx.fake, before), "SELECT_NETWORK 0"));
    }

    SECTION("an unsaved network is refused without touching the config") {
        const size_t before = fx.fake->commands().size();
        CHECK(backend.connect_saved_network("Cafe").result == WiFiResult::NOT_SAVED);
        const auto cmds = commands_since(*fx.fake, before);
        CHECK(cmds == std::vector<std::string>{"LIST_NETWORKS"});
    }
    backend.stop();
}

TEST_CASE("wpa join re-enables the other saved networks once it resolves",
          "[network][wpa][wifi_saved]") {
    SavedNetworkFixture fx;
    fx.fake->set_reply("GET_NETWORK 0 priority", "3");
    fx.fake->set_reply("GET_NETWORK 1 priority", "0");
    WifiBackendWpaSupplicant backend(kWatchdogMs, /*join_watchdog_ms=*/5000);
    REQUIRE(backend.start().success());

    const size_t before = fx.fake->commands().size();

    SECTION("a completed join leads the priority, then re-enables and saves") {
        REQUIRE(backend.connect_saved_network("Hotspot").success());
        // Mid-join the others stay disabled: a fallback the supplicant settled
        // on now would read as this join's success.
        CHECK_FALSE(has_command(commands_since(*fx.fake, before), "ENABLE_NETWORK all"));

        fx.fake->push_event("<3>CTRL-EVENT-CONNECTED - Connection to aa:bb:cc:dd:ee:02 completed "
                            "[id=1 id_str=]");
        REQUIRE(helix_test::wait_until(
            [&] { return has_command(commands_since(*fx.fake, before), "SAVE_CONFIG"); }, 5000));

        const auto cmds = commands_since(*fx.fake, before);
        const size_t select = command_position(cmds, "SELECT_NETWORK 1");
        const size_t priority = command_position(cmds, "SET_NETWORK 1 priority 4");
        const size_t enable_all = command_position(cmds, "ENABLE_NETWORK all");
        const size_t save = command_position(cmds, "SAVE_CONFIG");
        REQUIRE(select < cmds.size());
        REQUIRE(priority < cmds.size());
        REQUIRE(enable_all < cmds.size());
        CHECK(select < priority);
        CHECK(priority < enable_all);
        CHECK(enable_all < save);
    }

    SECTION("a connect for another network does not finish the join") {
        ScanEventCounter scans;
        scans.register_with(backend);
        REQUIRE(backend.connect_saved_network("Hotspot").success());
        fx.fake->push_event("<3>CTRL-EVENT-CONNECTED - Connection to aa:bb:cc:dd:ee:01 completed "
                            "[id=0 id_str=]");
        // Events are handled one at a time on the loop thread, so once the
        // scan event after it is delivered the CONNECTED one is fully handled.
        fx.fake->push_event("<3>CTRL-EVENT-SCAN-RESULTS \n");
        REQUIRE(scans.wait_for(1));
        CHECK_FALSE(has_command(commands_since(*fx.fake, before), "ENABLE_NETWORK all"));
    }

    SECTION("the user's disconnect re-enables without a priority change") {
        REQUIRE(backend.connect_saved_network("Hotspot").success());
        REQUIRE(backend.disconnect_network().success());
        const auto cmds = commands_since(*fx.fake, before);
        CHECK(command_position(cmds, "DISCONNECT") < command_position(cmds, "ENABLE_NETWORK all"));
        CHECK(has_command(cmds, "SAVE_CONFIG"));
        for (const auto& c : cmds)
            CHECK(c.rfind("SET_NETWORK", 0) != 0);
    }

    SECTION("turning the radio off leaves every network disabled") {
        REQUIRE(backend.connect_saved_network("Hotspot").success());
        REQUIRE(backend.set_radio_enabled(false).success());
        CHECK_FALSE(has_command(commands_since(*fx.fake, before), "ENABLE_NETWORK all"));
    }
    backend.stop();
}

TEST_CASE("wpa join that never completes re-enables the others at the watchdog",
          "[network][wpa][wifi_saved]") {
    SavedNetworkFixture fx;
    WifiBackendWpaSupplicant backend(kWatchdogMs, kJoinWatchdogMs);
    REQUIRE(backend.start().success());

    const size_t before = fx.fake->commands().size();
    REQUIRE(backend.connect_saved_network("Hotspot").success());
    REQUIRE(helix_test::wait_until(
        [&] { return has_command(commands_since(*fx.fake, before), "SAVE_CONFIG"); }, 5000));
    const auto cmds = commands_since(*fx.fake, before);
    CHECK(command_position(cmds, "ENABLE_NETWORK all") < command_position(cmds, "SAVE_CONFIG"));
    // A join that failed does not get the lead.
    for (const auto& c : cmds)
        CHECK(c.rfind("SET_NETWORK", 0) != 0);
    backend.stop();
}

TEST_CASE("wpa start re-enables networks a select left disabled", "[network][wpa][wifi_saved]") {
    SavedNetworkFixture fx;

    SECTION("one enabled, the rest disabled: repaired") {
        fx.fake->set_reply("LIST_NETWORKS", "network id / ssid / bssid / flags\n"
                                            "0\tHome\tany\t[DISABLED]\n"
                                            "1\tHotspot\tany\t\n");
        WifiBackendWpaSupplicant backend(kWatchdogMs, kJoinWatchdogMs);
        REQUIRE(backend.start().success());
        const auto cmds = fx.fake->commands();
        CHECK(command_position(cmds, "ENABLE_NETWORK all") < command_position(cmds, "SAVE_CONFIG"));
        backend.stop();
    }

    SECTION("every network disabled (radio off): left alone") {
        fx.fake->set_reply("LIST_NETWORKS", "network id / ssid / bssid / flags\n"
                                            "0\tHome\tany\t[DISABLED]\n"
                                            "1\tHotspot\tany\t[DISABLED]\n");
        WifiBackendWpaSupplicant backend(kWatchdogMs, kJoinWatchdogMs);
        REQUIRE(backend.start().success());
        CHECK_FALSE(has_command(fx.fake->commands(), "ENABLE_NETWORK all"));
        backend.stop();
    }
}

TEST_CASE("wpa a mistyped password never replaces the saved one", "[network][wpa][wifi_saved]") {
    SavedNetworkFixture fx;
    // The join runs on an entry of its own; id 2 is the one it adds.
    fx.fake->set_reply("ADD_NETWORK", "2\n");
    REQUIRE(helix::wifi::store::save({"Home", "old-password"}));
    WifiBackendWpaSupplicant backend(kWatchdogMs, /*join_watchdog_ms=*/60000,
                                     /*auth_fail_resolve_ms=*/kJoinWatchdogMs);
    REQUIRE(backend.start().success());

    auto stored_psk = [] {
        for (const auto& net : helix::wifi::store::load())
            if (net.ssid == "Home")
                return net.psk;
        return std::string("<absent>");
    };

    const size_t before = fx.fake->commands().size();
    REQUIRE(backend.connect_network("Home", "new-password", false).success());
    {
        const auto cmds = commands_since(*fx.fake, before);
        CHECK(has_command(cmds, "SET_NETWORK 2 psk \"new-password\""));
        CHECK(has_command(cmds, "SELECT_NETWORK 2"));
        // Nothing reaches the saved entry, the disk or the store mid-join.
        CHECK_FALSE(has_command(cmds, "SET_NETWORK 0 psk \"new-password\""));
        CHECK_FALSE(has_command(cmds, "SAVE_CONFIG"));
        CHECK(stored_psk() == "old-password");
    }

    SECTION("a rejected key drops the new entry and keeps the old key") {
        fx.fake->push_event("<3>CTRL-EVENT-SSID-TEMP-DISABLED id=2 ssid=\"Home\" auth_failures=1 "
                            "duration=10 reason=WRONG_KEY");
        // Resolved by the rejection, not the 60 s join watchdog.
        REQUIRE(helix_test::wait_until(
            [&] { return has_command(commands_since(*fx.fake, before), "SAVE_CONFIG"); }, 5000));
        const auto cmds = commands_since(*fx.fake, before);
        CHECK(command_position(cmds, "REMOVE_NETWORK 2") < command_position(cmds, "SAVE_CONFIG"));
        CHECK(command_position(cmds, "ENABLE_NETWORK all") < command_position(cmds, "SAVE_CONFIG"));
        CHECK_FALSE(has_command(cmds, "REMOVE_NETWORK 0"));
        CHECK(stored_psk() == "old-password");
    }

    SECTION("a proven key replaces the saved entry and is persisted") {
        fx.fake->push_event("<3>CTRL-EVENT-CONNECTED - Connection to aa:bb:cc:dd:ee:01 completed "
                            "[id=2 id_str=]");
        REQUIRE(helix_test::wait_until(
            [&] { return has_command(commands_since(*fx.fake, before), "SAVE_CONFIG"); }, 5000));
        const auto cmds = commands_since(*fx.fake, before);
        CHECK(command_position(cmds, "REMOVE_NETWORK 0") < command_position(cmds, "SAVE_CONFIG"));
        CHECK_FALSE(has_command(cmds, "REMOVE_NETWORK 2"));
        // The fake's config names no file, so HelixScreen's store holds the key. It is
        // written after SAVE_CONFIG returns, so the read waits for it.
        CHECK(helix_test::wait_until([&] { return stored_psk() == "new-password"; }, 5000));
    }
    backend.stop();
}

TEST_CASE("wpa CONNECTED names the joined network for the manager", "[network][wpa][wifi_saved]") {
    SavedNetworkFixture fx;
    fx.fake->set_reply("STATUS", "ssid=Hotspot\nid=1\nwpa_state=COMPLETED\n");
    WifiBackendWpaSupplicant backend(kWatchdogMs, kJoinWatchdogMs);
    std::mutex m;
    std::string data;
    backend.register_event_callback("CONNECTED", [&](const std::string& d) {
        std::lock_guard<std::mutex> lock(m);
        data = d;
    });
    REQUIRE(backend.start().success());
    fx.fake->push_event("<3>CTRL-EVENT-CONNECTED - Connection to aa:bb:cc:dd:ee:02 completed "
                        "[id=1 id_str=]");
    REQUIRE(helix_test::wait_until([&] {
        std::lock_guard<std::mutex> lock(m);
        return !data.empty();
    }));
    std::lock_guard<std::mutex> lock(m);
    CHECK(helix::wifi::wifi_connected_event_ssid(data) == std::optional<std::string>("Hotspot"));
    backend.stop();
}

TEST_CASE("wpa a newer join keeps the others disabled while an older one resolves",
          "[network][wpa][wifi_saved]") {
    SavedNetworkFixture fx;
    fx.fake->set_reply("ADD_NETWORK", "2\n");
    WifiBackendWpaSupplicant backend(kWatchdogMs, /*join_watchdog_ms=*/60000);
    ScanEventCounter scans;
    scans.register_with(backend);
    REQUIRE(backend.start().success());
    REQUIRE(backend.connect_network("Hotspot", "hotspot-key", false).success());

    // A second join lands between the first one's resolution and its re-enable.
    // The hook runs on the backend's loop thread: no assertions there.
    std::atomic<bool> second_join{false};
    std::atomic<bool> second_join_ok{false};
    backend.set_before_enable_others_for_test([&] {
        if (!second_join.exchange(true)) {
            second_join_ok = backend.connect_saved_network("Home").success();
        }
    });
    const size_t before = fx.fake->commands().size();
    fx.fake->push_event("<3>CTRL-EVENT-CONNECTED - Connection to aa:bb:cc:dd:ee:02 completed "
                        "[id=2 id_str=]");
    // Events are handled in order on the loop thread: once the scan event
    // behind it is delivered, the first join's finish is done.
    fx.fake->push_event("<3>CTRL-EVENT-SCAN-RESULTS \n");
    REQUIRE(scans.wait_for(1));
    REQUIRE(second_join_ok);
    {
        const auto cmds = commands_since(*fx.fake, before);
        REQUIRE(has_command(cmds, "SELECT_NETWORK 0"));
        // Re-enabling or saving after the newer SELECT would let the supplicant
        // leave it, or write its others-disabled state to disk.
        const auto select = std::find(cmds.begin(), cmds.end(), "SELECT_NETWORK 0");
        CHECK(std::find(select, cmds.end(), "ENABLE_NETWORK all") == cmds.end());
        CHECK_FALSE(has_command(cmds, "SAVE_CONFIG"));
    }

    // The newer join's finish saves for both, the first join's key included.
    backend.set_before_enable_others_for_test(nullptr);
    fx.fake->push_event("<3>CTRL-EVENT-CONNECTED - Connection to aa:bb:cc:dd:ee:01 completed "
                        "[id=0 id_str=]");
    REQUIRE(helix_test::wait_until(
        [&] { return has_command(commands_since(*fx.fake, before), "SAVE_CONFIG"); }, 5000));
    bool hotspot_stored = false;
    for (const auto& net : helix::wifi::store::load())
        hotspot_stored = hotspot_stored || (net.ssid == "Hotspot" && net.psk == "hotspot-key");
    CHECK(hotspot_stored);
    backend.stop();
}

TEST_CASE("wpa a superseded typed join drops its unproven entry", "[network][wpa][wifi_saved]") {
    SavedNetworkFixture fx;
    fx.fake->set_reply("ADD_NETWORK", "2\n");
    WifiBackendWpaSupplicant backend(kWatchdogMs, /*join_watchdog_ms=*/60000);
    REQUIRE(backend.start().success());
    REQUIRE(backend.connect_network("Home", "typo-key", false).success());
    const size_t before = fx.fake->commands().size();

    SECTION("by a retype") {
        fx.fake->set_reply("ADD_NETWORK", "3\n");
        REQUIRE(backend.connect_network("Home", "right-key", false).success());
        const auto cmds = commands_since(*fx.fake, before);
        CHECK(command_position(cmds, "SELECT_NETWORK 3") <
              command_position(cmds, "REMOVE_NETWORK 2"));
        CHECK(has_command(cmds, "REMOVE_NETWORK 2"));
    }

    SECTION("by a tap on a saved network") {
        REQUIRE(backend.connect_saved_network("Hotspot").success());
        const auto cmds = commands_since(*fx.fake, before);
        CHECK(command_position(cmds, "SELECT_NETWORK 1") <
              command_position(cmds, "REMOVE_NETWORK 2"));
        CHECK(has_command(cmds, "REMOVE_NETWORK 2"));
    }
    backend.stop();
}

TEST_CASE("wpa a typed join keeps the saved network's security settings",
          "[network][wpa][wifi_saved]") {
    SavedNetworkFixture fx;
    fx.fake->set_reply("ADD_NETWORK", "2\n");
    fx.fake->set_reply("GET_NETWORK 0 key_mgmt", "SAE");
    fx.fake->set_reply("GET_NETWORK 0 ieee80211w", "2");
    fx.fake->set_reply("GET_NETWORK 0 id_str", "\"home\"");
    WifiBackendWpaSupplicant backend(kWatchdogMs, /*join_watchdog_ms=*/60000);
    REQUIRE(backend.start().success());

    const size_t before = fx.fake->commands().size();
    REQUIRE(backend.connect_network("Home", "new-key", false).success());
    {
        const auto cmds = commands_since(*fx.fake, before);
        CHECK(has_command(cmds, "SET_NETWORK 2 key_mgmt SAE"));
        CHECK(has_command(cmds, "SET_NETWORK 2 ieee80211w 2"));
        // A setting the saved entry does not have is not invented.
        for (const auto& c : cmds)
            CHECK(c.rfind("SET_NETWORK 2 bssid", 0) != 0);
        // Unproven until it connects.
        CHECK(has_command(cmds, "SET_NETWORK 2 id_str \"helix-pending\""));
    }

    fx.fake->push_event("<3>CTRL-EVENT-CONNECTED - Connection to aa:bb:cc:dd:ee:01 completed "
                        "[id=2 id_str=helix-pending]");
    REQUIRE(helix_test::wait_until(
        [&] { return has_command(commands_since(*fx.fake, before), "SAVE_CONFIG"); }, 5000));
    // Proven: the entry takes the replaced one's id_str back.
    CHECK(has_command(commands_since(*fx.fake, before), "SET_NETWORK 2 id_str \"home\""));
    backend.stop();
}

TEST_CASE("wpa stopping mid-join leaves the saved networks enabled", "[network][wpa][wifi_saved]") {
    SavedNetworkFixture fx;
    fx.fake->set_reply("ADD_NETWORK", "2\n");
    WifiBackendWpaSupplicant backend(kWatchdogMs, /*join_watchdog_ms=*/60000);
    REQUIRE(backend.start().success());
    REQUIRE(backend.connect_network("Home", "new-key", false).success());
    const size_t before = fx.fake->commands().size();
    backend.stop();
    const auto cmds = commands_since(*fx.fake, before);
    CHECK(command_position(cmds, "REMOVE_NETWORK 2") <
          command_position(cmds, "ENABLE_NETWORK all"));
    CHECK(has_command(cmds, "ENABLE_NETWORK all"));
}

TEST_CASE("wpa start removes an entry a join never finished", "[network][wpa][wifi_saved]") {
    SavedNetworkFixture fx;
    // The process died mid-join: the unproven entry is the enabled one.
    fx.fake->set_reply("LIST_NETWORKS", "network id / ssid / bssid / flags\n"
                                        "0\tHome\tany\t[DISABLED]\n"
                                        "1\tHotspot\tany\t[DISABLED]\n"
                                        "2\tHome\tany\t\n");
    fx.fake->set_reply("GET_NETWORK 2 id_str", "\"helix-pending\"");
    WifiBackendWpaSupplicant backend(kWatchdogMs, kJoinWatchdogMs);
    REQUIRE(backend.start().success());
    const auto cmds = fx.fake->commands();
    CHECK(command_position(cmds, "REMOVE_NETWORK 2") <
          command_position(cmds, "ENABLE_NETWORK all"));
    CHECK(command_position(cmds, "ENABLE_NETWORK all") < command_position(cmds, "SAVE_CONFIG"));
    CHECK_FALSE(has_command(cmds, "REMOVE_NETWORK 0"));
    backend.stop();
}

TEST_CASE("wpa a retried first-time join keeps the network it proves",
          "[network][wpa][wifi_saved]") {
    SavedNetworkFixture fx;
    // No saved entry for "Cafe": the first typed join adds id 2.
    fx.fake->set_reply("ADD_NETWORK", "2\n");
    WifiBackendWpaSupplicant backend(kWatchdogMs, /*join_watchdog_ms=*/60000);
    REQUIRE(backend.start().success());
    REQUIRE(backend.connect_network("Cafe", "typo-key", false).success());

    // The retry sees the first join's entry in the list; that it is the join
    // in flight is enough to pass it over, marker or not.
    fx.fake->set_reply("LIST_NETWORKS", std::string(kTwoSavedNetworks) + "2\tCafe\tany\t\n");
    fx.fake->set_reply("ADD_NETWORK", "3\n");
    const size_t before = fx.fake->commands().size();
    REQUIRE(backend.connect_network("Cafe", "right-key", false).success());
    {
        const auto cmds = commands_since(*fx.fake, before);
        // Not treated as a saved entry: nothing copied from it.
        for (const auto& c : cmds)
            CHECK(c.rfind("GET_NETWORK 2 key_mgmt", 0) != 0);
    }

    const size_t joined = fx.fake->commands().size();
    fx.fake->push_event("<3>CTRL-EVENT-CONNECTED - Connection to aa:bb:cc:dd:ee:03 completed "
                        "[id=3 id_str=helix-pending]");
    REQUIRE(helix_test::wait_until(
        [&] { return has_command(commands_since(*fx.fake, joined), "SAVE_CONFIG"); }, 5000));
    const auto cmds = commands_since(*fx.fake, joined);
    // The proven entry loses the marker, so the next start keeps it.
    CHECK(has_command(cmds, "SET_NETWORK 3 id_str \"\""));
    CHECK_FALSE(has_command(cmds, "SET_NETWORK 3 id_str \"helix-pending\""));
    CHECK_FALSE(has_command(cmds, "REMOVE_NETWORK 3"));
    backend.stop();
}

TEST_CASE("wpa an entry still marked unproven is never a saved network",
          "[network][wpa][wifi_saved]") {
    SavedNetworkFixture fx;
    fx.fake->set_reply("LIST_NETWORKS", std::string(kTwoSavedNetworks) + "2\tCafe\tany\t\n");
    fx.fake->set_reply("GET_NETWORK 2 id_str", "\"helix-pending\"");
    WifiBackendWpaSupplicant backend(kWatchdogMs, /*join_watchdog_ms=*/60000);
    REQUIRE(backend.start().success());
    CHECK(backend.connect_saved_network("Cafe").result == WiFiResult::NOT_SAVED);
    backend.stop();
}

TEST_CASE("wpa a typed key never inherits an open network's key type",
          "[network][wpa][wifi_saved]") {
    SavedNetworkFixture fx;
    fx.fake->set_reply("ADD_NETWORK", "2\n");
    fx.fake->set_reply("GET_NETWORK 0 key_mgmt", "NONE");
    WifiBackendWpaSupplicant backend(kWatchdogMs, /*join_watchdog_ms=*/60000);
    REQUIRE(backend.start().success());
    const size_t before = fx.fake->commands().size();
    REQUIRE(backend.connect_network("Home", "new-key", false).success());
    const auto cmds = commands_since(*fx.fake, before);
    CHECK(has_command(cmds, "SET_NETWORK 2 psk \"new-key\""));
    CHECK_FALSE(has_command(cmds, "SET_NETWORK 2 key_mgmt NONE"));
    backend.stop();
}

TEST_CASE("wpa proven credentials survive a join that ends without a save",
          "[network][wpa][wifi_saved]") {
    SavedNetworkFixture fx;
    fx.fake->set_reply("ADD_NETWORK", "2\n");
    WifiBackendWpaSupplicant backend(kWatchdogMs, /*join_watchdog_ms=*/60000);
    ScanEventCounter scans;
    scans.register_with(backend);
    REQUIRE(backend.start().success());
    REQUIRE(backend.connect_network("Hotspot", "hotspot-key", false).success());

    // The Hotspot join is proven while a newer one is in flight, so its
    // credentials are carried to that one.
    std::atomic<bool> second_join{false};
    backend.set_before_enable_others_for_test([&] {
        if (!second_join.exchange(true)) {
            backend.connect_saved_network("Home");
        }
    });
    fx.fake->push_event("<3>CTRL-EVENT-CONNECTED - Connection to aa:bb:cc:dd:ee:02 completed "
                        "[id=2 id_str=helix-pending]");
    fx.fake->push_event("<3>CTRL-EVENT-SCAN-RESULTS \n");
    REQUIRE(scans.wait_for(1));
    backend.set_before_enable_others_for_test(nullptr);
    REQUIRE(second_join);

    auto hotspot_stored = [] {
        for (const auto& net : helix::wifi::store::load())
            if (net.ssid == "Hotspot" && net.psk == "hotspot-key")
                return true;
        return false;
    };
    REQUIRE_FALSE(hotspot_stored());
    const size_t before = fx.fake->commands().size();

    SECTION("turning the radio off") {
        REQUIRE(backend.set_radio_enabled(false).success());
        const auto cmds = commands_since(*fx.fake, before);
        CHECK(command_position(cmds, "ENABLE_NETWORK all") < command_position(cmds, "SAVE_CONFIG"));
        CHECK(command_position(cmds, "SAVE_CONFIG") <
              command_position(cmds, "DISABLE_NETWORK all"));
        CHECK(hotspot_stored());
        backend.stop();
    }

    SECTION("stopping") {
        backend.stop();
        CHECK(has_command(commands_since(*fx.fake, before), "SAVE_CONFIG"));
        CHECK(hotspot_stored());
    }
}

// wpa_supplicant restarting under a running HelixScreen (#2380). The fake's
// kill() is a kill -9 (socket file left behind), stop() a clean exit.
namespace {

/// Long enough that no monitor check runs during a case: only the command path
/// or CTRL-EVENT-TERMINATING can notice the restart.
constexpr int kNoMonitorCheckMs = 60000;
/// Short enough that a case sees several monitor checks within its budget.
constexpr int kFastMonitorCheckMs = 10;

/// A new daemon at the same socket path. @p before_start configures it first.
void restart_fake(WpaFakeFixture& fx,
                  const std::function<void(helix_test::WpaFakeSupplicant&)>& before_start = {}) {
    fx.fake.reset();
    fx.fake.emplace(fx.dir);
    if (before_start)
        before_start(*fx.fake);
    REQUIRE(fx.fake->start());
}

int count_command(helix_test::WpaFakeSupplicant& fake, const std::string& cmd) {
    const std::vector<std::string> cmds = fake.commands();
    return static_cast<int>(std::count(cmds.begin(), cmds.end(), cmd));
}

/// The last data of each named event a backend dispatched.
struct EventLog {
    std::mutex m;
    std::map<std::string, std::string> last;

    void watch(WifiBackend& backend, const std::string& name) {
        backend.register_event_callback(name, [this, name](const std::string& data) {
            std::lock_guard<std::mutex> lock(m);
            last[name] = data;
        });
    }
    std::optional<std::string> get(const std::string& name) {
        std::lock_guard<std::mutex> lock(m);
        const auto it = last.find(name);
        return it == last.end() ? std::nullopt : std::optional<std::string>(it->second);
    }
};

} // namespace

TEST_CASE("wpa commands reach a restarted wpa_supplicant", "[network][wpa][2380]") {
    WpaFakeFixture fx;
    WifiBackendWpaSupplicant backend(kWatchdogMs, WifiBackendWpaSupplicant::kJoinWatchdogMs,
                                     WifiBackendWpaSupplicant::kAuthFailResolveMs,
                                     kNoMonitorCheckMs);
    REQUIRE(backend.start().success());
    REQUIRE(backend.send_command("PING") == "PONG");

    SECTION("killed") {
        fx.fake->kill();
    }
    SECTION("clean exit") {
        fx.fake->stop();
    }
    // Down for a while: commands fail, and keep failing, without blocking.
    CHECK(backend.send_command("PING").empty());
    CHECK(backend.send_command("PING").empty());

    restart_fake(fx);
    CHECK(backend.send_command("PING") == "PONG");
    backend.stop();
}

TEST_CASE("wpa events arrive again after wpa_supplicant restarts", "[network][wpa][2380]") {
    WpaFakeFixture fx;
    WifiBackendWpaSupplicant backend(kWatchdogMs, WifiBackendWpaSupplicant::kJoinWatchdogMs,
                                     WifiBackendWpaSupplicant::kAuthFailResolveMs,
                                     kFastMonitorCheckMs);
    ScanEventCounter scans;
    scans.register_with(backend);
    REQUIRE(backend.start().success());

    SECTION("killed") {
        fx.fake->kill();
    }
    SECTION("clean exit") {
        fx.fake->push_event("<3>CTRL-EVENT-TERMINATING");
        fx.fake->stop();
    }
    restart_fake(fx);

    // No command from here: the monitor finds the new daemon on its own. Its
    // STATUS comes after the ATTACH completes, so an event pushed then is read.
    REQUIRE(helix_test::wait_until([&] { return count_command(*fx.fake, "STATUS") > 0; }, 2000));
    REQUIRE(count_command(*fx.fake, "ATTACH") == 1);
    REQUIRE(scans.get() == 0);
    fx.fake->push_event("<3>CTRL-EVENT-SCAN-RESULTS ");
    CHECK(scans.wait_for(1, 2000));
    backend.stop();
}

TEST_CASE("wpa reports the link as it stands once wpa_supplicant is back", "[network][wpa][2380]") {
    WpaFakeFixture fx;
    WifiBackendWpaSupplicant backend(kWatchdogMs, WifiBackendWpaSupplicant::kJoinWatchdogMs,
                                     WifiBackendWpaSupplicant::kAuthFailResolveMs,
                                     kFastMonitorCheckMs);
    EventLog events;
    events.watch(backend, "CONNECTED");
    events.watch(backend, "DISCONNECTED");
    REQUIRE(backend.start().success());
    fx.fake->kill();

    SECTION("joined") {
        restart_fake(fx, [](auto& fake) {
            fake.set_reply("STATUS", "ssid=Home\nid=0\nwpa_state=COMPLETED\n");
        });
        REQUIRE(helix_test::wait_until([&] { return events.get("CONNECTED").has_value(); }, 2000));
        CHECK(helix::wifi::wifi_connected_event_ssid(*events.get("CONNECTED")) ==
              std::optional<std::string>("Home"));
        CHECK_FALSE(events.get("DISCONNECTED"));
    }
    SECTION("not joined") {
        restart_fake(fx, [](auto& fake) { fake.set_reply("STATUS", "wpa_state=DISCONNECTED\n"); });
        REQUIRE(
            helix_test::wait_until([&] { return events.get("DISCONNECTED").has_value(); }, 2000));
        CHECK_FALSE(events.get("CONNECTED"));
    }
    backend.stop();
}

TEST_CASE("wpa a join in flight fails as soon as wpa_supplicant exits", "[network][wpa][2380]") {
    SavedNetworkFixture fx;
    fx.fake->set_reply("ADD_NETWORK", "2\n");
    WifiBackendWpaSupplicant backend(kWatchdogMs, /*join_watchdog_ms=*/60000,
                                     WifiBackendWpaSupplicant::kAuthFailResolveMs,
                                     kNoMonitorCheckMs);
    EventLog events;
    events.watch(backend, "CONNECT_FAILED");
    REQUIRE(backend.start().success());
    REQUIRE(backend.connect_network("Home", "new-key", false).success());
    const size_t before = fx.fake->commands().size();

    fx.fake->push_event("<3>CTRL-EVENT-TERMINATING");
    REQUIRE(helix_test::wait_until([&] { return events.get("CONNECT_FAILED").has_value(); }, 2000));
    CHECK(helix::wifi::wifi_connect_failed_event_parse(*events.get("CONNECT_FAILED")).first ==
          WiFiResult::CONNECTION_FAILED);
    // Network 2 belongs to the daemon that is exiting; a new one may give the
    // id to another network.
    CHECK_FALSE(has_command(commands_since(*fx.fake, before), "REMOVE_NETWORK 2"));
    backend.stop();
}

TEST_CASE("wpa stopping while reattaching to a restarted wpa_supplicant", "[network][wpa][2380]") {
    WpaFakeFixture fx;
    auto backend = std::make_unique<WifiBackendWpaSupplicant>(
        kWatchdogMs, WifiBackendWpaSupplicant::kJoinWatchdogMs,
        WifiBackendWpaSupplicant::kAuthFailResolveMs, kFastMonitorCheckMs);
    REQUIRE(backend->start().success());
    fx.fake->kill();
    // The reattach blocks the loop on this ATTACH while the backend goes away.
    restart_fake(fx, [](auto& fake) { fake.hold_next_reply("ATTACH"); });
    REQUIRE(helix_test::wait_until([&] { return count_command(*fx.fake, "ATTACH") == 1; }, 2000));

    SECTION("stop()") {
        std::thread stopper([&] { backend->stop(); });
        // stop() has begun once the backend reads as stopped; only then does
        // the daemon answer the ATTACH.
        REQUIRE(helix_test::wait_until([&] { return !backend->is_running(); }, 2000, 1));
        fx.fake->release_held();
        stopper.join();
        // Nothing more is asked of the daemon on a backend that has stopped.
        CHECK(count_command(*fx.fake, "STATUS") == 0);
        CHECK(count_command(*fx.fake, "LIST_NETWORKS") == 0);
    }
    SECTION("destruction") {
        // The destructor waits for the loop, which waits for the ATTACH.
        std::thread releaser([&] {
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
            fx.fake->release_held();
        });
        backend.reset();
        releaser.join();
    }
    // The monitor the reattach opened is detached.
    CHECK(count_command(*fx.fake, "DETACH") == 1);
}

namespace {

/// A restarted daemon that already holds network 2, marked unproven: the entry
/// a join builds, as LIST_NETWORKS and GET_NETWORK report it.
void holds_unproven_entry_2(helix_test::WpaFakeSupplicant& fake) {
    fake.set_reply("LIST_NETWORKS",
                   "network id / ssid / bssid / flags\n2\tHotspot\tany\t[DISABLED]\n");
    fake.set_reply("GET_NETWORK 2 id_str", "\"helix-pending\"");
    fake.set_reply("ADD_NETWORK", "2\n");
}

} // namespace

TEST_CASE("wpa a reattach leaves the entry of a live join alone", "[network][wpa][2380]") {
    SavedNetworkFixture fx;
    WifiBackendWpaSupplicant backend(kWatchdogMs, /*join_watchdog_ms=*/60000,
                                     WifiBackendWpaSupplicant::kAuthFailResolveMs,
                                     kNoMonitorCheckMs);
    REQUIRE(backend.start().success());
    fx.fake->kill();

    SECTION("a join being built") {
        restart_fake(fx, holds_unproven_entry_2);
        // The join's first command is refused, which starts the reattach; the
        // join waits before its SELECT until the reattach has resynchronized.
        backend.set_before_select_for_test([&] {
            helix_test::wait_until([&] { return count_command(*fx.fake, "STATUS") > 0; }, 2000);
        });
        REQUIRE(backend.connect_network("Hotspot", "hotspot-key", false).success());
        REQUIRE(count_command(*fx.fake, "STATUS") > 0);
    }
    SECTION("a join in flight") {
        restart_fake(fx, [](auto& fake) {
            holds_unproven_entry_2(fake);
            fake.hold_next_reply("ATTACH");
        });
        // The reattach waits on its ATTACH while the join reaches SELECT.
        REQUIRE(backend.connect_network("Hotspot", "hotspot-key", false).success());
        REQUIRE(count_command(*fx.fake, "SELECT_NETWORK 2") == 1);
        fx.fake->release_held();
        REQUIRE(
            helix_test::wait_until([&] { return count_command(*fx.fake, "STATUS") > 0; }, 2000));
    }
    CHECK(count_command(*fx.fake, "REMOVE_NETWORK 2") == 0);
    backend.stop();
}

TEST_CASE("wpa a reattach proves a join only by the joined network's id", "[network][wpa][2380]") {
    SavedNetworkFixture fx;
    WifiBackendWpaSupplicant backend(kWatchdogMs, /*join_watchdog_ms=*/60000,
                                     WifiBackendWpaSupplicant::kAuthFailResolveMs,
                                     kNoMonitorCheckMs);
    EventLog events;
    events.watch(backend, "CONNECTED");
    REQUIRE(backend.start().success());
    fx.fake->kill();

    // The restarted daemon is on saved network 0 or on the join's network 2.
    // The join of "Hotspot" goes through it while the reattach waits on its ATTACH.
    std::string status;
    bool proves = false;
    SECTION("another network, named by id") {
        status = "ssid=Home\nid=0\nwpa_state=COMPLETED\n";
    }
    SECTION("a network with no id") {
        status = "ssid=Hotspot\nwpa_state=COMPLETED\n";
    }
    SECTION("the join's own network") {
        status = "ssid=Hotspot\nid=2\nwpa_state=COMPLETED\n";
        proves = true;
    }
    restart_fake(fx, [&](auto& fake) {
        fake.set_reply("LIST_NETWORKS", kTwoSavedNetworks);
        fake.set_reply("ADD_NETWORK", "2\n");
        fake.set_reply("STATUS", status);
        fake.hold_next_reply("ATTACH");
    });
    REQUIRE(backend.connect_network("Hotspot", "maybe-wrong-key", false).success());
    REQUIRE(count_command(*fx.fake, "SELECT_NETWORK 2") == 1);
    fx.fake->release_held();
    REQUIRE(helix_test::wait_until([&] { return events.get("CONNECTED").has_value(); }, 2000));

    // stop() runs after everything the reattach started. A proven join marks
    // its entry proven; an unproven one is removed at stop.
    backend.stop();
    CHECK((count_command(*fx.fake, "SET_NETWORK 2 id_str \"\"") == 1) == proves);
    // Saved network 1 holds Hotspot's working key until a join proves a new one.
    CHECK((count_command(*fx.fake, "REMOVE_NETWORK 1") == 1) == proves);
}

TEST_CASE("wpa commands that name a network id", "[network][wpa][2380]") {
    using helix::wifi::detail::ctrl_command_names_network;
    CHECK(ctrl_command_names_network("REMOVE_NETWORK 2"));
    CHECK(ctrl_command_names_network("SET_NETWORK 12 psk \"x\""));
    CHECK(ctrl_command_names_network("SELECT_NETWORK 0"));
    CHECK_FALSE(ctrl_command_names_network("ENABLE_NETWORK all"));
    CHECK_FALSE(ctrl_command_names_network("ADD_NETWORK"));
    CHECK_FALSE(ctrl_command_names_network("LIST_NETWORKS"));
    CHECK_FALSE(ctrl_command_names_network("STATUS"));
    CHECK_FALSE(ctrl_command_names_network("SET country 12"));
}

TEST_CASE("wpa a refused command naming a network is not sent to a restarted daemon",
          "[network][wpa][2380]") {
    WpaFakeFixture fx;
    WifiBackendWpaSupplicant backend(kWatchdogMs, WifiBackendWpaSupplicant::kJoinWatchdogMs,
                                     WifiBackendWpaSupplicant::kAuthFailResolveMs,
                                     kNoMonitorCheckMs);
    REQUIRE(backend.start().success());
    fx.fake->kill();
    restart_fake(fx);

    // Network 2 was the old daemon's; in the new one it may be another network.
    CHECK(backend.send_command("REMOVE_NETWORK 2").empty());
    CHECK(count_command(*fx.fake, "REMOVE_NETWORK 2") == 0);
    // The connection was still replaced: the next command reaches the new daemon.
    CHECK(backend.send_command("PING") == "PONG");
    backend.stop();
}

TEST_CASE("wpa a sequence cut by a restart never uses the old daemon's ids",
          "[network][wpa][2380]") {
    SavedNetworkFixture fx;
    fx.fake->set_reply("ADD_NETWORK", "2\n");
    WifiBackendWpaSupplicant backend(kWatchdogMs, /*join_watchdog_ms=*/60000,
                                     WifiBackendWpaSupplicant::kAuthFailResolveMs,
                                     kNoMonitorCheckMs);
    REQUIRE(backend.start().success());
    // The daemon that replaces fx.fake mid-sequence, at the same path.
    std::optional<helix_test::WpaFakeSupplicant> next;
    next.emplace(fx.dir);
    auto start_next = [&] { next->start(); };

    SECTION("a join being built") {
        // Network 2 is the old daemon's; the join's later commands meet the new one.
        fx.fake->hand_over_after("ADD_NETWORK", start_next);
        CHECK_FALSE(backend.connect_network("Hotspot", "hotspot-key", false).success());
        CHECK(count_command(*next, "REMOVE_NETWORK 2") == 0);
    }
    SECTION("a join being finished") {
        REQUIRE(backend.connect_network("Hotspot", "hotspot-key", false).success());
        fx.fake->hand_over_after("LIST_NETWORKS", start_next);
        fx.fake->push_event("<3>CTRL-EVENT-CONNECTED - Connection to aa:bb:cc:dd:ee:02 completed "
                            "[id=2 id_str=]");
        // The finish ends by keeping the proven key in HelixScreen's store.
        auto stored = [] {
            for (const auto& net : helix::wifi::store::load())
                if (net.ssid == "Hotspot" && net.psk == "hotspot-key")
                    return true;
            return false;
        };
        REQUIRE(helix_test::wait_until(stored, 2000));
        // The finish runs on the loop ahead of the reattach the refusal queued,
        // so the new daemon's commands before ATTACH are all the finish's.
        auto cmds = next->commands();
        cmds.erase(std::find(cmds.begin(), cmds.end(), "ATTACH"), cmds.end());
        REQUIRE(has_command(cmds, "ENABLE_NETWORK all"));
        CHECK_FALSE(has_command(cmds, "REMOVE_NETWORK 1"));
        CHECK_FALSE(has_command(cmds, "SET_NETWORK 2 id_str \"\""));
        CHECK_FALSE(has_command(cmds, "SAVE_CONFIG"));
    }
    const std::vector<std::string> next_cmds = next->commands();
    CHECK(std::none_of(next_cmds.begin(), next_cmds.end(),
                       [](const std::string& c) { return c.rfind("SET_NETWORK 2 ", 0) == 0; }));
    backend.stop();
}

TEST_CASE("wpa a proven key left to a join in flight survives the daemon exiting",
          "[network][wpa][2380]") {
    SavedNetworkFixture fx;
    fx.fake->set_reply("ADD_NETWORK", "2\n");
    WifiBackendWpaSupplicant backend(kWatchdogMs, /*join_watchdog_ms=*/60000,
                                     WifiBackendWpaSupplicant::kAuthFailResolveMs,
                                     kNoMonitorCheckMs);
    ScanEventCounter scans;
    scans.register_with(backend);
    EventLog events;
    events.watch(backend, "CONNECT_FAILED");
    REQUIRE(backend.start().success());
    REQUIRE(backend.connect_network("Hotspot", "hotspot-key", false).success());

    // Hotspot's key proves itself while a join of Home is in flight: its save
    // is left to that join.
    std::atomic<bool> second_join{false};
    std::atomic<bool> second_join_ok{false};
    backend.set_before_enable_others_for_test([&] {
        if (!second_join.exchange(true)) {
            second_join_ok = backend.connect_saved_network("Home").success();
        }
    });
    fx.fake->push_event("<3>CTRL-EVENT-CONNECTED - Connection to aa:bb:cc:dd:ee:02 completed "
                        "[id=2 id_str=]");
    fx.fake->push_event("<3>CTRL-EVENT-SCAN-RESULTS \n");
    REQUIRE(scans.wait_for(1));
    REQUIRE(second_join_ok);
    auto hotspot_stored = [] {
        for (const auto& net : helix::wifi::store::load())
            if (net.ssid == "Hotspot" && net.psk == "hotspot-key")
                return true;
        return false;
    };
    REQUIRE_FALSE(hotspot_stored());

    fx.fake->push_event("<3>CTRL-EVENT-TERMINATING");
    REQUIRE(helix_test::wait_until([&] { return events.get("CONNECT_FAILED").has_value(); }, 2000));
    CHECK(hotspot_stored());
    backend.set_before_enable_others_for_test(nullptr);
    backend.stop();
}

TEST_CASE("wpa a request left unanswered by a daemon that restarted retires its ids",
          "[network][wpa][2380]") {
    SavedNetworkFixture fx;
    fx.fake->set_reply("ADD_NETWORK", "2\n");
    WifiBackendWpaSupplicant backend(kWatchdogMs, /*join_watchdog_ms=*/60000,
                                     WifiBackendWpaSupplicant::kAuthFailResolveMs,
                                     kNoMonitorCheckMs);
    backend.set_ctrl_reply_timeout_for_test(100);
    REQUIRE(backend.start().success());
    // Hotspot is saved as network 1; the join adds network 2 and proves it, and
    // its finish removes 1 and saves.
    REQUIRE(backend.connect_network("Hotspot", "hotspot-key", false).success());
    const int lists_before = count_command(*fx.fake, "LIST_NETWORKS");
    auto hotspot_stored = [] {
        for (const auto& net : helix::wifi::store::load())
            if (net.ssid == "Hotspot" && net.psk == "hotspot-key")
                return true;
        return false;
    };

    SECTION("the daemon is replaced while the finish waits for its reply") {
        fx.fake->hold_next_reply("LIST_NETWORKS");
        fx.fake->push_event("<3>CTRL-EVENT-CONNECTED - Connection to aa:bb:cc:dd:ee:02 completed "
                            "[id=2 id_str=]");
        REQUIRE(helix_test::wait_until(
            [&] { return count_command(*fx.fake, "LIST_NETWORKS") > lists_before; }, 2000, 1));
        // Exits with the request queued and unanswered; a new daemon binds the path.
        fx.fake->kill();
        restart_fake(fx);
        // The finish ends by keeping the proven key in HelixScreen's store.
        REQUIRE(helix_test::wait_until(hotspot_stored, 2000));
        // Network 1 here may be any network, and a save would write the result.
        CHECK(count_command(*fx.fake, "REMOVE_NETWORK 1") == 0);
        CHECK(count_command(*fx.fake, "SAVE_CONFIG") == 0);
    }
    SECTION("the same daemon answers too late") {
        fx.fake->delay_next_reply("LIST_NETWORKS", 300);
        fx.fake->push_event("<3>CTRL-EVENT-CONNECTED - Connection to aa:bb:cc:dd:ee:02 completed "
                            "[id=2 id_str=]");
        // A slow daemon is still the one that gave out the ids: the finish goes on.
        REQUIRE(helix_test::wait_until([&] { return count_command(*fx.fake, "SAVE_CONFIG") > 0; },
                                       2000));
        CHECK(count_command(*fx.fake, "REMOVE_NETWORK 1") == 1);
    }
    backend.stop();
}

#endif // !__APPLE__
