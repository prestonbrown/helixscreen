// SPDX-License-Identifier: GPL-3.0-or-later

// The wpa_supplicant control requests run on a socket the backend opens at any time
// (one per STATUS probe), so its number can be past FD_SETSIZE. A socketpair stands
// in for the daemon: the test queues the daemon's datagrams, then makes the request.

#include "../test_helpers/fd_floor.h"
#include "wifi_wpa_ctrl_io.h"

#include <cerrno>
#include <string>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>

#include "../catch_amalgamated.hpp"

using helix::wifi::kWpaCtrlNotSent;
using helix::wifi::wpa_ctrl_fd_attach;
using helix::wifi::wpa_ctrl_fd_pending;
using helix::wifi::wpa_ctrl_fd_request;

namespace {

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

TEST_CASE("wpa ctrl request reports a send to a closed daemon as never sent", "[wifi][2380]") {
    CtrlPair pair;
    close(pair.daemon);
    pair.daemon = -1;
    char reply[64];
    size_t len = sizeof(reply);
    CHECK(wpa_ctrl_fd_request(pair.client, "PING", 4, reply, &len, 50) == kWpaCtrlNotSent);
    CHECK(errno == ECONNREFUSED);
}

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

TEST_CASE("wpa ctrl request with no reply times out with -2", "[wifi][2283]") {
    CtrlPair pair;
    pair.daemon_sends("<3>CTRL-EVENT-SCAN-STARTED ");

    char reply[128];
    size_t len = sizeof(reply);
    CHECK(wpa_ctrl_fd_request(pair.client, "PING", 4, reply, &len, 20) == -2);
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
