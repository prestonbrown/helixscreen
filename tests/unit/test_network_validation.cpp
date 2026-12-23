// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#include "lan_sweep.h"
#include "platform_info.h"
#include "utils/network_validation.h"

#include "../catch_amalgamated.hpp"

TEST_CASE("Network validation: addresses and hostnames", "[validation][network][ip]") {
    for (const char* good :
         {"192.168.1.1", "10.0.0.1", "127.0.0.1", "255.255.255.255", "0.0.0.0", "printer",
          "printer.local", "my-printer", "my_printer", "PRINTER123", "voron-2.4",
          "192.168.1.1a", // a hostname that looks like an IP
          " 192.168.1.1", "192.168.1.1 ", "  printer.local  ", "\t127.0.0.1\t"}) {
        CAPTURE(good);
        CHECK(is_valid_ip_or_hostname(good));
    }
    for (const char* bad :
         {"999.1.1.1", "192.168.1.256", "192.168.1", "192.168.1.1.1", "192.168..1", "192.168.1.",
          ".192.168.1.1", "", "-printer", "!invalid", "print@r", "print er", "  "}) {
        CAPTURE(bad);
        CHECK_FALSE(is_valid_ip_or_hostname(bad));
    }
}

// Connection test failure classification

#include <cerrno>
#include <string>
#include <vector>

using helix::connect_failure_hint;
using helix::ConnectFailureKind;

TEST_CASE("Connect failure: each kind gets its own hint, unless access was denied",
          "[validation][network][connect_failure]") {
    const std::string timeout_desktop =
        connect_failure_hint(ConnectFailureKind::Timeout, false, false);
    const std::string timeout_android =
        connect_failure_hint(ConnectFailureKind::Timeout, true, false);
    const std::string refused = connect_failure_hint(ConnectFailureKind::Refused, false, false);
    const std::string unknown = connect_failure_hint(ConnectFailureKind::Unknown, false, false);

    CHECK(timeout_android.find("mobile data") != std::string::npos);
    CHECK(timeout_desktop.find("mobile data") == std::string::npos);
    CHECK(timeout_desktop.find("IP address") != std::string::npos);
    CHECK(refused.find("port") != std::string::npos);
    CHECK(refused == connect_failure_hint(ConnectFailureKind::Refused, true, false));
    CHECK(unknown == "Connection failed. Check IP/port and try again.");
    CHECK(unknown == connect_failure_hint(ConnectFailureKind::Unknown, true, false));

    CHECK(timeout_desktop != refused);
    CHECK(timeout_desktop != unknown);
    CHECK(refused != unknown);

    // A denied local network is the cause, unless a reached host refused the port.
    const std::string denied = connect_failure_hint(ConnectFailureKind::Timeout, true, true);
    CHECK(denied.find("Local network access") != std::string::npos);
    CHECK(connect_failure_hint(ConnectFailureKind::Unknown, true, true) == denied);
    // A refused port came from a host that was reached, so the permission is not the cause.
    CHECK(connect_failure_hint(ConnectFailureKind::Refused, true, true) ==
          connect_failure_hint(ConnectFailureKind::Refused, true, false));
    CHECK(connect_failure_hint(ConnectFailureKind::Timeout, true, false) != denied);
}

// Which ports a connection test tries

TEST_CASE("Connect failure: the status names the ports a test tried",
          "[validation][network][connect_failure][port_fallback]") {
    const std::string hint = connect_failure_hint(ConnectFailureKind::Refused, false, false);
    CHECK(helix::connect_failure_status(ConnectFailureKind::Refused, {7125}).find("Tried") ==
          std::string::npos);
    CHECK(helix::connect_failure_status(ConnectFailureKind::Refused, {7125, 80}) ==
          hint + " Tried ports 7125 and 80.");
    CHECK(helix::connect_failure_status(ConnectFailureKind::Refused, {7125, 8080, 80}) ==
          hint + " Tried ports 7125, 8080 and 80.");
}

TEST_CASE("Connect failure: the status names a denied local network the platform reports",
          "[validation][network][connect_failure]") {
    struct Restore {
        ~Restore() {
            helix::set_local_network_access_denied(false);
        }
    } restore;
    const std::string reachable =
        helix::connect_failure_status(ConnectFailureKind::Timeout, {7125});

    helix::set_local_network_access_denied(true);
    const std::string denied = helix::connect_failure_status(ConnectFailureKind::Timeout, {7125});
    CHECK(denied != reachable);
    CHECK(denied == connect_failure_hint(ConnectFailureKind::Timeout, false, true));
}
