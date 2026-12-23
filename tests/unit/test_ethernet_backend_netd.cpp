// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// EthernetBackendNetd against a fake netd daemon and a fake sysfs tree. get_info() blocks on the
// daemon, so a case needing a reply runs it on a worker thread.

#include "../../include/ethernet_backend_netd.h"
#include "netd_test_server.h"

#include <cstdlib>
#include <filesystem>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "../catch_amalgamated.hpp"

// Subject TU is Linux-only (ethernet_backend_netd.cpp guards __APPLE__ too).
#if !defined(__ANDROID__) && !defined(__APPLE__)

namespace {
namespace fs = std::filesystem;
} // namespace

using helix_test::wait_until;

// Fixture: fake sysfs tree (eth0 with an address file, plus lo/wlan0 the
// scan must skip) + fake daemon + repointed env.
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

TEST_CASE_METHOD(EthernetNetdFixture, "netd daemon reply maps to connected, address and status",
                 "[netd][ethernet]") {
    struct Row {
        std::vector<std::string> reply;
        bool connected;
        const char* ip;
        const char* status;
    };
    const Row rows[] = {
        {{"MODE=ETHERNET", "STATE=ONLINE", "IP=10.0.0.5"}, true, "10.0.0.5", "Connected"},
        {{"MODE=ETHERNET", "STATE=CONNECTED", "IP=192.168.2.7"}, true, "192.168.2.7", "Connected"},
        {{"MODE=ETHERNET", "STATE=DHCP_WAIT", "IP="}, false, "", "Waiting for address"},
        {{"MODE=ETHERNET", "STATE=NO_CARRIER"}, false, "", "No carrier"},
        {{"MODE=ETHERNET", "STATE=ONLINE"}, false, "", "No address yet"},
        // WiFi owns the link, so the Ethernet row stays down.
        {{"MODE=WIFI", "STATE=CONNECTED", "IP=10.0.0.4"},
         false,
         "",
         "WiFi is the active connection"},
    };
    for (const Row& row : rows) {
        INFO(row.status << " " << row.reply.back());
        const EthernetInfo info = query_with_reply(row.reply);
        CHECK(info.connected == row.connected);
        CHECK(info.ip_address == row.ip);
        CHECK(info.status == row.status);
        // Identity comes from the kernel reader.
        CHECK(info.interface == "eth0");
        CHECK(info.mac_address == "aa:bb:cc:12:34:56");
    }
}

TEST_CASE_METHOD(EthernetNetdFixture, "netd dead daemon falls back to kernel truth",
                 "[netd][ethernet]") {
    // FIXED_TMP_OK: read-only input: nothing listens at this socket
    sock_env_.set("/tmp/helix_netd_no_such_daemon/netd.sock");

    for (const bool linked : {false, true}) {
        CAPTURE(linked);
        kernel_connected = linked;
        const EthernetInfo info = backend_->get_info();
        CHECK(info.connected == linked);
        CHECK(info.ip_address == (linked ? kernel_ip : ""));
        CHECK(info.interface == "eth0");
        CHECK(info.status == (linked ? "Connected (daemon unavailable)" : "No cable"));
        // The row must not vanish while the daemon restarts.
        CHECK(backend_->has_interface());
    }
}

// A reply with no MODE= line (an ERR verdict) decides nothing about which transport owns the
// link, so the kernel reading stands.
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

TEST_CASE("netd ethernet has_interface classifies interface names", "[netd][ethernet]") {
    struct Row {
        std::vector<const char*> names;
        bool wired;
    };
    const Row rows[] = {
        {{"lo", "wlan0"}, false},
        {{"end0"}, true}, // RK3588 naming
        {{"docker0", "br-lan", "veth0"}, false},
    };
    for (const Row& row : rows) {
        CAPTURE(row.names.front());
        char dir_template[] = "/tmp/helix_netd_names_XXXXXX";
        char* dir = ::mkdtemp(dir_template);
        REQUIRE(dir != nullptr);
        const std::string root(dir);
        for (const char* name : row.names) {
            fs::create_directories(root + "/class/net/" + name);
        }
        EthernetBackendNetd backend(root);
        CHECK(backend.has_interface() == row.wired);
        std::error_code ec;
        fs::remove_all(root, ec);
    }
}

// Assertions are host-independent: the factory reads the real /sys.
TEST_CASE_METHOD(EthernetNetdFixture, "netd ethernet factory selects the netd backend",
                 "[netd][ethernet]") {
    std::unique_ptr<EthernetBackend> selected = EthernetBackend::create();
    REQUIRE(selected != nullptr);

    EthernetInfo info;
    // Read before the worker starts, or the baseline can already count its GET.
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

#endif // !__ANDROID__ && !__APPLE__
