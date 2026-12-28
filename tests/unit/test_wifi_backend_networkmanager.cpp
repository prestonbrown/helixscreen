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
#include <tuple>

#include "../catch_amalgamated.hpp"

#ifndef __APPLE__

// NetworkManager backend. Most cases feed it canned nmcli output; the connect
// cases exec the fake nmcli that FakeNmcliDir puts on PATH.

class TestableNMBackend : public WifiBackendNetworkManager {
  public:
    // Expose private methods for unit testing via public wrappers
    using WifiBackendNetworkManager::connect_argv;
    using WifiBackendNetworkManager::ConnectAttempt;
    using WifiBackendNetworkManager::is_polkit_permission_error;
    using WifiBackendNetworkManager::join_settle_time_;
    using WifiBackendNetworkManager::JoinCheck;
    using WifiBackendNetworkManager::JoinWatch;
    using WifiBackendNetworkManager::may_retry_on_fresh_profile;
    using WifiBackendNetworkManager::note_scanned_bands;
    using WifiBackendNetworkManager::parse_profile_ssid;
    using WifiBackendNetworkManager::parse_scan_output;
    using WifiBackendNetworkManager::parse_wifi_profile_uuids;
    using WifiBackendNetworkManager::poll_status_now;
    using WifiBackendNetworkManager::profile_holds_own_settings;
    using WifiBackendNetworkManager::saved_join_failure;
    using WifiBackendNetworkManager::split_nmcli_fields;
    using WifiBackendNetworkManager::validate_input;

    TestableNMBackend() {
        join_confirm_span_ = std::chrono::milliseconds(10);
    }

    /// A connect thread not yet waited for.
    bool join_pending() const {
        return connect_thread_.joinable();
    }

    std::string feed_status(const ConnectionStatus& st) {
        return apply_polled_status(st);
    }

    /// Reset the connection-transition latch, standing in for what start() does
    /// on a reused backend (wifi_backend_networkmanager.cpp) so the next poll
    /// re-fires CONNECTED even if the system was already connected (#1059).
    /// TEST_MIRROR_OK: start() shells out to nmcli and refuses without a live
    /// NetworkManager, so the latch is seeded directly; the transition rule the
    /// reset feeds is production's own apply_polled_status(), not a copy.
    /// Exposed as a public hook because free TEST_CASE bodies aren't covered by
    /// friendship.
    void reset_prev_connected() {
        prev_connected_.store(false);
    }

    /// Feed one poll result through production's own poll handler — the same
    /// apply_polled_status() call status_thread_func() makes on each tick, minus
    /// the nmcli subprocess that produced the ConnectionStatus. Returns the raw
    /// event string production fired, or empty if no transition.
    std::string simulate_status_poll(bool connected) {
        ConnectionStatus st;
        st.connected = connected;
        st.ssid = connected ? "TestSSID" : "";
        st.signal_strength = connected ? 75 : 0;
        st.ip_address = connected ? "192.168.1.100" : "";
        st.mac_address = "de:ad:be:ef:ca:fe";

        return apply_polled_status(st);
    }

    /// Seed the state start() would have established — a resolved interface
    /// and a live backend — since start() itself shells out to nmcli and
    /// refuses without a real NetworkManager.
    void force_running(const char* iface) {
        running_ = true;
        wifi_interface_ = iface;
    }
};

// ============================================================================
// nmcli Field Splitting Tests
// ============================================================================

TEST_CASE("NM backend: split_nmcli_fields", "[network][nm][parsing]") {
    struct Row {
        const char* line;
        std::vector<std::string> fields;
    };
    const Row rows[] = {
        {"SSID:75:WPA2", {"SSID", "75", "WPA2"}},
        {R"(My\:Network:80:WPA2)", {"My:Network", "80", "WPA2"}},
        {R"(a\:b\:c:100:--)", {"a:b:c", "100", "--"}},
        {"a::c", {"a", "", "c"}},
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
             {"NMCLI_ARGV", "NMCLI_COUNT", "NMCLI_FAIL_FIRST", "NMCLI_FAIL_ALL", "NMCLI_CONN_DIR",
              "NMCLI_FAIL_FIRST_MSG", "NMCLI_LOG", "NMCLI_CONNECT_ADDS", "NMCLI_HOLD",
              "NMCLI_DEVICE_DIR", "NMCLI_OLD", "NMCLI_LISTS", "NMCLI_FAIL_UP"}) {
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

    /// Every invocation fails with `stderr_line` on stderr and nothing on stdout.
    void fail_all(const char* stderr_line) {
        ::setenv("NMCLI_FAIL_ALL", stderr_line, 1);
    }

    /// Holds every connect until the fake dir is removed or the join canceled.
    void hold() {
        std::ofstream(dir + "/hold");
        ::setenv("NMCLI_HOLD", (dir + "/hold").c_str(), 1);
    }

    /// The interface is up on `ssid`, whatever was joined.
    void set_network(const std::string& ssid) {
        ::setenv("NMCLI_DEVICE_DIR", dir.c_str(), 1);
        std::ofstream(dir + "/GENERAL") << "GENERAL.STATE:100 (connected)\n";
        std::ofstream(dir + "/IN-USE,SSID,SIGNAL") << "*:" + ssid + ":70\n";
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
        {"OpenNet", "", false, {"device", "wifi", "connect", "OpenNet", "ifname", "wlan0"}},
    };
    for (const Row& row : rows) {
        INFO(row.ssid);
        CHECK(TestableNMBackend::connect_argv(row.ssid, row.password, row.hidden, "wlan0") ==
              row.argv);
    }
}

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
            ::setenv("NMCLI_DEVICE_DIR", fake.dir.c_str(), 1);
            std::ofstream(fake.dir + "/GENERAL") << "GENERAL.STATE:70 (connecting)\n";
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

TEST_CASE("NM backend: a fresh-profile retry follows only a join nmcli tried",
          "[network][nm][wifi_saved]") {
    using Attempt = TestableNMBackend::ConnectAttempt;
    auto attempt = [](int exit_code, const char* err = "", bool timed_out = false) {
        Attempt a;
        a.exit_code = exit_code;
        a.stderr_out = err;
        a.timed_out = timed_out;
        return a;
    };
    CHECK(TestableNMBackend::may_retry_on_fresh_profile(attempt(4)));
    CHECK(TestableNMBackend::may_retry_on_fresh_profile(attempt(1)));
    for (int code : {-1, 0, 2, 8, 10, 127}) {
        CAPTURE(code);
        CHECK_FALSE(TestableNMBackend::may_retry_on_fresh_profile(attempt(code)));
    }
    CHECK_FALSE(TestableNMBackend::may_retry_on_fresh_profile(attempt(4, "", true)));
    CHECK_FALSE(TestableNMBackend::may_retry_on_fresh_profile(
        attempt(4, "Error: Not authorized to control networking.")));
}

TEST_CASE("NM backend: a 5 GHz network in a scan marks the radio dual-band",
          "[network][nm][parsing]") {
    TestableNMBackend backend;
    REQUIRE_FALSE(backend.supports_5ghz());
    backend.note_scanned_bands(backend.parse_scan_output(" :Home:80:WPA2:2412 MHz\n"));
    CHECK_FALSE(backend.supports_5ghz());
    backend.note_scanned_bands(backend.parse_scan_output(" :Home:60:WPA2:5180 MHz\n"));
    CHECK(backend.supports_5ghz());
}

TEST_CASE("NM backend: a network offering only WPA3 is marked WPA3-only",
          "[network][nm][parsing]") {
    TestableNMBackend backend;
    auto networks = backend.parse_scan_output(" :Sae:80:WPA3:2412 MHz\n"
                                              " :Mixed:70:WPA2 WPA3:2437 MHz\n"
                                              " :Old:60:WPA1 WPA2:2462 MHz\n");
    REQUIRE(networks.size() == 3);
    CHECK(networks[0].wpa3_only);
    CHECK_FALSE(networks[1].wpa3_only);
    CHECK_FALSE(networks[2].wpa3_only);
}
// ============================================================================
// Scan Output Parsing Tests
// ============================================================================

TEST_CASE("NM backend: parse_scan_output", "[network][nm][parsing]") {
    TestableNMBackend backend;

    SECTION("Typical scan output with multiple networks") {
        // nmcli -t -f IN-USE,SSID,SIGNAL,SECURITY device wifi list
        std::string output = " :HomeNetwork-5G:92:WPA2\n"
                             "*:Office-Main:78:WPA2\n"
                             " :CoffeeShop_Free:68:\n"
                             " :IoT-Devices:55:WPA\n";

        auto networks = backend.parse_scan_output(output);
        REQUIRE(networks.size() == 4);

        // First network
        CHECK(networks[0].ssid == "HomeNetwork-5G");
        CHECK(networks[0].signal_strength == 92);
        CHECK(networks[0].is_secured == true);
        CHECK(networks[0].security_type == "WPA2");

        // Connected network (marked with *)
        CHECK(networks[1].ssid == "Office-Main");
        CHECK(networks[1].signal_strength == 78);

        // Open network (no security field)
        CHECK(networks[2].ssid == "CoffeeShop_Free");
        CHECK(networks[2].signal_strength == 68);
        CHECK(networks[2].is_secured == false);
        CHECK(networks[2].security_type == "Open");

        // WPA network
        CHECK(networks[3].ssid == "IoT-Devices");
        CHECK(networks[3].is_secured == true);
        CHECK(networks[3].security_type == "WPA");
    }

    SECTION("Hidden networks (empty SSID) are skipped") {
        std::string output = " ::45:WPA2\n"
                             " :VisibleNet:80:WPA2\n"
                             " ::30:WPA\n";

        auto networks = backend.parse_scan_output(output);
        REQUIRE(networks.size() == 1);
        CHECK(networks[0].ssid == "VisibleNet");
    }

    SECTION("SSIDs with escaped colons") {
        std::string output = " :My\\:Network\\:5G:85:WPA2\n";

        auto networks = backend.parse_scan_output(output);
        REQUIRE(networks.size() == 1);
        CHECK(networks[0].ssid == "My:Network:5G");
        CHECK(networks[0].signal_strength == 85);
    }

    SECTION("Duplicate SSIDs deduplicated, keeping strongest signal") {
        std::string output = " :MeshNet:40:WPA2\n"
                             " :MeshNet:85:WPA2\n"
                             " :MeshNet:60:WPA2\n"
                             " :OtherNet:70:WPA2\n";

        auto networks = backend.parse_scan_output(output);
        REQUIRE(networks.size() == 2);

        // Find MeshNet - should have strongest signal (85)
        auto mesh = std::find_if(networks.begin(), networks.end(),
                                 [](const WiFiNetwork& n) { return n.ssid == "MeshNet"; });
        REQUIRE(mesh != networks.end());
        CHECK(mesh->signal_strength == 85);
    }

    SECTION("Empty output returns empty vector") {
        auto networks = backend.parse_scan_output("");
        REQUIRE(networks.empty());
    }

    SECTION("Malformed lines are skipped") {
        std::string output = "garbage line with no structure\n"
                             " :GoodNetwork:75:WPA2\n"
                             ":::\n"
                             " :AnotherGood:60:WPA\n";

        auto networks = backend.parse_scan_output(output);
        REQUIRE(networks.size() == 2);
        CHECK(networks[0].ssid == "GoodNetwork");
        CHECK(networks[1].ssid == "AnotherGood");
    }

    SECTION("Signal strength clamped to 0-100") {
        std::string output = " :StrongNet:150:WPA2\n"
                             " :WeakNet:-5:WPA2\n"
                             " :NormalNet:50:WPA2\n";

        auto networks = backend.parse_scan_output(output);
        REQUIRE(networks.size() == 3);

        // All signals should be clamped to valid range
        for (const auto& net : networks) {
            CHECK(net.signal_strength >= 0);
            CHECK(net.signal_strength <= 100);
        }
    }

    SECTION("WPA3 security type detected") {
        std::string output = " :SecureNet:90:WPA3\n";

        auto networks = backend.parse_scan_output(output);
        REQUIRE(networks.size() == 1);
        CHECK(networks[0].is_secured == true);
        CHECK(networks[0].security_type == "WPA3");
    }

    SECTION("WPA1 WPA2 mixed security") {
        std::string output = " :MixedNet:75:WPA1 WPA2\n";

        auto networks = backend.parse_scan_output(output);
        REQUIRE(networks.size() == 1);
        CHECK(networks[0].is_secured == true);
        // Should detect WPA2 as the highest security
        CHECK(networks[0].security_type == "WPA2");
    }

    SECTION("WEP security detected") {
        std::string output = " :OldRouter:40:WEP\n";

        auto networks = backend.parse_scan_output(output);
        REQUIRE(networks.size() == 1);
        CHECK(networks[0].is_secured == true);
        CHECK(networks[0].security_type == "WEP");
    }

    SECTION("Non-numeric signal strength skipped") {
        std::string output = " :BadSignal:abc:WPA2\n"
                             " :GoodNet:75:WPA2\n";

        auto networks = backend.parse_scan_output(output);
        REQUIRE(networks.size() == 1);
        CHECK(networks[0].ssid == "GoodNet");
    }

    SECTION("Lines with too few fields are skipped") {
        std::string output = " :OnlyTwo\n"
                             " :GoodNet:75:WPA2\n";

        auto networks = backend.parse_scan_output(output);
        REQUIRE(networks.size() == 1);
        CHECK(networks[0].ssid == "GoodNet");
    }
}

// ============================================================================
// Band Parsing (helixscreen#1189)
//
// The NM backend used to request only IN-USE,SSID,SIGNAL,SECURITY, so every
// network arrived with frequency 0 and its band unknowable. FREQ is now the
// fifth field, rendered by nmcli as "<n> MHz".
// ============================================================================

TEST_CASE("NM backend: parse_scan_output reads the FREQ field", "[network][nm][band][1189]") {
    TestableNMBackend backend;

    SECTION("Frequency populates band_mask") {
        std::string output = " :TwoFour:70:WPA2:2437 MHz\n"
                             " :FiveGig:60:WPA2:5745 MHz\n";

        auto networks = backend.parse_scan_output(output);
        REQUIRE(networks.size() == 2);
        CHECK(networks[0].frequency_mhz == 2437);
        CHECK(networks[0].band_mask == WIFI_BAND_2_4GHZ);
        CHECK(networks[1].frequency_mhz == 5745);
        CHECK(networks[1].band_mask == WIFI_BAND_5GHZ);
    }

    SECTION("Dual-band SSID collapses to one row advertising both bands") {
        // The 2.4GHz BSS is stronger, so the 5GHz twin used to vanish entirely.
        std::string output = " :HomeNet:82:WPA2:2437 MHz\n"
                             " :HomeNet:54:WPA2:5745 MHz\n";

        auto networks = backend.parse_scan_output(output);
        REQUIRE(networks.size() == 1);
        CHECK(networks[0].signal_strength == 82);
        CHECK((networks[0].band_mask & WIFI_BAND_5GHZ) != 0);
        CHECK((networks[0].band_mask & WIFI_BAND_2_4GHZ) != 0);
    }

    SECTION("Missing FREQ field leaves the band unknown, not wrong") {
        std::string output = " :LegacyNmcli:75:WPA2\n";

        auto networks = backend.parse_scan_output(output);
        REQUIRE(networks.size() == 1);
        CHECK(networks[0].frequency_mhz == 0);
        CHECK(networks[0].band_mask == WIFI_BAND_NONE);
    }

    SECTION("Unparseable FREQ is ignored") {
        std::string output = " :WeirdFreq:75:WPA2:not-a-number\n";

        auto networks = backend.parse_scan_output(output);
        REQUIRE(networks.size() == 1);
        CHECK(networks[0].frequency_mhz == 0);
        CHECK(networks[0].band_mask == WIFI_BAND_NONE);
    }
}

// ============================================================================
// Input Validation Tests
// ============================================================================

TEST_CASE("NM backend: validate_input", "[network][nm][security]") {
    TestableNMBackend backend;

    SECTION("Normal SSID passes validation") {
        auto result = backend.validate_input("MyHomeNetwork", "SSID");
        CHECK(result == "MyHomeNetwork");
    }

    SECTION("Normal password passes validation") {
        auto result = backend.validate_input("MyP@ssw0rd!", "password");
        CHECK(result == "MyP@ssw0rd!");
    }

    SECTION("SSID with spaces passes") {
        auto result = backend.validate_input("My Home Network", "SSID");
        CHECK(result == "My Home Network");
    }

    SECTION("SSID with hyphens and underscores passes") {
        auto result = backend.validate_input("Home-Net_5G", "SSID");
        CHECK(result == "Home-Net_5G");
    }

    SECTION("Empty string rejected") {
        auto result = backend.validate_input("", "SSID");
        CHECK(result.empty());
    }

    SECTION("String with null byte rejected") {
        std::string with_null = "Hello";
        with_null += '\0';
        with_null += "World";
        auto result = backend.validate_input(with_null, "SSID");
        CHECK(result.empty());
    }

    SECTION("String with control characters rejected") {
        auto result = backend.validate_input("Bad\x01Network", "SSID");
        CHECK(result.empty());
    }

    SECTION("String with newline rejected") {
        auto result = backend.validate_input("Bad\nNetwork", "SSID");
        CHECK(result.empty());
    }

    SECTION("String with tab rejected") {
        auto result = backend.validate_input("Bad\tNetwork", "SSID");
        CHECK(result.empty());
    }

    SECTION("String exceeding 255 chars rejected") {
        std::string long_str(256, 'A');
        auto result = backend.validate_input(long_str, "SSID");
        CHECK(result.empty());
    }

    SECTION("String at exactly 255 chars passes") {
        std::string max_str(255, 'A');
        auto result = backend.validate_input(max_str, "SSID");
        CHECK(result == max_str);
    }

    SECTION("DEL character (0x7F) rejected") {
        auto result = backend.validate_input("Bad\x7FNetwork", "SSID");
        CHECK(result.empty());
    }

    SECTION("Unicode characters pass (above ASCII)") {
        // UTF-8 encoded chars above 0x7F should pass
        auto result = backend.validate_input("CafeNet", "SSID");
        CHECK(result == "CafeNet");
    }
}

// ============================================================================
// Backend Lifecycle Tests (no nmcli needed)
// ============================================================================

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
    REQUIRE_FALSE(backend.is_running());
}

// ============================================================================
// Event System Tests
// ============================================================================

TEST_CASE("NM backend: event callback registration", "[network][nm][events]") {
    SECTION("Replacing callback for same event name is rejected") {
        WifiBackendNetworkManager backend;
        int count1 = 0;
        int count2 = 0;

        backend.register_event_callback("SCAN_COMPLETE",
                                        [&count1](const std::string&) { count1++; });
        // Second registration for same name - should be ignored (same as wpa_supplicant)
        backend.register_event_callback("SCAN_COMPLETE",
                                        [&count2](const std::string&) { count2++; });

        REQUIRE(count1 == 0);
        REQUIRE(count2 == 0);
    }

    SECTION("Multiple different events can be registered") {
        WifiBackendNetworkManager backend;

        int scan_count = 0;
        int connect_count = 0;
        int auth_count = 0;

        backend.register_event_callback("SCAN_COMPLETE",
                                        [&scan_count](const std::string&) { scan_count++; });
        backend.register_event_callback("CONNECTED",
                                        [&connect_count](const std::string&) { connect_count++; });
        backend.register_event_callback("AUTH_FAILED",
                                        [&auth_count](const std::string&) { auth_count++; });

        // All registered, none fired
        REQUIRE(scan_count == 0);
        REQUIRE(connect_count == 0);
        REQUIRE(auth_count == 0);
    }
}

// ============================================================================
// Status Cache Tests
// ============================================================================

TEST_CASE("NM backend: get_status returns cached status when not running",
          "[network][nm][status]") {
    WifiBackendNetworkManager backend;
    auto status = backend.get_status();
    REQUIRE_FALSE(status.connected);
    REQUIRE(status.signal_strength == 0);
    REQUIRE(status.ssid.empty());
    REQUIRE(status.ip_address.empty());
    REQUIRE(status.mac_address.empty());
}

TEST_CASE("NM backend: status thread lifecycle", "[network][nm][status]") {
    SECTION("Status thread not running after construction") {
        WifiBackendNetworkManager backend;
        auto status = backend.get_status();
        REQUIRE_FALSE(status.connected);
    }

    SECTION("Multiple stop calls safe with status thread") {
        WifiBackendNetworkManager backend;
        REQUIRE_NOTHROW(backend.stop());
        REQUIRE_NOTHROW(backend.stop());
    }
}

// ============================================================================
// Polkit Permission Error Detection Tests
// ============================================================================

TEST_CASE("NM backend: is_polkit_permission_error", "[network][nm][polkit]") {
    SECTION("Detects 'Not authorized'") {
        CHECK(TestableNMBackend::is_polkit_permission_error(
            "Error: Not authorized to control networking."));
    }

    SECTION("Detects 'Permission denied'") {
        CHECK(TestableNMBackend::is_polkit_permission_error("Error: Permission denied."));
    }

    SECTION("Detects 'Insufficient privileges'") {
        CHECK(TestableNMBackend::is_polkit_permission_error("Error: Insufficient privileges.\n"));
    }

    SECTION("Detects 'insufficient privilege' case-insensitive") {
        CHECK(TestableNMBackend::is_polkit_permission_error("INSUFFICIENT PRIVILEGES"));
    }

    SECTION("Detects polkit keyword") {
        CHECK(TestableNMBackend::is_polkit_permission_error("polkit: authorization check failed"));
    }

    SECTION("Detects NetworkManager D-Bus denial") {
        CHECK(TestableNMBackend::is_polkit_permission_error(
            "org.freedesktop.NetworkManager: not permitted"));
    }

    SECTION("Returns false for empty string") {
        CHECK_FALSE(TestableNMBackend::is_polkit_permission_error(""));
    }

    SECTION("Returns false for wrong password error") {
        CHECK_FALSE(TestableNMBackend::is_polkit_permission_error(
            "Error: Connection activation failed: Secrets were required, but not provided."));
    }

    SECTION("Returns false for timeout error") {
        CHECK_FALSE(
            TestableNMBackend::is_polkit_permission_error("Error: Timeout 90 sec expired."));
    }
}

// ============================================================================
// Status Poll Transition Event Tests (#1059 regression)
// ============================================================================

TEST_CASE("NM backend: status poll fires CONNECTED/DISCONNECTED on transitions",
          "[network][nm][status][events]") {
    TestableNMBackend backend;

    int connect_count = 0;
    int disconnect_count = 0;
    std::string last_event_data;

    backend.register_event_callback("CONNECTED", [&](const std::string& d) {
        connect_count++;
        last_event_data = d;
    });
    backend.register_event_callback("DISCONNECTED",
                                    [&](const std::string&) { disconnect_count++; });

    // Each poll, and how many CONNECTED and DISCONNECTED events have fired after it.
    const std::tuple<bool, int, int> polls[] = {{false, 0, 0}, {true, 1, 0},  {true, 1, 0},
                                                {false, 1, 1}, {false, 1, 1}, {true, 2, 1}};
    for (const auto& [up, connects, disconnects] : polls) {
        backend.simulate_status_poll(up);
        CHECK(connect_count == connects);
        CHECK(disconnect_count == disconnects);
    }
    // The poll names the network it found joined.
    CHECK(last_event_data == helix::wifi::wifi_connected_event_data("TestSSID"));
}

TEST_CASE("NM backend: a disconnect cancels the running join", "[network][nm][status]") {
    FakeNmcliDir fake;
    ScopedPathPrepend path_prepend(fake.dir);
    std::atomic<int> connects{0};
    TestableNMBackend backend;
    backend.force_running("wlan0");
    backend.register_event_callback("CONNECTED", [&](const std::string&) { connects++; });

    fake.hold();
    REQUIRE(backend.connect_network("Home", "", false).success());
    REQUIRE(helix_test::wait_until([&] { return fake.call_count() >= 1; }, 8000));
    // A poll sees the link while nmcli runs: the join's own exit announces it.
    WifiBackend::ConnectionStatus up;
    up.connected = true;
    CHECK(backend.feed_status(up).empty());
    REQUIRE(backend.disconnect_network().success());
    CHECK_FALSE(backend.join_pending());
    CHECK(connects == 0);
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

// ============================================================================
// Status poll transition detection — prev_connected_ reset on stop
// ============================================================================

TEST_CASE("NM backend: start() resets prev_connected_ so next poll re-detects",
          "[network][nm][status][events]") {
    // The backend object is REUSED across a WiFi off/on toggle: WiFiManager
    // drives backend_->set_radio_enabled() and deliberately leaves the backend
    // running, so the member is NOT recreated. A genuine stop()/start() cycle
    // (auto-failover, re-init after INIT_FAILED) hits the same reuse. start()
    // therefore explicitly resets prev_connected_ to false, so the first poll
    // after a restart re-fires CONNECTED if the system is still connected and
    // re-notifies observers (fixes the stale-icon-after-toggle bug, #1059).
    // Here we drive that reset directly since start() needs a live NetworkManager.
    TestableNMBackend backend;

    int connect_count = 0;
    backend.register_event_callback("CONNECTED", [&](const std::string&) { connect_count++; });

    SECTION("reset + simulate_poll fires CONNECTED on next disconnected->connected") {
        backend.simulate_status_poll(true); // CONNECTED fires, prev_=true
        connect_count = 0;

        // Reproduce what start() does on the reused object after a stop/start.
        backend.reset_prev_connected();

        backend.simulate_status_poll(true); // false→true: CONNECTED fires again
        CHECK(connect_count == 1);
    }
}

// ============================================================================
// wpa_supplicant fallback: only when NetworkManager holds nothing
// ============================================================================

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

TEST_CASE("NM backend: an unreachable daemon allows the wpa_supplicant fallback",
          "[network][nm][fallback]") {
    FakeNmcliDir fake;
    fake.fail_all("Error: NetworkManager is not running.");
    ScopedPathPrepend path(fake.dir);

    WifiBackendNetworkManager backend;
    backend.set_silent(true);
    WiFiError result = backend.start();

    REQUIRE(result.result == WiFiResult::SERVICE_NOT_RUNNING);
    CHECK(backend.supports_wpa_supplicant_fallback());
}

// ============================================================================
// Saved profiles
// ============================================================================

TEST_CASE("NM backend: saved Wi-Fi profiles parse from connection show",
          "[network][nm][parsing][wifi_saved]") {
    TestableNMBackend backend;
    CHECK(backend.parse_wifi_profile_uuids(
              "802-3-ethernet:0b1c2d3e-0000-4000-8000-000000000001\n"
              "802-11-wireless:5f1c2d3e-aaaa-4bbb-8ccc-0123456789ab\n"
              "802-11-wireless:not a uuid; rm -rf /\n"
              "802-11-wireless:A1B2C3D4-0000-4000-8000-00000000000F\n") ==
          std::vector<std::string>{"5f1c2d3e-aaaa-4bbb-8ccc-0123456789ab",
                                   "A1B2C3D4-0000-4000-8000-00000000000F"});
    CHECK(backend.parse_profile_ssid("802-11-wireless.ssid:Home Net\n") == "Home Net");
    // nmcli escapes a colon in terse output; an unescaped one still rejoins.
    CHECK(backend.parse_profile_ssid("802-11-wireless.ssid:a\\:b\n") == "a:b");
    CHECK(backend.parse_profile_ssid("802-11-wireless.ssid:a:b\n") == "a:b");
    CHECK(backend.parse_profile_ssid("").empty());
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

#endif // __APPLE__
