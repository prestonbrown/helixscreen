// SPDX-License-Identifier: GPL-3.0-or-later

#include "../../include/netd_protocol.h"
#include "hv/base64.h"
#include "lan_sweep.h"
#include "netd_protocol.h"
#include "netd_test_server.h"
#include "platform_info.h"
#include "utils/network_validation.h"

#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <optional>
#include <poll.h>
#include <string>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <thread>
#include <unistd.h>
#include <vector>

#include "../catch_amalgamated.hpp"

using helix::connect_failure_hint;
using helix::ConnectFailureKind;
using helix::netd::Ack;
using helix::netd::LineAssembler;
using helix::netd::NetdSnapshot;
using helix::netd::ScanRow;
using helix_test::b64;
using helix_test::EnvVarGuard;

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

TEST_CASE("netd snapshot lines merge field by field", "[netd][protocol]") {
    NetdSnapshot snap;
    // Odd key case, padded values, and a reason holding '=' (split on the first).
    for (const char* line : {"MODE=WIFI", "State=CONNECTED", "signal=-47", "IP=192.168.2.51",
                             "REASON=AUTH_FAILED key=1", "PROGRESS=42", "ATTEMPT= 3 \t"}) {
        CAPTURE(line);
        REQUIRE(helix::netd::parse_snapshot_line(line, snap));
    }
    REQUIRE(snap.mode == "WIFI");
    REQUIRE(snap.state == "CONNECTED");
    REQUIRE(snap.signal == "-47");
    REQUIRE(snap.reason == "AUTH_FAILED key=1");
    REQUIRE(snap.progress == "42");
    REQUIRE(snap.attempt == "3");

    // A partial update replaces only its own field.
    REQUIRE(helix::netd::parse_snapshot_line("IP=172.16.9.8", snap));
    REQUIRE(snap.ip == "172.16.9.8");
    REQUIRE(snap.state == "CONNECTED");
    REQUIRE(snap.signal == "-47");

    // Acks, scan rows and fields from a newer daemon are not snapshot fields.
    for (const std::string& line :
         {std::string("WAT=1"), std::string("EVENT FOO"), std::string("OK"),
          std::string("ERR BUSY"), std::string("DISCONNECTED"),
          "FREQUENCY=2437 SIGNAL=-52 SECURITY=WPA-PSK NETWORK=" + b64("x")}) {
        CAPTURE(line);
        REQUIRE_FALSE(helix::netd::parse_snapshot_line(line, snap));
    }
    REQUIRE(snap.mode == "WIFI");
}

// LineAssembler

TEST_CASE("netd LineAssembler frames lines across feeds", "[netd][protocol]") {
    using Lines = std::vector<std::string>;
    LineAssembler assembler;
    REQUIRE(assembler.feed("STATE=CONN").empty());
    REQUIRE(assembler.feed("ECTED\nSIGNAL=-4") == Lines{"STATE=CONNECTED"});
    REQUIRE(assembler.feed("").empty());
    REQUIRE(assembler.feed("7\n") == Lines{"SIGNAL=-47"});
    // Several lines in one chunk, CRs stripped, empty lines skipped.
    REQUIRE(assembler.feed("MODE=OFFLINE\r\n\r\nOK\r\n\nERR BUSY\nPART") ==
            Lines{"MODE=OFFLINE", "OK", "ERR BUSY"});
    REQUIRE(assembler.feed("IAL\n") == Lines{"PARTIAL"});
    // reset() drops the carried partial.
    REQUIRE(assembler.feed("STATE=CONN").empty());
    assembler.reset();
    REQUIRE(assembler.feed("ECTED\n") == Lines{"ECTED"});
}

namespace {

struct TmpDir {
    char templ[32] = "/tmp/helix_netd_XXXXXX";
    std::string path = ::mkdtemp(templ) ? templ : "";
    ~TmpDir() {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
};

int bind_unix_socket(const std::string& path) {
    const int fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    std::strncpy(addr.sun_path, path.c_str(), sizeof(addr.sun_path) - 1);
    REQUIRE(::bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0);
    return fd;
}

} // namespace

// query_snapshot, blocking one-shot GET against a fake daemon

TEST_CASE("netd query_snapshot gives up on a socket nobody answers", "[netd][protocol]") {
    EnvVarGuard sock("HELIX_NETD_SOCKET");
    EnvVarGuard bin("HELIX_NETD_BIN");
    bin.unset();
    TmpDir dir;
    std::string path = dir.path + "/netd.sock";
    std::vector<int> fds;

    SECTION("no socket file") {
        path = dir.path + "/no-such-dir/netd.sock";
    }
    SECTION("a stale socket file left by a dead netd") {
        ::close(bind_unix_socket(path));
    }
    SECTION("a wedged listener with a full backlog") {
        // A blocking connect would park a shared HttpExecutor worker forever.
        fds.push_back(bind_unix_socket(path));
        REQUIRE(::listen(fds[0], 0) == 0);
        sockaddr_un addr{};
        addr.sun_family = AF_UNIX;
        std::strncpy(addr.sun_path, path.c_str(), sizeof(addr.sun_path) - 1);
        for (int i = 0; i < 4; ++i) {
            const int c = ::socket(AF_UNIX, SOCK_STREAM, 0);
            REQUIRE(helix::netd::set_nonblocking(c, true));
            (void)::connect(c, reinterpret_cast<sockaddr*>(&addr), sizeof(addr));
            fds.push_back(c);
        }
    }

    sock.set(path);
    const auto began = std::chrono::steady_clock::now();
    const helix::netd::QueryResult result = helix::netd::query_snapshot(200);
    const auto elapsed = std::chrono::steady_clock::now() - began;
    CHECK_FALSE(result.reached);
    CHECK(result.snapshot.mode.empty());
    CHECK(elapsed < std::chrono::milliseconds(1500)); // about twice the deadline
    for (const int c : fds) {
        ::close(c);
    }
}

TEST_CASE("netd auth failure reasons classify exactly", "[netd][protocol]") {
    REQUIRE(helix::netd::is_auth_failure_reason("WRONG_KEY"));
    REQUIRE(helix::netd::is_auth_failure_reason("AUTH_FAILED"));
    REQUIRE(helix::netd::is_auth_failure_reason("INVALID_PSK"));
    REQUIRE_FALSE(helix::netd::is_auth_failure_reason("SCAN_FAILED"));
    REQUIRE_FALSE(helix::netd::is_auth_failure_reason("BUSY"));
    REQUIRE_FALSE(helix::netd::is_auth_failure_reason(""));
}
