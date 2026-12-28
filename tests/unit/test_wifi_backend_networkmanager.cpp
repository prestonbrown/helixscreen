// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../../include/wifi_backend.h"
#include "../../include/wifi_backend_networkmanager.h"
#include "netd_test_server.h" // helix_test::wait_until

#include <spdlog/spdlog.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sys/stat.h>
#include <thread>

#include "../catch_amalgamated.hpp"

#ifndef __APPLE__

// NetworkManager backend. Most cases feed it canned nmcli output; the connect
// cases exec the fake nmcli that FakeNmcliDir puts on PATH.

class TestableNMBackend : public WifiBackendNetworkManager {
  public:
    using WifiBackendNetworkManager::connect_argv;
    using WifiBackendNetworkManager::join_settle_time_;
    using WifiBackendNetworkManager::JoinCheck;
    using WifiBackendNetworkManager::JoinWatch;

    /// A connect thread not yet waited for.
    bool join_pending() const {
        return connect_thread_.joinable();
    }

    TestableNMBackend() {
        join_confirm_span_ = std::chrono::milliseconds(10);
    }
    using WifiBackendNetworkManager::parse_scan_output;
    using WifiBackendNetworkManager::poll_status_now;
    using WifiBackendNetworkManager::profile_holds_own_settings;
    using WifiBackendNetworkManager::read_scan;
    using WifiBackendNetworkManager::saved_join_failure;
    using WifiBackendNetworkManager::split_nmcli_fields;
    using WifiBackendNetworkManager::validate_input;

    std::string feed_status(const ConnectionStatus& st) {
        return apply_polled_status(st);
    }

    /// The state start() would leave, without a NetworkManager.
    void force_running(const char* iface) {
        running_ = true;
        wifi_interface_ = iface;
    }

    /// The status thread on @p events instead of the kernel socket; stop() joins it.
    void run_status_thread(std::unique_ptr<helix::net::LinkEvents> events) {
        link_events_ = std::move(events);
        status_running_ = true;
        status_thread_ = std::thread(&WifiBackendNetworkManager::status_thread_func, this);
    }
};

TEST_CASE("NM backend: split_nmcli_fields", "[network][nm][parsing]") {
    struct Row {
        const char* line;
        std::vector<std::string> fields;
    };
    const Row rows[] = {
        {"SSID:75:WPA2", {"SSID", "75", "WPA2"}},
        {R"(My\:Network:80:WPA2)", {"My:Network", "80", "WPA2"}},
        {R"(a\:b\:c:100:--)", {"a:b:c", "100", "--"}},
        {":50:", {"", "50", ""}},
        {"onlyfield", {"onlyfield"}},
        {"", {""}},
        {"a:b:", {"a", "b", ""}},
        // A doubled backslash is one; any other backslash stays.
        {R"(back\\slash:50:WPA2)", {R"(back\slash)", "50", "WPA2"}},
    };
    TestableNMBackend backend;
    for (const Row& row : rows) {
        INFO(row.line);
        CHECK(backend.split_nmcli_fields(row.line) == row.fields);
    }
}

namespace {

/// A throwaway dir holding a fake `nmcli` that records the argv it is exec'd
/// with. Prepended to PATH, it stands in for NetworkManager: the only way to
/// observe what the backend's fork/exec actually sends.
struct FakeNmcliDir {
    std::string dir;
    std::string argv_file;
    std::string count_file;

    FakeNmcliDir() {
        char tmpl[] = "/tmp/helix-fake-nmcli-XXXXXX";
        dir = ::mkdtemp(tmpl);
        argv_file = dir + "/argv.txt";
        count_file = dir + "/count";

        std::string script = R"SH(#!/bin/sh
# Unless a test sets the device, it is up on the network last joined.
if [ -z "$NMCLI_FAIL_ALL" ] && [ "$4" = "device" ]; then
  if [ "$3" = "IN-USE,SSID,SIGNAL" ] && [ -n "$NMCLI_LISTS" ]; then
    echo "$*" >> "$NMCLI_LISTS"
    [ -e "$NMCLI_LISTS.busy" ] && rm "$NMCLI_LISTS.busy" && exit 8
  fi
  [ -n "$NMCLI_OLD" ] && case "$*" in *--rescan*) exit 2 ;; esac
  if [ -n "$NMCLI_DEVICE_DIR" ]; then
    cat "$NMCLI_DEVICE_DIR/$3" 2>/dev/null
  elif [ "$3" = "GENERAL" ]; then
    echo "GENERAL.STATE:100 (connected)"
  elif [ "$3" = "IN-USE,SSID,SIGNAL" ]; then
    echo "*:$(sed -n 4p "$NMCLI_ARGV" 2>/dev/null):70"
  fi
  exit 0
fi
[ "$2" = "disconnect" ] && exit 0
[ "$4" = "-g" ] && { cat "$NMCLI_CONN_DIR/psk"; exit 0; }
if [ "$4" = "connection" ]; then
  if [ "$6" = "--active" ]; then
    [ -n "$NMCLI_CONN_DIR" ] && cat "$NMCLI_CONN_DIR/active" 2>/dev/null
    exit 0
  fi
  [ -n "$NMCLI_CONN_DIR" ] && cat "$NMCLI_CONN_DIR/${7:-list}" 2>/dev/null
  exit 0
fi
n=$(($(cat "$NMCLI_COUNT" 2>/dev/null || echo 0) + 1))
echo "$n" > "$NMCLI_COUNT"
[ -n "$NMCLI_LOG" ] && echo "$*" >> "$NMCLI_LOG"
if [ -n "$NMCLI_CONNECT_ADDS" ] && [ -n "$NMCLI_CONN_DIR" ] && [ "$3" = "connect" ]; then
  echo "802-11-wireless:$NMCLI_CONNECT_ADDS" >> "$NMCLI_CONN_DIR/list"
  echo "802-11-wireless.ssid:$4" > "$NMCLI_CONN_DIR/$NMCLI_CONNECT_ADDS"
fi
if [ "$n" -eq 1 ] && [ -n "$NMCLI_FAIL_FIRST_MSG" ]; then
  echo "$NMCLI_FAIL_FIRST_MSG" >&2
  exit 4
fi
[ -n "$NMCLI_FAIL_UP" ] && [ "$2" = "up" ] && exit 4
if [ -n "$NMCLI_FAIL_ALL" ]; then
  echo "$NMCLI_FAIL_ALL" >&2
  exit 1
fi
if [ "$n" -eq 1 ] && [ "$NMCLI_FAIL_FIRST" = "1" ]; then
  echo "Error: 802-11-wireless-security.key-mgmt: property is missing." >&2
  exit 1
fi
while [ -n "$NMCLI_HOLD" ] && [ -e "$NMCLI_HOLD" ] && [ "$2" != "modify" ]; do sleep 0.05; done
printf '%s\n' "$@" > "$NMCLI_ARGV"
exit 0
)SH";
        std::ofstream(dir + "/nmcli") << script;
        ::chmod((dir + "/nmcli").c_str(), 0755);

        ::setenv("NMCLI_ARGV", argv_file.c_str(), 1);
        ::setenv("NMCLI_COUNT", count_file.c_str(), 1);
    }
    ~FakeNmcliDir() {
        for (const char* var :
             {"NMCLI_ARGV", "NMCLI_COUNT", "NMCLI_FAIL_FIRST", "NMCLI_FAIL_ALL", "NMCLI_HOLD",
              "NMCLI_DEVICE_DIR", "NMCLI_CONN_DIR", "NMCLI_FAIL_FIRST_MSG", "NMCLI_LOG",
              "NMCLI_CONNECT_ADDS", "NMCLI_OLD", "NMCLI_LISTS", "NMCLI_FAIL_UP"}) {
            ::unsetenv(var);
        }
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
    }

    /// First nmcli invocation fails with the stale-profile key-mgmt error, so
    /// the backend's self-heal delete + retry path runs.
    void fail_first() {
        ::setenv("NMCLI_FAIL_FIRST", "1", 1);
    }

    /// First counted invocation fails with `stderr_line`; later ones succeed.
    void fail_first_with(const char* stderr_line) {
        ::setenv("NMCLI_FAIL_FIRST_MSG", stderr_line, 1);
    }

    /// Every counted invocation's arguments, one invocation per line.
    std::vector<std::string> log_lines(const char* file = "log") {
        std::ifstream f(dir + "/" + file);
        std::vector<std::string> lines;
        for (std::string line; std::getline(f, line);) {
            lines.push_back(line);
        }
        return lines;
    }
    void start_log() {
        ::setenv("NMCLI_LOG", (dir + "/log").c_str(), 1);
    }

    /// Successful invocations wait until release(), standing in for a join in progress.
    void hold() {
        std::ofstream(dir + "/hold");
        ::setenv("NMCLI_HOLD", (dir + "/hold").c_str(), 1);
    }
    void release() {
        std::filesystem::remove(dir + "/hold");
    }

    /// Every invocation fails with `stderr_line` on stderr and nothing on stdout.
    void fail_all(const char* stderr_line) {
        ::setenv("NMCLI_FAIL_ALL", stderr_line, 1);
    }

    /// The interface is up on `ssid`, whatever was joined.
    void set_network(const std::string& ssid) {
        set_device("100 (connected)", "10.0.0.9");
        write_atomically("IN-USE,SSID,SIGNAL", "*:" + ssid + ":70\n");
    }

    /// `nmcli -t -f GENERAL|IP4.ADDRESS device show <iface>` answer with this
    /// device state and address (empty: none), as NetworkManager would.
    void set_device(const char* general_state, const char* ip4) {
        ::setenv("NMCLI_DEVICE_DIR", dir.c_str(), 1);
        write_atomically("GENERAL", std::string("GENERAL.STATE:") + general_state + "\n");
        write_atomically("IP4.ADDRESS",
                         *ip4 ? std::string("IP4.ADDRESS[1]:") + ip4 + "/24\n" : std::string());
    }
    void write_atomically(const std::string& name, const std::string& body) {
        std::ofstream(dir + "/" + name + ".tmp") << body;
        std::filesystem::rename(dir + "/" + name + ".tmp", dir + "/" + name);
    }

    /// Saved profiles NetworkManager lists, as (uuid, ssid). Profile reads
    /// answer from these and are not counted in call_count().
    void set_profiles(const std::vector<std::pair<std::string, std::string>>& profiles) {
        const std::string conn_dir = dir + "/conn";
        std::filesystem::create_directories(conn_dir);
        ::setenv("NMCLI_CONN_DIR", conn_dir.c_str(), 1);
        std::string list = "802-3-ethernet:0b1c2d3e-0000-4000-8000-000000000001\n";
        for (const auto& [uuid, ssid] : profiles) {
            list += "802-11-wireless:" + uuid + "\n";
            std::ofstream(conn_dir + "/" + uuid)
                << "802-11-wireless.ssid:" << ssid << "\nipv4.method:auto\n";
        }
        std::ofstream(conn_dir + "/list") << list;
        std::ofstream(conn_dir + "/psk") << "-old: 'pw'\n";
    }

    /// More `key:value` lines a profile read answers with (set_profiles first).
    void add_profile_detail(const std::string& uuid, const std::string& lines) {
        std::ofstream(dir + "/conn/" + uuid, std::ios::app) << lines;
    }

    /// A profile read that answers with the SSID alone, as a failed read would.
    void make_profile_unreadable(const std::string& uuid, const std::string& ssid) {
        std::ofstream(dir + "/conn/" + uuid) << "802-11-wireless.ssid:" << ssid << "\n";
    }

    /// `connection show --active` lists `uuid` as up on `device`.
    void set_active(const std::string& uuid, const std::string& device) {
        std::ofstream(dir + "/conn/active", std::ios::app) << uuid << ":" << device << "\n";
    }

    /// Every connect saves a profile with this uuid, failed or not, as nmcli
    /// does for a network it has no profile for.
    void connect_adds_profile(const char* uuid) {
        ::setenv("NMCLI_CONNECT_ADDS", uuid, 1);
    }

    /// How many times the fake nmcli was exec'd.
    int call_count() {
        std::ifstream f(count_file);
        int n = 0;
        f >> n;
        return n;
    }

    /// The argv of the LAST invocation, one argument per line.
    std::vector<std::string> argv_lines() {
        std::ifstream f(argv_file);
        std::vector<std::string> lines;
        std::string line;
        while (std::getline(f, line)) {
            lines.push_back(line);
        }
        return lines;
    }
};

/// Prepends a dir to PATH for its lifetime; the forked nmcli child inherits it.
struct ScopedPathPrepend {
    std::string old_path;
    bool path_was_set = false;

    explicit ScopedPathPrepend(const std::string& prepend) {
        const char* cur = ::getenv("PATH");
        path_was_set = (cur != nullptr);
        old_path = cur ? cur : "";
        std::string merged = prepend + ":" + old_path;
        ::setenv("PATH", merged.c_str(), 1);
    }
    ~ScopedPathPrepend() {
        if (path_was_set) {
            ::setenv("PATH", old_path.c_str(), 1);
        } else {
            ::unsetenv("PATH");
        }
    }
};

} // namespace

// [slow]: each section forks the fake nmcli shell script several times.
TEST_CASE("NM backend: a typed password that fails on a saved profile retries on a new one",
          "[network][nm][wifi_saved][slow]") {
    FakeNmcliDir fake;
    ScopedPathPrepend path_prepend(fake.dir);
    fake.start_log();
    const char* kHomeUuid = "5f1c2d3e-aaaa-4bbb-8ccc-0123456789ab";
    const char* kCafeUuid = "5f1c2d3e-aaaa-4bbb-8ccc-0123456789ac";
    fake.set_profiles({{kHomeUuid, "Home"}, {kCafeUuid, "Cafe"}});

    std::atomic<bool> connected{false};
    std::atomic<bool> auth_failed{false};
    TestableNMBackend backend;
    backend.force_running("wlan0");
    backend.register_event_callback("CONNECTED", [&](const std::string&) { connected = true; });
    backend.register_event_callback("AUTH_FAILED", [&](const std::string&) { auth_failed = true; });

    const std::string first = "device wifi connect Home password pw12345 ifname wlan0";
    const std::string fresh_prefix =
        "device wifi connect Home password pw12345 name HelixScreen Home ";
    auto join = [&] {
        REQUIRE(backend.connect_network("Home", "pw12345", false).success());
        REQUIRE(
            helix_test::wait_until([&] { return connected.load() || auth_failed.load(); }, 8000));
        return fake.log_lines();
    };
    auto is_fresh_join = [&](const std::string& line) {
        return line.rfind(fresh_prefix, 0) == 0 && line.size() > fresh_prefix.size() + 13 &&
               line.compare(line.size() - 13, 13, " ifname wlan0") == 0;
    };
    const char* kActivationFailed =
        "Error: Connection activation failed: (7) Secrets were required, but not provided.";
    const std::string psk_fields = "802-11-wireless-security.key-mgmt:wpa-psk\n"
                                   "802-11-wireless-security.psk-flags:";

    SECTION("a join that works on the new profile replaces only that SSID's old one") {
        fake.fail_first_with(kActivationFailed);
        const auto log = join();
        CHECK(connected.load());
        REQUIRE(log.size() == 3);
        CHECK(log[0] == first);
        CHECK(is_fresh_join(log[1]));
        CHECK(log[2] == std::string("connection delete uuid ") + kHomeUuid);
    }

    // nmcli finds a hidden network only with `hidden yes`.
    SECTION("a stale profile is deleted and the hidden join sent again") {
        fake.fail_first();
        REQUIRE(backend.connect_network("Home", "pw12345", /*is_hidden=*/true).success());
        REQUIRE(helix_test::wait_until([&] { return connected.load(); }, 8000));
        const std::string hidden =
            "device wifi connect Home password pw12345 hidden yes ifname wlan0";
        CHECK(fake.log_lines() ==
              std::vector<std::string>{hidden, "connection delete uuid " + std::string(kHomeUuid),
                                       hidden});
    }

    SECTION("a saved key is changed in place, and put back when it fails") {
        fake.set_profiles({{kHomeUuid, "Home"}, {kCafeUuid, "Home"}});
        for (const char* id : {kHomeUuid, kCafeUuid})
            fake.add_profile_detail(id, "ipv4.method:manual\n" + psk_fields + "0\n");
        fake.set_active(kHomeUuid, "wlan0");
        const std::string uuid = std::string("uuid ") + kHomeUuid,
                          set = uuid + " 802-11-wireless-security.psk ";
        std::vector<std::string> sent{"connection modify --temporary " + set + "pw12345",
                                      "connection up " + uuid + " ifname wlan0",
                                      "connection modify " + set + "pw12345"};
        const int end = GENERATE(0, 1, 2); // joins, refused, canceled while getting an address
        if (end == 1) {
            ::setenv("NMCLI_FAIL_UP", "1", 1);
            sent.back() = "connection modify " + set + "-old: 'pw'";
        }
        if (end < 2) {
            CHECK(join() == sent);
            CHECK(auth_failed.load() == (end == 1));
        } else {
            fake.hold();
            fake.set_device("70 (connecting)", "");
            REQUIRE(backend.connect_network("Home", "pw12345", false).success());
            REQUIRE(helix_test::wait_until([&] { return fake.log_lines().size() == 2; }, 8000));
            backend.disconnect_network();
            CHECK(fake.log_lines() == sent);
        }
    }

    // NetworkManager 1.52 gives this error for a good profile.
    SECTION("a profile that names its key-mgmt survives the key-mgmt error") {
        fake.add_profile_detail(kHomeUuid, psk_fields + "1\n");
        fake.fail_first();
        CHECK(is_fresh_join(join().at(1)));
    }

    SECTION("an unreadable device keeps nmcli's answer and the old profile") {
        fake.fail_first_with(kActivationFailed);
        ::setenv("NMCLI_DEVICE_DIR", "/nonexistent", 1);
        backend.join_settle_time_ = std::chrono::milliseconds(0);
        CHECK(join().size() == 2);
        CHECK(connected.load());
    }

    SECTION("a join on the new profile that does not hold keeps the old one") {
        fake.fail_first_with(kActivationFailed);
        fake.set_network("Cafe");
        backend.join_settle_time_ = std::chrono::milliseconds(0);
        backend.register_event_callback("CONNECT_FAILED",
                                        [&](const std::string&) { auth_failed = true; });
        const auto log = join();
        CHECK_FALSE(connected.load());
        REQUIRE(log.size() == 3);
        CHECK(log[2].rfind("connection delete id HelixScreen Home ", 0) == 0);
    }

    SECTION("a join that fails on the new profile too keeps the old one") {
        fake.fail_all(kActivationFailed);
        const auto log = join();
        CHECK(auth_failed.load());
        REQUIRE(log.size() == 3);
        CHECK(is_fresh_join(log[1]));
        CHECK(log[2].rfind("connection delete id HelixScreen Home ", 0) == 0);
    }

    SECTION("a network out of range is not retried") {
        fake.fail_first_with("Error: No network with SSID 'Home' found.");
        CHECK(join() == std::vector<std::string>{first});
    }

    SECTION("a refused permission is not retried") {
        fake.fail_first_with(
            "Error: Connection activation failed: Not authorized to control networking.");
        CHECK(join() == std::vector<std::string>{first});
    }

    SECTION("a first join to a network fails without a retry") {
        // nmcli saves a profile for the failed join; it is not an old one.
        fake.set_profiles({{kCafeUuid, "Cafe"}});
        fake.connect_adds_profile("5f1c2d3e-aaaa-4bbb-8ccc-0123456789ad");
        fake.fail_first_with(kActivationFailed);
        CHECK(join() == std::vector<std::string>{first});
        CHECK(auth_failed.load());
    }

    SECTION("a profile with a static address is never replaced") {
        fake.add_profile_detail(kHomeUuid, "ipv4.method:manual\n");
        fake.fail_first_with(kActivationFailed);
        CHECK(join() == std::vector<std::string>{first});
    }

    SECTION("a profile that cannot be read is never replaced") {
        fake.make_profile_unreadable(kHomeUuid, "Home");
        fake.fail_first_with(kActivationFailed);
        CHECK(join() == std::vector<std::string>{first});
    }

    SECTION("another radio's profiles for the SSID are left alone") {
        const char* kUpThere = "5f1c2d3e-aaaa-4bbb-8ccc-0123456789ae";
        const char* kBoundThere = "5f1c2d3e-aaaa-4bbb-8ccc-0123456789af";
        fake.set_profiles({{kHomeUuid, "Home"}, {kUpThere, "Home"}, {kBoundThere, "Home"}});
        fake.set_active(kUpThere, "wlan1");
        fake.add_profile_detail(kUpThere, psk_fields + "0\n"); // up elsewhere: not rekeyed
        fake.add_profile_detail(kBoundThere,
                                "connection.interface-name:wlan1\nipv4.method:manual\n");
        fake.fail_first_with(kActivationFailed);
        const auto log = join();
        CHECK(connected.load());
        REQUIRE(log.size() == 3);
        CHECK(log[2] == std::string("connection delete uuid ") + kHomeUuid);
    }
}

TEST_CASE("NM backend: parse_scan_output", "[network][nm][parsing][band][1189]") {
    TestableNMBackend backend;
    struct Net {
        const char* ssid;
        int signal;
        const char* security;
        int band;
        int frequency_mhz; // -1: a merged row, either BSS
        bool wpa3_only;
    };
    struct Row {
        const char* name;
        const char* output; // nmcli -t -f IN-USE,SSID,SIGNAL,SECURITY,FREQ device wifi list
        std::vector<Net> networks;
    };
    const Row rows[] = {
        {"secured, open and the connected one",
         " :HomeNetwork-5G:92:WPA2\n*:Office-Main:78:WPA2\n :CoffeeShop_Free:68:\n"
         " :IoT-Devices:55:WPA\n",
         {{"HomeNetwork-5G", 92, "WPA2", WIFI_BAND_NONE, 0, false},
          {"Office-Main", 78, "WPA2", WIFI_BAND_NONE, 0, false},
          {"CoffeeShop_Free", 68, "Open", WIFI_BAND_NONE, 0, false},
          {"IoT-Devices", 55, "WPA", WIFI_BAND_NONE, 0, false}}},
        {"hidden networks are skipped",
         " ::45:WPA2\n :VisibleNet:80:WPA2\n ::30:WPA\n",
         {{"VisibleNet", 80, "WPA2", WIFI_BAND_NONE, 0, false}}},
        {"escaped colons",
         " :My\\:Network\\:5G:85:WPA2\n",
         {{"My:Network:5G", 85, "WPA2", WIFI_BAND_NONE, 0, false}}},
        {"one row per SSID, strongest signal",
         " :MeshNet:40:WPA2\n :MeshNet:85:WPA2\n :MeshNet:60:WPA2\n :OtherNet:70:WPA2\n",
         {{"MeshNet", 85, "WPA2", WIFI_BAND_NONE, 0, false},
          {"OtherNet", 70, "WPA2", WIFI_BAND_NONE, 0, false}}},
        {"malformed and short lines are skipped",
         "garbage line with no structure\n :GoodNetwork:75:WPA2\n:::\n :OnlyTwo\n"
         " :BadSignal:abc:WPA2\n :AnotherGood:60:WPA\n",
         {{"GoodNetwork", 75, "WPA2", WIFI_BAND_NONE, 0, false},
          {"AnotherGood", 60, "WPA", WIFI_BAND_NONE, 0, false}}},
        {"signal clamped to 0-100",
         " :StrongNet:150:WPA2\n :WeakNet:-5:WPA2\n",
         {{"StrongNet", 100, "WPA2", WIFI_BAND_NONE, 0, false},
          {"WeakNet", 0, "WPA2", WIFI_BAND_NONE, 0, false}}},
        {"security ranking and WPA3-only",
         " :Sae:90:WPA3:2412 MHz\n :Mixed:80:WPA2 WPA3:2437 MHz\n"
         " :Old:70:WPA1 WPA2:2462 MHz\n :OldRouter:40:WEP\n",
         {{"Sae", 90, "WPA3", WIFI_BAND_2_4GHZ, 2412, true},
          {"Mixed", 80, "WPA3", WIFI_BAND_2_4GHZ, 2437, false},
          {"Old", 70, "WPA2", WIFI_BAND_2_4GHZ, 2462, false},
          {"OldRouter", 40, "WEP", WIFI_BAND_NONE, 0, false}}},
        {"a dual-band SSID advertises both bands",
         " :HomeNet:82:WPA2:2437 MHz\n :HomeNet:54:WPA2:5745 MHz\n",
         {{"HomeNet", 82, "WPA2", WIFI_BAND_2_4GHZ | WIFI_BAND_5GHZ, -1, false}}},
        {"an unreadable frequency leaves the band unknown",
         " :WeirdFreq:75:WPA2:not-a-number\n",
         {{"WeirdFreq", 75, "WPA2", WIFI_BAND_NONE, 0, false}}},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        const auto networks = backend.parse_scan_output(row.output);
        REQUIRE(networks.size() == row.networks.size());
        for (const Net& want : row.networks) {
            INFO(want.ssid);
            const auto got =
                std::find_if(networks.begin(), networks.end(),
                             [&](const WiFiNetwork& n) { return n.ssid == want.ssid; });
            REQUIRE(got != networks.end());
            CHECK(got->signal_strength == want.signal);
            CHECK(got->security_type == want.security);
            CHECK(got->is_secured == (std::string(want.security) != "Open"));
            CHECK(static_cast<int>(got->band_mask) == want.band);
            if (want.frequency_mhz >= 0) {
                CHECK(got->frequency_mhz == want.frequency_mhz);
            }
            CHECK(got->wpa3_only == want.wpa3_only);
        }
    }

    // A 5 GHz network in a scan marks the radio dual-band.
    CHECK_FALSE(backend.supports_5ghz());
    backend.read_scan(" :Home:80:WPA2:2412 MHz\n");
    CHECK_FALSE(backend.supports_5ghz());
    backend.read_scan(" :Home:60:WPA2:5180 MHz\n");
    CHECK(backend.supports_5ghz());
}

TEST_CASE("NM backend: validate_input", "[network][nm][security]") {
    TestableNMBackend backend;
    struct Row {
        std::string input;
        bool accepted;
    };
    const Row rows[] = {
        {"MyHomeNetwork", true},
        {"My Home Network", true},
        {"Caf\xc3\xa9Net", true},
        {std::string(255, 'A'), true},
        {std::string(256, 'A'), false},
        {"", false},
        {std::string("Hello\0World", 11), false},
        {"Bad\x01Network", false},
        {"Bad\x7FNetwork", false},
    };
    for (const Row& row : rows) {
        CAPTURE(row.input);
        CHECK(backend.validate_input(row.input, "SSID") == (row.accepted ? row.input : ""));
    }
}

TEST_CASE("NM backend: lifecycle basics", "[network][nm][lifecycle]") {
    WifiBackendNetworkManager backend;
    REQUIRE_FALSE(backend.is_running());

    CHECK(backend.trigger_scan().result == WiFiResult::NOT_INITIALIZED);
    std::vector<WiFiNetwork> networks;
    CHECK(backend.get_scan_results(networks).result == WiFiResult::NOT_INITIALIZED);
    CHECK(backend.connect_network("Test", "pass", /*is_hidden=*/false).result ==
          WiFiResult::NOT_INITIALIZED);
    CHECK(backend.disconnect_network().result == WiFiResult::NOT_INITIALIZED);
    CHECK(backend.set_radio_enabled(false).result == WiFiResult::NOT_INITIALIZED);
    CHECK(backend.is_radio_enabled());

    const auto status = backend.get_status();
    CHECK_FALSE(status.connected);
    REQUIRE_NOTHROW(backend.stop());
}

TEST_CASE("NM backend: status poll fires CONNECTED/DISCONNECTED on transitions",
          "[network][nm][status][events]") {
    TestableNMBackend backend;

    int connect_count = 0;
    int disconnect_count = 0;

    backend.register_event_callback("CONNECTED", [&](const std::string&) { connect_count++; });
    backend.register_event_callback("DISCONNECTED",
                                    [&](const std::string&) { disconnect_count++; });

    // Each poll, and how many CONNECTED and DISCONNECTED events have fired after it.
    const std::tuple<bool, int, int> polls[] = {{false, 0, 0}, {true, 1, 0},  {true, 1, 0},
                                                {false, 1, 1}, {false, 1, 1}, {true, 2, 1}};
    for (const auto& [up, connects, disconnects] : polls) {
        WifiBackend::ConnectionStatus st;
        st.connected = up;
        backend.feed_status(st);
        CHECK(connect_count == connects);
        CHECK(disconnect_count == disconnects);
    }
}

// A polkit denial is an answer FROM NetworkManager: the daemon is alive and
// owns wlan0 and its supplicant, so wpa_supplicant must not take the radio.
TEST_CASE("NM backend: polkit denial refuses the wpa_supplicant fallback",
          "[network][nm][fallback]") {
    FakeNmcliDir fake;
    fake.fail_all("Error: Not authorized to control networking.");
    ScopedPathPrepend path(fake.dir);

    WifiBackendNetworkManager backend;
    backend.set_silent(true);
    WiFiError result = backend.start();

    REQUIRE(result.result == WiFiResult::PERMISSION_DENIED);
    CHECK_FALSE(backend.supports_wpa_supplicant_fallback());
}

TEST_CASE("NM backend: polls while DHCP is pending", "[network][nm][status][wifi_dhcp_pending]") {
    FakeNmcliDir fake;
    ScopedPathPrepend path_prepend(fake.dir);
    std::atomic<int> connects{0};
    std::atomic<int> changes{0};
    TestableNMBackend backend;
    backend.force_running("wlan0");
    backend.register_event_callback("CONNECTED", [&](const std::string&) { connects++; });
    backend.register_event_callback("ADDRESS_CHANGED", [&](const std::string&) { changes++; });

    WifiBackend::ConnectionStatus st;
    st.connected = true;
    st.ssid = "Home";
    st.awaiting_ipv4 = true;

    SECTION("a poll during a user's join leaves the outcome to nmcli") {
        fake.hold();
        REQUIRE(backend.connect_network("Home", "", false).success());
        REQUIRE(helix_test::wait_until([&] { return fake.call_count() >= 1; }, 8000));
        CHECK(backend.feed_status(st).empty());
        CHECK(connects == 0);
        fake.release();
        REQUIRE(helix_test::wait_until([&] { return connects.load() == 1; }, 8000));
    }

    SECTION("a disconnect cancels the running join") {
        fake.hold();
        REQUIRE(backend.connect_network("Home", "", false).success());
        REQUIRE(helix_test::wait_until([&] { return fake.call_count() >= 1; }, 8000));
        REQUIRE(backend.disconnect_network().success());
        CHECK_FALSE(backend.join_pending());
        CHECK(connects == 0);
    }

    SECTION("the address arriving fires ADDRESS_CHANGED once") {
        CHECK(backend.feed_status(st) == "CONNECTED");
        st.awaiting_ipv4 = false;
        st.ip_address = "10.0.0.9";
        CHECK(backend.feed_status(st) == "ADDRESS_CHANGED");
        CHECK(backend.feed_status(st).empty());
        CHECK(changes == 1);
    }
}

TEST_CASE("NM backend: the status poll drops --rescan no only when nmcli rejects it",
          "[network][nm][status]") {
    FakeNmcliDir fake;
    ScopedPathPrepend path_prepend(fake.dir);
    fake.set_network("Home");
    const std::string lists = fake.dir + "/lists";
    ::setenv("NMCLI_LISTS", lists.c_str(), 1);
    TestableNMBackend backend;
    backend.force_running("wlan0");
    const std::string plain = "-t -f IN-USE,SSID,SIGNAL device wifi list ifname wlan0";
    const std::string cached = plain + " --rescan no";
    std::vector<std::string> sent{cached, cached};
    SECTION("a passing failure keeps the option") {
        std::ofstream(lists + ".busy");
    }
    SECTION("an nmcli without the option is asked plainly from then on") {
        ::setenv("NMCLI_OLD", "1", 1);
        sent = {cached, plain, plain};
    }

    backend.poll_status_now();
    const auto status = backend.poll_status_now();
    REQUIRE(status);
    CHECK(status->ssid == "Home");
    CHECK(fake.log_lines("lists") == sent);
}

TEST_CASE("NM backend: a link leaving the activated state clears the address at once",
          "[network][nm][status][link_events]") {
    FakeNmcliDir fake;
    ScopedPathPrepend path_prepend(fake.dir);
    fake.set_network("Home");
    std::atomic<int> disconnects{0};
    auto link_generation = std::make_shared<std::atomic<unsigned>>(0);
    TestableNMBackend backend;
    backend.force_running("wlan0");
    backend.register_event_callback("DISCONNECTED", [&](const std::string&) { disconnects++; });
    backend.run_status_thread(std::make_unique<helix::net::CounterLinkEvents>(link_generation));
    REQUIRE(helix_test::wait_until([&] { return backend.get_status().ip_address == "10.0.0.9"; },
                                   8000));

    CHECK(backend.get_status().ssid == "Home");

    // NetworkManager removes the address as it deactivates the link; the
    // kernel announces that, well inside the 5 s between timed polls.
    fake.set_device("110 (deactivating)", "");
    link_generation->fetch_add(1);
    CHECK(helix_test::wait_until([&] { return disconnects.load() == 1; }, 2000));
    const WifiBackend::ConnectionStatus st = backend.get_status();
    CHECK_FALSE(st.connected);
    CHECK(st.ip_address.empty());
    backend.stop();
}

TEST_CASE("NM backend: a join holds on two good readings a span apart", "[network][nm]") {
    using Check = TestableNMBackend::JoinCheck;
    using std::chrono::milliseconds;
    const std::chrono::steady_clock::time_point t0{};
    struct Reading {
        int at_ms;
        std::optional<bool> on_network;
        std::optional<Check> answer;
    };
    const std::optional<Check> wait;
    const std::vector<Reading> rows[] = {
        {{0, true, wait}, {500, true, wait}, {1000, true, Check::HELD}},
        // A failed reading once the span has passed.
        {{0, true, wait}, {1500, std::nullopt, wait}, {1750, true, Check::HELD}},
        {{0, true, wait}, {100, false, wait}, {1100, true, wait}, {2100, true, Check::HELD}},
        {{0, true, wait}, {500, false, wait}, {5000, false, Check::NOT_HELD}},
        // No time left for the second reading.
        {{4500, true, Check::UNCONFIRMED}},
        {{0, std::nullopt, wait}, {5000, std::nullopt, Check::UNCONFIRMED}},
    };
    for (const auto& readings : rows) {
        TestableNMBackend::JoinWatch watch{t0 + milliseconds(5000), milliseconds(1000)};
        for (const Reading& r : readings) {
            CAPTURE(r.at_ms);
            const auto now = t0 + milliseconds(r.at_ms);
            CHECK(watch.take(r.on_network, now) == r.answer);
            CHECK((r.answer || watch.next > now));
        }
    }
}

TEST_CASE("NM backend: a failed saved join asks for a password only when the secret failed",
          "[network][nm][wifi_saved]") {
    const std::pair<const char*, WiFiResult> rows[] = {
        {"activation failed: Secrets were required.", WiFiResult::AUTHENTICATION_FAILED},
        {"No network with SSID 'Home' found.", WiFiResult::NETWORK_NOT_FOUND},
        {"(5) IP configuration could not be reserved.", WiFiResult::CONNECTION_FAILED}};
    for (const auto& [error, result] : rows) {
        CHECK(TestableNMBackend::saved_join_failure(std::string("Error: ") + error) == result);
    }
}

// [slow]: each section forks the fake nmcli shell script, about 0.1 s.
TEST_CASE("NM backend: a saved join activates the stored profile with no password",
          "[network][nm][wifi_saved][slow]") {
    FakeNmcliDir fake;
    ScopedPathPrepend path_prepend(fake.dir);
    fake.set_profiles({{"5f1c2d3e-aaaa-4bbb-8ccc-0123456789ab", "Home"}});

    std::atomic<bool> connected{false};
    std::atomic<bool> auth_failed{false};
    TestableNMBackend backend;
    backend.force_running("wlan0");
    backend.register_event_callback("CONNECTED", [&](const std::string&) { connected = true; });
    backend.register_event_callback("AUTH_FAILED", [&](const std::string&) { auth_failed = true; });

    SECTION("joins with the profile's own secret") {
        REQUIRE(backend.connect_saved_network("Home").success());
        REQUIRE(helix_test::wait_until([&connected] { return connected.load(); }, 8000));
        CHECK(fake.argv_lines() ==
              std::vector<std::string>{"device", "wifi", "connect", "Home", "ifname", "wlan0"});
    }

    SECTION("a network with no profile is refused before nmcli connects") {
        CHECK(backend.connect_saved_network("Cafe").result == WiFiResult::NOT_SAVED);
        CHECK(fake.call_count() == 0);
    }

    SECTION("exit 0 counts only with the interface on that network") {
        struct Row {
            const char* up_on; ///< SSID the interface is on
            bool active_profile_is_home;
            bool joined;
        };
        std::atomic<int> failed_result{-1};
        backend.register_event_callback("CONNECT_FAILED", [&](const std::string& d) {
            failed_result = static_cast<int>(helix::wifi::wifi_connect_failed_event_parse(d).first);
        });
        backend.join_settle_time_ = std::chrono::milliseconds(0);
        for (const Row& row : {Row{"Cafe", false, false}, Row{"preconfigured", true, true}}) {
            INFO(row.up_on);
            connected = false;
            failed_result = -1;
            fake.set_network(row.up_on);
            if (row.active_profile_is_home)
                fake.set_active("5f1c2d3e-aaaa-4bbb-8ccc-0123456789ab", "wlan0");
            REQUIRE(backend.connect_saved_network("Home").success());
            REQUIRE(helix_test::wait_until(
                [&] { return connected.load() || failed_result.load() >= 0; }, 8000));
            CHECK(connected.load() == row.joined);
            CHECK(failed_result.load() ==
                  (row.joined ? -1 : static_cast<int>(WiFiResult::CONNECTION_FAILED)));
        }
    }

    SECTION("a refused permission stays a permission error") {
        std::atomic<int> failed_result{-1};
        backend.register_event_callback("CONNECT_FAILED", [&](const std::string& d) {
            failed_result = static_cast<int>(helix::wifi::wifi_connect_failed_event_parse(d).first);
        });
        fake.fail_all("Error: Connection activation failed: Not authorized to control networking.");
        REQUIRE(backend.connect_saved_network("Home").success());
        REQUIRE(helix_test::wait_until([&] { return failed_result.load() >= 0; }, 8000));
        CHECK(failed_result.load() == static_cast<int>(WiFiResult::PERMISSION_DENIED));
        CHECK_FALSE(auth_failed.load());
    }

    SECTION("a rejected profile asks for a password and keeps the profile") {
        // The stale-profile error is the one the password join answers by
        // deleting the profile; a saved join has no password to retry with.
        fake.fail_first();
        REQUIRE(backend.connect_saved_network("Home").success());
        REQUIRE(helix_test::wait_until([&auth_failed] { return auth_failed.load(); }, 8000));
        CHECK(fake.call_count() == 1);
    }
}

// The password pair and 'hidden yes' appear only when they apply, and ifname is always last.
TEST_CASE("NM backend: connect_argv", "[network][nm][hidden]") {
    struct Row {
        const char* ssid;
        const char* password;
        bool hidden;
        std::vector<std::string> argv;
    };
    const Row rows[] = {
        {"HomeNet",
         "secret",
         false,
         {"device", "wifi", "connect", "HomeNet", "password", "secret", "ifname", "wlan0"}},
        {"HiddenNet",
         "secret",
         true,
         {"device", "wifi", "connect", "HiddenNet", "password", "secret", "hidden", "yes", "ifname",
          "wlan0"}},
        {"HiddenOpen",
         "",
         true,
         {"device", "wifi", "connect", "HiddenOpen", "hidden", "yes", "ifname", "wlan0"}},
    };
    for (const Row& row : rows) {
        INFO(row.ssid);
        CHECK(TestableNMBackend::connect_argv(row.ssid, row.password, row.hidden, "wlan0") ==
              row.argv);
    }
}

TEST_CASE("NM backend: a profile with settings of its own is not replaceable",
          "[network][nm][wifi_saved]") {
    const std::map<std::string, std::string> dhcp{{"connection.interface-name", ""},
                                                  {"connection.autoconnect", "yes"},
                                                  {"connection.autoconnect-priority", "0"},
                                                  {"ipv4.method", "auto"},
                                                  {"ipv4.addresses", ""},
                                                  {"ipv4.gateway", ""},
                                                  {"ipv4.dns", ""},
                                                  {"ipv4.routes", ""},
                                                  {"ipv6.method", "auto"},
                                                  {"ipv6.addresses", ""},
                                                  {"802-11-wireless.cloned-mac-address", ""}};
    CHECK_FALSE(TestableNMBackend::profile_holds_own_settings(dhcp));
    const std::vector<std::pair<std::string, std::string>> own{
        {"ipv4.method", "manual"},
        {"ipv4.addresses", "192.168.1.50/24"},
        {"ipv4.gateway", "192.168.1.1"},
        {"ipv4.dns", "1.1.1.1"},
        {"ipv4.routes", "10.0.0.0/8 192.168.1.2"},
        {"ipv6.method", "manual"},
        {"ipv6.addresses", "fd00::5/64"},
        {"802-11-wireless.cloned-mac-address", "02:11:22:33:44:55"},
        {"connection.autoconnect", "no"},
        {"connection.autoconnect-priority", "10"},
        {"802-11-wireless-security.key-mgmt", "wpa-eap"}};
    for (const auto& [key, value] : own) {
        CAPTURE(key, value);
        auto fields = dhcp;
        fields[key] = value;
        CHECK(TestableNMBackend::profile_holds_own_settings(fields));
    }
}

#endif // __APPLE__
