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

using helix::netd::Ack;
using helix::netd::LineAssembler;
using helix::netd::NetdSnapshot;
using helix::netd::ScanRow;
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

TEST_CASE("netd snapshot SSID base64 round-trips UTF-8 and decodes invalid base64 to empty",
          "[netd][protocol]") {
    // CJK — multibyte UTF-8 must survive as bytes.
    const std::string cjk = "\xe7\xbd\x91\xe7\xbb\x9c\xe6\x89\x93\xe5\x8d\xb0\xe6\x9c\xba";
    NetdSnapshot snap;
    REQUIRE(helix::netd::parse_snapshot_line("SSID=" + b64(cjk), snap));
    REQUIRE(snap.ssid == cjk);

    // Emoji (4-byte UTF-8 codepoint + variation selector).
    const std::string emoji = "\xf0\x9f\x96\xa8\xef\xb8\x8f caf\xc3\xa9";
    REQUIRE(helix::netd::parse_snapshot_line("SSID=" + b64(emoji), snap));
    REQUIRE(snap.ssid == emoji);

    // Invalid base64 is a known field answered with an empty string, never an error.
    REQUIRE(helix::netd::parse_snapshot_line("SSID=!!not-base64!!", snap));
    REQUIRE(snap.ssid.empty());
    // Canonical length, but padding before the final quantum.
    REQUIRE(helix::netd::parse_snapshot_line("SSID=" + b64(cjk), snap));
    REQUIRE(helix::netd::parse_snapshot_line("SSID=QUJD=AAA", snap));
    REQUIRE(snap.ssid.empty());

    // Empty value round-trips to empty.
    REQUIRE(helix::netd::parse_snapshot_line("SSID=", snap));
    REQUIRE(snap.ssid.empty());
}

TEST_CASE("netd snapshot state reads as connected, joined or awaiting an address",
          "[netd][protocol][wifi_dhcp_pending]") {
    struct Row {
        const char* state;
        const char* progress;
        const char* ip;
        bool connected, joined, awaiting;
    };
    const Row rows[] = {
        {"", "", "", false, false, false},
        {"SCANNING", "", "", false, false, false},
        {"CONNECTING", "ASSOCIATING", "", false, false, false},
        {"CONNECTING", "ASSOCIATED", "", false, true, true},
        {"CONNECTING", "DHCP_WAIT", "", false, true, true},
        {"DHCP_WAIT", "", "", false, true, true},
        {"CONNECTED", "", "10.0.0.4", true, true, false},
        {"ONLINE", "DHCP_WAIT", "10.0.0.4", true, true, false},
        {"ONLINE", "DHCP_WAIT", "", true, true, true},
        {"RETRYING", "DHCP_WAIT", "", false, false, false},
    };
    for (const Row& row : rows) {
        CAPTURE(row.state, row.progress, row.ip);
        NetdSnapshot snap;
        snap.state = row.state;
        snap.progress = row.progress;
        snap.ip = row.ip;
        CHECK(snap.connected_state() == row.connected);
        CHECK(snap.joined_state() == row.joined);
        CHECK(snap.awaiting_address() == row.awaiting);
    }
}

// parse_ack

TEST_CASE("netd parse_ack classifies OK, ERR and everything else", "[netd][protocol]") {
    struct Row {
        const char* line;
        Ack::Kind kind;
        const char* text;
    };
    const Row rows[] = {
        {"OK", Ack::Kind::Ok, ""},
        {"OK scan started", Ack::Kind::Ok, "scan started"},
        {"ERR WRONG_KEY", Ack::Kind::Err, "WRONG_KEY"},
        {"ERR SCAN_IN_PROGRESS", Ack::Kind::Err, "SCAN_IN_PROGRESS"},
        {"OKAY", Ack::Kind::None, nullptr},
        {"OKX", Ack::Kind::None, nullptr},
        {"ERROR", Ack::Kind::None, nullptr},
        {"ERR", Ack::Kind::None, nullptr},
        {"MODE=WIFI", Ack::Kind::None, nullptr},
        {"", Ack::Kind::None, nullptr},
        {"  OK", Ack::Kind::None, nullptr},
    };
    for (const Row& row : rows) {
        CAPTURE(row.line);
        const Ack ack = helix::netd::parse_ack(row.line);
        CHECK(ack.kind == row.kind);
        if (row.text) {
            CHECK(ack.text == row.text);
        }
    }
}

// parse_scan_row

TEST_CASE("netd scan row reads its fields and ignores unknown tokens", "[netd][protocol]") {
    struct Row {
        const char* tokens;
        const char* ssid;
        int frequency, signal;
        const char* security;
        bool secured, saved;
    };
    const Row rows[] = {
        {"FREQUENCY=2437 SIGNAL=-52 SECURITY=WPA2-PSK SAVED=1", "Studio 5G", 2437, -52, "WPA2-PSK",
         true, true},
        {"FREQUENCY=5180 SIGNAL=-61 SECURITY=NONE", "Guest", 5180, -61, "NONE", false, false},
        {"FREQUENCY=2412 SIGNAL=-40 SECURITY=SAE-PSK BSSID=aa:bb:cc:dd:ee:ff SAVED=0",
         "\xe7\xbd\x91\xe7\xbb\x9c", 2412, -40, "SAE-PSK", true, false},
    };
    for (const Row& r : rows) {
        CAPTURE(r.tokens);
        const auto row =
            helix::netd::parse_scan_row(std::string(r.tokens) + " NETWORK=" + b64(r.ssid));
        REQUIRE(row.has_value());
        CHECK(row->ssid == r.ssid);
        CHECK(row->frequency_mhz == r.frequency);
        CHECK(row->signal_dbm == r.signal);
        CHECK(row->security == r.security);
        CHECK(row->secured == r.secured);
        CHECK(row->saved == r.saved);
    }
}

TEST_CASE("netd scan row rejects malformed rows", "[netd][protocol]") {
    // Missing the NETWORK= marker entirely.
    REQUIRE_FALSE(
        helix::netd::parse_scan_row("FREQUENCY=2437 SIGNAL=-52 SECURITY=WPA-PSK").has_value());
    // Non-integer FREQUENCY.
    REQUIRE_FALSE(
        helix::netd::parse_scan_row("FREQUENCY=2.4G SIGNAL=-52 NETWORK=" + b64("x")).has_value());
    // Empty FREQUENCY.
    REQUIRE_FALSE(
        helix::netd::parse_scan_row("FREQUENCY= SIGNAL=-52 NETWORK=" + b64("x")).has_value());
    // Non-integer SIGNAL.
    REQUIRE_FALSE(
        helix::netd::parse_scan_row("FREQUENCY=2437 SIGNAL=weak NETWORK=" + b64("x")).has_value());
    // Missing SIGNAL token entirely.
    REQUIRE_FALSE(helix::netd::parse_scan_row("FREQUENCY=2437 SECURITY=WPA-PSK NETWORK=" + b64("x"))
                      .has_value());
    // Empty decoded SSID (empty blob).
    REQUIRE_FALSE(helix::netd::parse_scan_row("FREQUENCY=2437 SIGNAL=-52 NETWORK=").has_value());
    // Empty decoded SSID (blob decodes to nothing — invalid base64).
    REQUIRE_FALSE(helix::netd::parse_scan_row("FREQUENCY=2437 SIGNAL=-52 NETWORK=###").has_value());
    // Does not start with FREQUENCY= (leading space, other key first).
    REQUIRE_FALSE(
        helix::netd::parse_scan_row(" SIGNAL=-52 FREQUENCY=2437 NETWORK=" + b64("x")).has_value());
    // Marker without the required leading single space ("NETWORK=" glued to a token).
    REQUIRE_FALSE(
        helix::netd::parse_scan_row("FREQUENCY=2437 SIGNAL=-52 SECURITY=NONE-NETWORK=" + b64("x"))
            .has_value());
}

// Command encoders

TEST_CASE("netd commands encode without a trailing newline", "[netd][protocol]") {
    const std::string cjk = "\xe7\xbd\x91\xe7\xbb\x9c\xf0\x9f\x96\xa8\xef\xb8\x8f";
    const std::string umlaut = "p\xc3\xa4ssw\xc3\xb6rd!";
    const std::pair<std::string, std::string> rows[] = {
        {helix::netd::encode_get(), "GET"},
        {helix::netd::encode_subscribe(), "SUBSCRIBE"},
        {helix::netd::encode_scan(), "SCAN"},
        {helix::netd::encode_cancel(), "CANCEL"},
        {helix::netd::encode_connect_wifi("Studio 5G", "hunter2"),
         "CONNECT_WIFI ssid=" + b64("Studio 5G") + " psk=" + b64("hunter2")},
        {helix::netd::encode_connect_wifi(cjk, umlaut),
         "CONNECT_WIFI ssid=" + b64(cjk) + " psk=" + b64(umlaut)},
        // An open network omits the psk token entirely.
        {helix::netd::encode_connect_wifi("CoffeeShop", ""),
         "CONNECT_WIFI ssid=" + b64("CoffeeShop")},
        // The daemon reports MISSING_SSID; the line must still be well formed.
        {helix::netd::encode_connect_wifi("", "pw"), "CONNECT_WIFI ssid= psk=" + b64("pw")},
    };
    for (const auto& row : rows) {
        CHECK(row.first == row.second);
    }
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

TEST_CASE("netd LineAssembler discards an oversized partial and recovers", "[netd][protocol]") {
    // A partial past 256 KiB is garbage: dropped, not hoarded.
    LineAssembler assembler;

    SECTION("just at the limit survives") {
        const std::string at_limit(262144, 'x');
        REQUIRE(assembler.feed(at_limit).empty());
        const auto lines = assembler.feed("\n");
        REQUIRE(lines.size() == 1);
        REQUIRE(lines[0].size() == 262144);
    }

    SECTION("over the limit is discarded and the next line still parses") {
        const std::string over_limit(262145, 'x');
        REQUIRE(assembler.feed(over_limit).empty());
        REQUIRE(assembler.feed("OK\n") == std::vector<std::string>{"OK"});
    }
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

void write_file(const std::string& path, mode_t mode) {
    std::ofstream(path) << "#!/bin/sh\n";
    REQUIRE(::chmod(path.c_str(), mode) == 0);
}

} // namespace

// socket_path / binary_path / available — per-call getenv, filesystem probe

TEST_CASE("netd paths come from the env per call and available probes them", "[netd][protocol]") {
    EnvVarGuard sock("HELIX_NETD_SOCKET");
    EnvVarGuard bin("HELIX_NETD_BIN");
    TmpDir dir;
    REQUIRE_FALSE(dir.path.empty());

    const std::string live = dir.path + "/netd.sock";
    const int fd = bind_unix_socket(live);
    REQUIRE(::listen(fd, 1) == 0);
    const std::string exe = dir.path + "/netd";
    write_file(exe, 0700);
    const std::string noexec = dir.path + "/netd-noexec";
    write_file(noexec, 0600);
    const std::string missing = dir.path + "/no-such.sock";
    const std::string def_sock = "/run/netd.sock";
    const std::string def_bin = "/opt/config/mod/.bin/exec/netd";

    struct Row {
        const char* name;
        std::optional<std::string> sock_env, bin_env;
        std::string sock_path, bin_path;
        bool available;
    };
    const Row rows[] = {
        {"both unset", std::nullopt, std::nullopt, def_sock, def_bin, false},
        {"empty values fall back", "", "", def_sock, def_bin, false},
        {"a live socket", live, std::nullopt, live, def_bin, true},
        {"no socket, default binary", missing, std::nullopt, missing, def_bin, false},
        {"an executable binary", missing, exe, missing, exe, true},
        {"a binary without the execute bit", missing, noexec, missing, noexec, false},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        row.sock_env ? sock.set(*row.sock_env) : sock.unset();
        row.bin_env ? bin.set(*row.bin_env) : bin.unset();
        CHECK(helix::netd::socket_path() == row.sock_path);
        CHECK(helix::netd::binary_path() == row.bin_path);
        CHECK(helix::netd::available() == row.available);
    }
    ::close(fd);
}

// query_snapshot — blocking one-shot GET against a fake daemon

namespace {

// Accepts one connection on `path`, reads a line, replies with the canned
// bytes, closes. Records the line the client sent so the test can assert the
// wire request was exactly "GET".
//
// Both the accept and the read are bounded: a client that never connects or
// never speaks (a stubbed or mutated query_snapshot during red/mutation runs)
// must not wedge the suite at worker.join().
struct FakeNetd {
    static constexpr int kWaitMs = 2000;

    std::string path;
    std::string reply;
    bool silent = false; // accept + read, then close without writing
    std::string received_line;
    int listen_fd = -1;

    static bool wait_readable(int fd, int timeout_ms) {
        pollfd pfd{};
        pfd.fd = fd;
        pfd.events = POLLIN;
        return ::poll(&pfd, 1, timeout_ms) > 0;
    }

    bool start() {
        listen_fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
        if (listen_fd < 0)
            return false;
        sockaddr_un addr{};
        addr.sun_family = AF_UNIX;
        if (path.size() >= sizeof(addr.sun_path))
            return false;
        std::strncpy(addr.sun_path, path.c_str(), sizeof(addr.sun_path) - 1);
        if (::bind(listen_fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0)
            return false;
        if (::listen(listen_fd, 1) != 0)
            return false;
        return true;
    }

    void serve() {
        if (!wait_readable(listen_fd, kWaitMs))
            return;
        int cfd = ::accept(listen_fd, nullptr, nullptr);
        if (cfd < 0)
            return;
        std::string buf;
        if (wait_readable(cfd, kWaitMs)) {
            char chunk[256];
            const ssize_t n = ::recv(cfd, chunk, sizeof(chunk), 0);
            if (n > 0)
                buf.append(chunk, static_cast<size_t>(n));
        }
        const size_t nl = buf.find('\n');
        received_line = nl == std::string::npos ? buf : buf.substr(0, nl);
        if (!silent && !reply.empty()) {
            // Two writes: the client must cope with the reply arriving in
            // more than one read. (Storing the results, not asserting here:
            // Catch2 assertions must stay on the main thread.)
            const size_t half = reply.size() / 2;
            [[maybe_unused]] const ssize_t n1 = ::write(cfd, reply.data(), half);
            [[maybe_unused]] const ssize_t n2 =
                ::write(cfd, reply.data() + half, reply.size() - half);
        }
        ::close(cfd);
    }

    void teardown() {
        if (listen_fd >= 0)
            ::close(listen_fd);
        ::unlink(path.c_str());
    }
};

} // namespace

TEST_CASE("netd query_snapshot parses what a live daemon answers", "[netd][protocol]") {
    const std::string ssid = "Studio 5G";
    struct Row {
        const char* name;
        std::string reply; // empty: the daemon reads, then closes without a word
        bool reached, saw_mode;
        const char* state;
    };
    const Row rows[] = {
        {"a full snapshot",
         "MODE=WIFI\nSTATE=ONLINE\nSSID=" + b64(ssid) +
             "\nSIGNAL=-47\nIP=192.168.2.51\nREASON=DONE\nPROGRESS=100\nATTEMPT=2\nOK\n",
         true, true, "ONLINE"},
        // Without a MODE value the reply decides nothing about the transport, or
        // it would blank a live kernel Ethernet row.
        {"no MODE line", "STATE=ONLINE\nOK\n", true, false, "ONLINE"},
        {"an empty MODE value", "MODE=\nSTATE=ONLINE\nOK\n", true, false, "ONLINE"},
        {"silence", "", false, false, ""},
    };
    EnvVarGuard sock("HELIX_NETD_SOCKET");
    EnvVarGuard bin("HELIX_NETD_BIN");
    bin.unset();
    for (const Row& row : rows) {
        INFO(row.name);
        TmpDir dir;
        FakeNetd server;
        server.path = dir.path + "/netd.sock";
        server.reply = row.reply;
        server.silent = row.reply.empty();
        REQUIRE(server.start());
        std::thread worker([&server] { server.serve(); });
        sock.set(server.path);
        const helix::netd::QueryResult result =
            helix::netd::query_snapshot(server.silent ? 150 : 1000);
        worker.join();
        server.teardown();

        CHECK(server.received_line == "GET");
        CHECK(result.reached == row.reached);
        CHECK(result.saw_mode == row.saw_mode);
        CHECK(result.snapshot.state == row.state);
        if (row.saw_mode) {
            CHECK(result.snapshot.mode == "WIFI");
            CHECK(result.snapshot.ssid == ssid);
            CHECK(result.snapshot.signal == "-47");
            CHECK(result.snapshot.ip == "192.168.2.51");
            CHECK(result.snapshot.reason == "DONE");
            CHECK(result.snapshot.progress == "100");
            CHECK(result.snapshot.attempt == "2");
        }
    }
}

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

// Reason classification — the vocabulary behind ack attribution between a
// pending scan and a pending join.

TEST_CASE("netd auth failure reasons classify exactly", "[netd][protocol]") {
    REQUIRE(helix::netd::is_auth_failure_reason("WRONG_KEY"));
    REQUIRE(helix::netd::is_auth_failure_reason("AUTH_FAILED"));
    REQUIRE(helix::netd::is_auth_failure_reason("INVALID_PSK"));
    REQUIRE_FALSE(helix::netd::is_auth_failure_reason("SCAN_FAILED"));
    REQUIRE_FALSE(helix::netd::is_auth_failure_reason("BUSY"));
    REQUIRE_FALSE(helix::netd::is_auth_failure_reason(""));
}
