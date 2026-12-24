// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../test_helpers/fd_floor.h"
#include "wifi_link_monitor.h"
#include "wifi_wpa_ctrl_io.h"

#include <cerrno>
#include <string>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using namespace helix;
using helix::wifi::wpa_ctrl_fd_attach;
using helix::wifi::wpa_ctrl_fd_pending;
using helix::wifi::wpa_ctrl_fd_request;

namespace {

constexpr const char* kProcSample =
    "Inter-| sta-|   Quality        |   Discarded packets               | Missed | WE\n"
    " face | tstat| link level noise |  nwid  crypt   frag  retry   misc | beacon | 22\n"
    " wlan0: 0000   58.  -52.  -256        0      0      0     17      3        4\n";

LinkSample sample(int64_t t, bool connected, int freq, std::optional<int> rssi) {
    LinkSample s;
    s.uptime_s = t;
    s.connected = connected;
    s.frequency_mhz = freq;
    s.radio.rssi_dbm = rssi;
    return s;
}

/// A datagram socketpair whose descriptors are numbered past FD_SETSIZE: the client end
/// the backend would hold, and the daemon's end.
struct CtrlPair {
    helix::test::FdFloor floor{FD_SETSIZE + 4096};
    int client = -1;
    int daemon = -1;

    CtrlPair() {
        int fds[2];
        REQUIRE(socketpair(AF_UNIX, SOCK_DGRAM, 0, fds) == 0);
        client = fds[0];
        daemon = fds[1];
        REQUIRE(client >= FD_SETSIZE);
    }
    ~CtrlPair() {
        close(client);
        close(daemon);
    }
    void daemon_sends(const std::string& datagram) const {
        REQUIRE(send(daemon, datagram.data(), datagram.size(), 0) ==
                static_cast<ssize_t>(datagram.size()));
    }
    std::string daemon_receives() const {
        char buf[256];
        const ssize_t n = recv(daemon, buf, sizeof(buf), MSG_DONTWAIT);
        return n > 0 ? std::string(buf, static_cast<size_t>(n)) : std::string();
    }
};

} // namespace

// WiFi link telemetry: /proc parsing, change classification, rate limit, the
// bounded history and the identifier-free `network` bundle section.

TEST_CASE("/proc/net/wireless parses quality, level and counters", "[wifi][link]") {
    auto st = parse_proc_net_wireless(kProcSample);
    REQUIRE(st);
    CHECK(*st->link_quality == 58);
    CHECK(*st->rssi_dbm == -52);
    CHECK(*st->tx_retries == 17);
    CHECK(*st->missed_beacons == 4);
}

TEST_CASE("channel from frequency", "[wifi][link]") {
    CHECK(wifi_channel_from_frequency(2412) == 1);
    CHECK(wifi_channel_from_frequency(2484) == 14);
    CHECK(wifi_channel_from_frequency(5180) == 36);
    CHECK(wifi_channel_from_frequency(5955) == 1);
    CHECK(wifi_channel_from_frequency(0) == 0);
}

TEST_CASE("link change classification", "[wifi][link]") {
    auto up24 = sample(0, true, 2437, -50);
    CHECK(classify_link_change(nullptr, up24) == LinkEvent::None);
    CHECK(classify_link_change(&up24, sample(30, true, 2437, -55)) == LinkEvent::None);
    CHECK(classify_link_change(&up24, sample(30, true, 5180, -50)) == LinkEvent::FrequencyChanged);
    CHECK(classify_link_change(&up24, sample(30, true, 2437, -65)) == LinkEvent::RssiDrop);
    CHECK(classify_link_change(&up24, sample(30, true, 2437, -64)) == LinkEvent::None);
    CHECK(classify_link_change(&up24, sample(30, false, 0, std::nullopt)) ==
          LinkEvent::Disconnected);
    auto down = sample(0, false, 0, std::nullopt);
    CHECK(classify_link_change(&down, up24) == LinkEvent::Reconnected);
    CHECK(classify_link_change(&down, sample(30, false, 0, std::nullopt)) == LinkEvent::None);
    // Unknown frequency on either side is not a change.
    CHECK(classify_link_change(&up24, sample(30, true, 0, -50)) == LinkEvent::None);
}

TEST_CASE("INFO rate limit", "[wifi][link]") {
    CHECK(link_info_allowed(LinkEvent::Disconnected, 100, std::nullopt));
    CHECK_FALSE(link_info_allowed(LinkEvent::Disconnected, 100 + kLinkInfoMinIntervalS - 1, 100));
    CHECK(link_info_allowed(LinkEvent::Disconnected, 100 + kLinkInfoMinIntervalS, 100));
    // A restore is exempt so a logged drop always has its recovery.
    CHECK(link_info_allowed(LinkEvent::Reconnected, 101, 100));
}

TEST_CASE("link history is bounded and drops the oldest", "[wifi][link]") {
    LinkHistory h(3);
    for (int i = 0; i < 10; ++i) {
        h.push(sample(i, true, 2437, -50));
    }
    REQUIRE(h.size() == 3);
    CHECK(h.samples().front().uptime_s == 7);
    CHECK(h.samples().back().uptime_s == 9);
}

TEST_CASE("network bundle section carries link fields and no identifiers",
          "[wifi][link][security]") {
    LinkHistory h(5);
    LinkSample s = sample(5, true, 5180, -48);
    s.radio.link_quality = 60;
    s.radio.tx_retries = 9;
    h.push(s);
    h.push(sample(35, false, 0, std::nullopt));

    auto j = link_history_to_json(h, true);
    auto cur = j["current"];
    CHECK(cur["connected"] == false);
    CHECK_FALSE(cur.contains("frequency_mhz")); // omitted, not zero-filled

    auto first = j["history"][0];
    CHECK(first["frequency_mhz"] == 5180);
    CHECK(first["band"] == "5GHz");
    CHECK(first["channel"] == 36);
    CHECK(first["rssi_dbm"] == -48);
    CHECK(first["link_quality"] == 60);
    CHECK(first["tx_retries"] == 9);

    const std::string dump = j.dump();
    for (const char* banned : {"ssid", "bssid", "mac", "address"}) {
        CHECK(dump.find(banned) == std::string::npos);
    }

    // An unknown frequency stays out of the section, which says so when the backend has none.
    LinkHistory no_freq(3);
    no_freq.push(sample(1, true, 0, -50));
    CHECK(link_history_to_json(no_freq, false)["frequency_available"] == false);
    CHECK(link_history_to_json(no_freq, true)["frequency_available"] == true);
}

TEST_CASE("a link sample comes only from a status that was read", "[wifi][link]") {
    WifiBackend::ConnectionStatus st;
    st.connected = true;
    st.frequency_mhz = 2437;

    const auto live = link_sample_from_status(st, 42, kProcSample, "wlan0");
    REQUIRE(live.has_value());
    CHECK(live->uptime_s == 42);
    CHECK(live->connected);
    CHECK(live->frequency_mhz == 2437);
    CHECK(live->radio.rssi_dbm == -52);

    // A disconnected status samples no radio row.
    st.connected = false;
    const auto down = link_sample_from_status(st, 7, kProcSample, "wlan0");
    REQUIRE(down.has_value());
    CHECK_FALSE(down->connected);
    CHECK(down->frequency_mhz == 0);
    CHECK_FALSE(down->radio.rssi_dbm.has_value());

    // The cached answer of a wedged lane: recording it would log a stale link.
    st.unresponsive = true;
    CHECK_FALSE(link_sample_from_status(st, 43, kProcSample, "wlan0").has_value());
}

// The wpa_supplicant control requests run on a socket the backend opens at any time
// (one per STATUS probe), so its number can be past FD_SETSIZE. A socketpair stands
// in for the daemon: the test queues the daemon's datagrams, then makes the request.

TEST_CASE("wpa ctrl request past FD_SETSIZE skips events and returns the reply", "[wifi][2283]") {
    CtrlPair pair;
    pair.daemon_sends("<3>CTRL-EVENT-SCAN-STARTED ");
    pair.daemon_sends("IFNAME=wlan0 <3>CTRL-EVENT-SCAN-RESULTS ");
    pair.daemon_sends("wpa_state=COMPLETED\n");

    char reply[128];
    size_t len = sizeof(reply);
    REQUIRE(wpa_ctrl_fd_request(pair.client, "STATUS", 6, reply, &len) == 0);
    CHECK(std::string(reply, len) == "wpa_state=COMPLETED\n");
    CHECK(pair.daemon_receives() == "STATUS");
}

TEST_CASE("wpa ctrl pending and attach past FD_SETSIZE", "[wifi][2283]") {
    CtrlPair pair;
    CHECK(wpa_ctrl_fd_pending(pair.client) == 0);
    pair.daemon_sends("OK\n");
    CHECK(wpa_ctrl_fd_pending(pair.client) == 1);
    CHECK(wpa_ctrl_fd_attach(pair.client, true) == 0);
    CHECK(pair.daemon_receives() == "ATTACH");

    pair.daemon_sends("FAIL\n");
    CHECK(wpa_ctrl_fd_attach(pair.client, false) == -1);
    CHECK(pair.daemon_receives() == "DETACH");
}
