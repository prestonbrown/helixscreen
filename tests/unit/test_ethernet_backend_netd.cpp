// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * EthernetBackendNetd unit tests — the backend driven directly (not through
 * EthernetBackend::create(), which a later phase wires) against a fake netd
 * daemon (netd_test_server.h) repointed via HELIX_NETD_SOCKET, plus a fake
 * sysfs tree injected through the constructor's root argument.
 *
 * get_info() is a synchronous one-shot query, so every case that needs a
 * daemon reply runs it on a worker thread and pushes the reply from this one
 * while the query blocks in its read. Assertions are exact values (ip string,
 * interface name, mac bytes, status text) wherever the feature produces a
 * value, so a mutation anywhere in the mapping shows up red here.
 */

#include "../../include/ethernet_backend_netd.h"
#include "netd_test_server.h"

#include <array>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <string>
#include <thread>
#include <unistd.h>
#include <vector>

#include "../catch_amalgamated.hpp"

// Subject TU is Linux-only (ethernet_backend_netd.cpp guards __APPLE__ too).
#if !defined(__ANDROID__) && !defined(__APPLE__)

namespace {
namespace fs = std::filesystem;
} // namespace

// Shared netd test helpers (wait_until et al) live in netd_test_server.h.
using helix_test::wait_until;

// ============================================================================
// Fixture: fake sysfs tree (eth0 with an address file, plus lo/wlan0 the
// scan must skip) + fake daemon + repointed env.
// ============================================================================
class EthernetNetdFixture {
  public:
    EthernetNetdFixture() {
        char dir_template[] = "/tmp/helix_netd_eth_XXXXXX";
        char* dir = ::mkdtemp(dir_template);
        REQUIRE(dir != nullptr);
        dir_ = dir;

        const std::string net = dir_ + "/sys/class/net";
        fs::create_directories(net + "/eth0");
        fs::create_directories(net + "/lo");
        fs::create_directories(net + "/wlan0");

        sock_env_.set(dir_ + "/netd.sock");
        bin_env_.unset();

        server_ = std::make_unique<helix_test::NetdFakeServer>();
        REQUIRE(server_->start(dir_ + "/netd.sock"));

        // Host-independent kernel state: identity only until a case flips
        // kernel_connected/kernel_ip for the fallback scenarios.
        backend_ = std::make_unique<EthernetBackendNetd>(dir_ + "/sys", [this] {
            EthernetInfo kernel;
            kernel.interface = "eth0";
            kernel.mac_address = "aa:bb:cc:12:34:56";
            kernel.connected = kernel_connected;
            kernel.ip_address = kernel_connected ? kernel_ip : "";
            kernel.status = kernel_connected ? "Connected" : "No cable";
            return kernel;
        });
    }

    ~EthernetNetdFixture() {
        backend_.reset();
        server_.reset(); // closes clients, unlinks the socket
        std::error_code ec;
        fs::remove_all(dir_, ec);
    }

    /// Run get_info() on a worker thread (it blocks on the daemon), wait for
    /// its GET to be recorded, push the reply lines, join, and return the
    /// info it produced. join() happens BEFORE the failure assertion so a
    /// red run can never destroy a joinable thread.
    EthernetInfo query_with_reply(const std::vector<std::string>& lines) {
        const size_t baseline = server_->recorded_line_count();
        EthernetInfo info;
        std::thread caller([this, &info] { info = backend_->get_info(); });
        const bool spoke = wait_until([&] { return server_->recorded_line_count() > baseline; });
        if (spoke) {
            for (const std::string& line : lines)
                server_->push_line(line);
            server_->push_line("OK"); // the ack ends the client's read
        }
        caller.join();
        REQUIRE(spoke);
        return info;
    }

    helix_test::EnvVarGuard sock_env_{"HELIX_NETD_SOCKET"};
    helix_test::EnvVarGuard bin_env_{"HELIX_NETD_BIN"};
    std::unique_ptr<helix_test::NetdFakeServer> server_;
    std::unique_ptr<EthernetBackendNetd> backend_;
    /// Kernel-stub state for the fallback cases (captured by the stub above).
    bool kernel_connected = false;
    std::string kernel_ip = "172.16.0.9";

  private:
    std::string dir_;
};

// ============================================================================
// 1. MODE=ETHERNET STATE=ONLINE with an address => fully connected info,
//    with the interface and MAC resolved from the fake sysfs tree.
// ============================================================================
TEST_CASE_METHOD(EthernetNetdFixture, "netd ethernet online snapshot maps to connected info",
                 "[netd][ethernet]") {
    const EthernetInfo info = query_with_reply({"MODE=ETHERNET", "STATE=ONLINE", "IP=10.0.0.5"});

    REQUIRE(info.connected);
    REQUIRE(info.ip_address == "10.0.0.5");
    REQUIRE(info.interface == "eth0");                // identity from the kernel reader
    REQUIRE(info.mac_address == "aa:bb:cc:12:34:56"); // (connected-first preference)
    REQUIRE(info.status == "Connected");
}

// ============================================================================
// 2. STATE=CONNECTED counts as connected too — connected_state() covers both
//    carrying states, not just ONLINE.
// ============================================================================
TEST_CASE_METHOD(EthernetNetdFixture, "netd ethernet STATE=CONNECTED counts as connected too",
                 "[netd][ethernet]") {
    const EthernetInfo info =
        query_with_reply({"MODE=ETHERNET", "STATE=CONNECTED", "IP=192.168.2.7"});

    REQUIRE(info.connected);
    REQUIRE(info.ip_address == "192.168.2.7");
    REQUIRE(info.status == "Connected");
}

// ============================================================================
// 3. Ethernet mode still waiting for DHCP: disconnected, status names the wait.
// ============================================================================
TEST_CASE_METHOD(EthernetNetdFixture, "netd ethernet DHCP_WAIT reports the wait",
                 "[netd][ethernet]") {
    const EthernetInfo info = query_with_reply({"MODE=ETHERNET", "STATE=DHCP_WAIT", "IP="});

    REQUIRE_FALSE(info.connected);
    REQUIRE(info.ip_address.empty());
    REQUIRE(info.status == "Waiting for address");
}

// ============================================================================
// 4. NO_CARRIER: cable out / link down.
// ============================================================================
TEST_CASE_METHOD(EthernetNetdFixture, "netd ethernet NO_CARRIER reports no carrier",
                 "[netd][ethernet]") {
    const EthernetInfo info = query_with_reply({"MODE=ETHERNET", "STATE=NO_CARRIER"});

    REQUIRE_FALSE(info.connected);
    REQUIRE(info.ip_address.empty());
    REQUIRE(info.status == "No carrier");
}

// ============================================================================
// 5. A carrying state with no address yet is NOT connected.
// ============================================================================
TEST_CASE_METHOD(EthernetNetdFixture, "netd ethernet online without an address is not connected",
                 "[netd][ethernet]") {
    const EthernetInfo info = query_with_reply({"MODE=ETHERNET", "STATE=ONLINE"});

    REQUIRE_FALSE(info.connected);
    REQUIRE(info.ip_address.empty());
    REQUIRE(info.status == "No address yet");
}

// ============================================================================
// 6. WiFi is the active transport: the ethernet row must stay disconnected
//    even though the daemon reports a live connection.
// ============================================================================
TEST_CASE_METHOD(EthernetNetdFixture, "netd wifi-active snapshot keeps ethernet disconnected",
                 "[netd][ethernet]") {
    const EthernetInfo info = query_with_reply({"MODE=WIFI", "STATE=CONNECTED", "IP=10.0.0.4"});

    REQUIRE_FALSE(info.connected);
    REQUIRE(info.ip_address.empty());
    REQUIRE(info.status == "WiFi is the active connection");
}

// ============================================================================
// 7. Daemon unreachable: disconnected with the daemon named in the status,
//    while has_interface() stays true from sysfs — visibility must not flap
//    when the daemon restarts.
// ============================================================================
TEST_CASE_METHOD(EthernetNetdFixture, "netd unreachable daemon leaves sysfs detection intact",
                 "[netd][ethernet]") {
    // Repoint inside the case; the guard restores the fake server's path.
    helix_test::EnvVarGuard dead("HELIX_NETD_SOCKET");
    // FIXED_TMP_OK: read-only input: nothing listens at this socket
    dead.set("/tmp/helix_netd_eth_no_such_dir/netd.sock");

    const EthernetInfo info = backend_->get_info(); // connect fails instantly

    REQUIRE_FALSE(info.connected);
    REQUIRE(info.ip_address.empty());
    // Daemon gone, kernel disconnected: the kernel reading is the answer, so
    // its status (not a generic "daemon unavailable") is what the row keeps.
    // The daemon-unavailable wording surfaces in the kernel-connected case.
    REQUIRE(info.status == "No cable");
    REQUIRE(backend_->has_interface());
}

// ============================================================================
// 4b. Daemon unreachable while the KERNEL still carries a live address: the
//     kernel reading is the answer — a daemon death mid-session must not
//     blank a row whose address is still up.
// ============================================================================
TEST_CASE_METHOD(EthernetNetdFixture, "netd dead daemon falls back to kernel truth",
                 "[netd][ethernet]") {
    kernel_connected = true; // the stub's kernel state, injected at construction
    // FIXED_TMP_OK: read-only input: nothing listens at this socket
    sock_env_.set("/tmp/helix_netd_no_such_daemon/netd.sock");

    const EthernetInfo info = backend_->get_info();
    REQUIRE(info.connected);
    REQUIRE(info.ip_address == kernel_ip);
    REQUIRE(info.interface == "eth0");
    REQUIRE(info.status == "Connected (daemon unavailable)");
}

// ============================================================================
// 4c. A reachable daemon whose reply carries no MODE= line (an ERR verdict):
//     the answer decides nothing about which transport owns the link, so the
//     kernel reading of a live eth0 must stand — not be blanked by treating
//     the mode-less snapshot as authoritative.
// ============================================================================
TEST_CASE_METHOD(EthernetNetdFixture, "netd err-only reply keeps the kernel ethernet reading",
                 "[netd][ethernet]") {
    kernel_connected = true; // the stub's kernel state, injected at construction

    const EthernetInfo info = query_with_reply({"ERR"});

    REQUIRE(info.connected);
    REQUIRE(info.ip_address == kernel_ip);
    REQUIRE(info.interface == "eth0");
    REQUIRE(info.mac_address == "aa:bb:cc:12:34:56");
    REQUIRE(info.status == "Connected (daemon unavailable)");
}

// ============================================================================
// 8. One-shot contract: every get_info() is its own connection carrying
//    exactly one GET — no SUBSCRIBE, nothing persistent.
// ============================================================================
TEST_CASE_METHOD(EthernetNetdFixture,
                 "netd ethernet get_info is one connection and one GET per call",
                 "[netd][ethernet]") {
    // Three concurrent calls, every reply held until all three connections
    // exist, so connection_count() can observe them simultaneously.
    std::array<EthernetInfo, 3> infos{};
    std::vector<std::thread> callers;
    callers.reserve(infos.size());
    for (size_t i = 0; i < infos.size(); ++i)
        callers.emplace_back([this, &infos, i] { infos[i] = backend_->get_info(); });

    const bool all_spoke = wait_until([&] { return server_->recorded_line_count() >= 3; });
    if (all_spoke) {
        REQUIRE(server_->connection_count() == 3);

        for (const char* line : {"MODE=ETHERNET", "STATE=ONLINE", "IP=10.0.0.9"})
            server_->push_line(line);
        server_->push_line("OK");
    }
    // Join BEFORE any failure assertion: a red run must never unwind past a
    // joinable thread (std::thread's destructor terminates the process).
    for (auto& caller : callers)
        caller.join();
    REQUIRE(all_spoke);

    REQUIRE(server_->recorded_line_count() == 3);
    for (const std::string& line : server_->recorded_lines())
        REQUIRE(line == "GET");

    for (const EthernetInfo& info : infos) {
        REQUIRE(info.connected);
        REQUIRE(info.ip_address == "10.0.0.9");
    }
}

// ============================================================================
// 9. has_interface is pure sysfs classification: lo + wlan0 is not ethernet.
//    No daemon involved — a bare test case with its own tree.
// ============================================================================
TEST_CASE("netd ethernet has_interface is false with only lo and wlan0", "[netd][ethernet]") {
    char dir_template[] = "/tmp/helix_netd_eth_none_XXXXXX";
    char* dir = ::mkdtemp(dir_template);
    REQUIRE(dir != nullptr);
    const std::string root(dir);

    fs::create_directories(root + "/class/net/lo");
    fs::create_directories(root + "/class/net/wlan0");

    EthernetBackendNetd backend(root);
    REQUIRE_FALSE(backend.has_interface());

    std::error_code ec;
    fs::remove_all(root, ec);
}

// ============================================================================
// 10. Name classification edges: an unrecognized-but-ethernet naming scheme
//     (end0, RK3588 boards) counts; virtual bridges and veth pairs never do.
// ============================================================================
TEST_CASE("netd ethernet has_interface accepts end0 and rejects virtual bridges",
          "[netd][ethernet]") {
    char keep_template[] = "/tmp/helix_netd_eth_end0_XXXXXX";
    char* keep = ::mkdtemp(keep_template);
    REQUIRE(keep != nullptr);
    fs::create_directories(std::string(keep) + "/class/net/end0");
    EthernetBackendNetd rockchip(keep);
    REQUIRE(rockchip.has_interface());

    char skip_template[] = "/tmp/helix_netd_eth_virt_XXXXXX";
    char* skip = ::mkdtemp(skip_template);
    REQUIRE(skip != nullptr);
    fs::create_directories(std::string(skip) + "/class/net/docker0");
    fs::create_directories(std::string(skip) + "/class/net/br-lan");
    fs::create_directories(std::string(skip) + "/class/net/veth0");
    EthernetBackendNetd virtual_only(skip);
    REQUIRE_FALSE(virtual_only.has_interface());

    std::error_code ec;
    fs::remove_all(keep, ec);
    fs::remove_all(skip, ec);
}

// ============================================================================
// Factory selection: with the daemon's socket present (the fixture's
// HELIX_NETD_SOCKET), EthernetBackend::create() returns the netd backend,
// proven behaviorally — the returned backend GETs the fake daemon and maps
// the snapshot. Assertions are host-independent (the factory reads the real
// /sys, whose interface names vary by CI machine).
// ============================================================================
TEST_CASE_METHOD(EthernetNetdFixture, "netd ethernet factory selects the netd backend",
                 "[netd][ethernet]") {
    std::unique_ptr<EthernetBackend> selected = EthernetBackend::create();
    REQUIRE(selected != nullptr);

    EthernetInfo info;
    // Baseline before the worker starts: it sends its GET as soon as it runs,
    // and a baseline read after that already counts the line the predicate is
    // waiting for, so the wait can never be satisfied.
    const size_t baseline = server_->recorded_line_count();
    std::thread caller([&selected, &info] { info = selected->get_info(); });
    const bool spoke = wait_until([&] { return server_->recorded_line_count() > baseline; });
    if (spoke) {
        server_->push_line("MODE=ETHERNET");
        server_->push_line("STATE=ONLINE");
        server_->push_line("IP=10.0.0.7");
        server_->push_line("OK");
    }
    caller.join();
    REQUIRE(spoke);
    REQUIRE(info.connected);
    REQUIRE(info.ip_address == "10.0.0.7");
}

// ============================================================================
// The default kernel reader is built ONCE per backend, not once per poll.
//
// ~EthernetBackendLinux writes an unconditional line to stderr (it can run
// during static teardown, when spdlog may already be gone, so it cannot use a
// level and no verbosity flag can silence it). A reader constructed inside
// get_info() therefore printed that line on every ethernet refresh. Counting
// the line is also the only externally visible evidence of how many readers
// were built, so this case captures stderr around the whole lifetime:
// three polls plus the backend's own destruction must produce exactly one.
//
// Deliberately NOT the fixture: this needs the constructor's own default
// reader, which the fixture replaces with a host-independent stub.
// ============================================================================
namespace {

/// Redirects stderr into a temp file for the object's lifetime. RAII rather
/// than a scoped helper function so a failed assertion inside the measured
/// block still restores the real stderr.
class StderrCapture {
  public:
    StderrCapture() {
        std::strncpy(path_, "/tmp/helix_eth_stderr_XXXXXX", sizeof(path_) - 1);
        fd_ = ::mkstemp(path_);
        if (fd_ < 0)
            return;
        std::fflush(stderr);
        saved_ = ::dup(STDERR_FILENO);
        if (saved_ >= 0)
            ::dup2(fd_, STDERR_FILENO);
    }
    ~StderrCapture() {
        restore();
        if (fd_ >= 0)
            ::close(fd_);
        ::unlink(path_);
    }
    StderrCapture(const StderrCapture&) = delete;
    StderrCapture& operator=(const StderrCapture&) = delete;

    /// Everything written to stderr since construction. Restores the real
    /// stderr first, so assertions on the result print where they should.
    std::string text() {
        restore();
        std::string out;
        if (fd_ < 0)
            return out;
        ::lseek(fd_, 0, SEEK_SET);
        char buffer[4096];
        ssize_t n = 0;
        while ((n = ::read(fd_, buffer, sizeof(buffer))) > 0)
            out.append(buffer, static_cast<size_t>(n));
        return out;
    }

  private:
    void restore() {
        if (saved_ < 0)
            return;
        std::fflush(stderr);
        ::dup2(saved_, STDERR_FILENO);
        ::close(saved_);
        saved_ = -1;
    }
    char path_[64]{};
    int fd_ = -1;
    int saved_ = -1;
};

size_t count_occurrences(const std::string& haystack, const std::string& needle) {
    size_t count = 0;
    for (size_t pos = haystack.find(needle); pos != std::string::npos;
         pos = haystack.find(needle, pos + needle.size()))
        ++count;
    return count;
}

} // namespace

TEST_CASE("netd ethernet builds one kernel reader, not one per poll", "[netd][ethernet]") {
    // Point the daemon query at a path that does not exist: connect fails
    // immediately instead of waiting out a read timeout. The daemon half is
    // not what this case measures — the kernel reader is.
    helix_test::EnvVarGuard sock_env{"HELIX_NETD_SOCKET"};
    const std::string absent = "/tmp/helix_netd_absent_" + std::to_string(::getpid()) + ".sock";
    ::unlink(absent.c_str());
    sock_env.set(absent);

    StderrCapture capture;
    {
        // Default kernel_state: the constructor picks the real reader.
        EthernetBackendNetd backend;
        for (int poll = 0; poll < 3; ++poll)
            (void)backend.get_info();
    }
    const std::string log = capture.text();

    // One reader, destroyed once with the backend. A reader built per call
    // wrote this line three times instead — once per get_info().
    REQUIRE(count_occurrences(log, "[EthernetLinux] Linux backend destroyed") == 1);
}

#endif // !__ANDROID__ && !__APPLE__
