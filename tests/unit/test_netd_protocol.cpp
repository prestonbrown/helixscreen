// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../../include/netd_protocol.h"
#include "hv/base64.h"
#include "netd_test_server.h"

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

using helix::netd::LineAssembler;
using helix::netd::NetdSnapshot;
using helix_test::b64;
using helix_test::EnvVarGuard;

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

// query_snapshot — blocking one-shot GET against a fake daemon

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
