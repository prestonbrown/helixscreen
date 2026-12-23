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

TEST_CASE("Network validation: ports", "[validation][network][port]") {
    for (const char* good : {"1", "80", "7125", "65535", " 80", "80 ", "  7125  ", "\t443\t"}) {
        CAPTURE(good);
        CHECK(is_valid_port(good));
    }
    for (const char* bad :
         {"", "0", "65536", "99999", "-1", "abc", "12.34", "80a", "   ", " 0", " 65536 "}) {
        CAPTURE(bad);
        CHECK_FALSE(is_valid_port(bad));
    }
}

// Connection test failure classification

#include <cerrno>
#include <string>
#include <vector>

using helix::classify_connect_failure;
using helix::connect_failure_hint;
using helix::ConnectFailureKind;
using helix::moonraker_ports_to_try;
using helix::PortOrigin;

TEST_CASE("Connect failure: errors classify by what the user should check",
          "[validation][network][connect_failure]") {
    using K = ConnectFailureKind;
    struct Row {
        int io_error, pending;
        K kind;
    };
    const Row rows[] = {
        {ETIMEDOUT, 0, K::Timeout},
        {EHOSTUNREACH, 0, K::Timeout},
        {ENETUNREACH, 0, K::Timeout},
        {ECONNREFUSED, 0, K::Refused},
        {0, 0, K::Unknown},
        {ECONNRESET, 0, K::Unknown},
        // ENOTCONN, and the BSDs' EINVAL (getpeername() after a failed connect on
        // macOS), defer to the socket's pending error; a decisive error stands.
        {ENOTCONN, ECONNREFUSED, K::Refused},
        {ENOTCONN, EHOSTUNREACH, K::Timeout},
        {ENOTCONN, 0, K::Unknown},
        {EINVAL, ECONNREFUSED, K::Refused},
        {EINVAL, ETIMEDOUT, K::Timeout},
        {EINVAL, 0, K::Unknown},
        {ETIMEDOUT, ECONNREFUSED, K::Timeout},
    };
    for (const Row& row : rows) {
        CAPTURE(row.io_error, row.pending);
        CHECK(classify_connect_failure(row.io_error, row.pending) == row.kind);
    }
    CHECK(helix::connect_failure_reads_socket_error(ENOTCONN));
    CHECK(helix::connect_failure_reads_socket_error(EINVAL));
    CHECK_FALSE(helix::connect_failure_reads_socket_error(ETIMEDOUT));
    CHECK_FALSE(helix::connect_failure_reads_socket_error(0));
}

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

TEST_CASE("Moonraker ports: which ports a connection test tries",
          "[validation][network][port_fallback]") {
    using V = std::vector<int>;
    using O = PortOrigin;
    struct Row {
        const char* text;
        O origin;
        V ports;
    };
    const Row rows[] = {
        {"7125", O::FilledIn, V{7125, 80}}, // the untouched default falls back
        {" 7125 ", O::FilledIn, V{7125, 80}},
        {"", O::FilledIn, V{7125, 80}}, // an empty field is auto-filled
        {"", O::Typed, V{7125, 80}},
        {"", O::Discovered, V{7125, 80}},
        {"7125", O::Typed, V{7125}}, // a typed, saved or discovered port is tried alone
        {"80", O::Typed, V{80}},
        {"80", O::FilledIn, V{80}},
        {"7126", O::FilledIn, V{7126}},
        {"7125", O::Discovered, V{7125}},
        {"80", O::Discovered, V{80}},
        {"0", O::FilledIn, V{}},
        {"70000", O::Typed, V{}},
        {"abc", O::FilledIn, V{}},
    };
    for (const Row& row : rows) {
        CAPTURE(row.text, static_cast<int>(row.origin));
        CHECK(moonraker_ports_to_try(row.text, row.origin) == row.ports);
    }
}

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
