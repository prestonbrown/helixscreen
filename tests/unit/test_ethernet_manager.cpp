// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../lvgl_test_fixture.h"
#include "core/update_queue.h"
#include "ethernet_backend.h"
#include "ethernet_backend_mock.h"
#include "ethernet_manager.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <thread>

#include "../catch_amalgamated.hpp"

// The worker holds the backend by shared_ptr, so it outlives a manager destroyed mid-probe.
TEST_CASE("EthernetManager: destroying manager during in-flight async probe is safe",
          "[network][async][slow]") {
    std::atomic<bool> fired{false};
    EthernetInfo received;

    {
        EthernetManager manager;
        manager.get_info_async([&](const EthernetInfo& info) {
            received = info;
            fired.store(true);
        });
        // Immediately destroy the manager while the worker is (likely) still
        // inside backend->get_info(). If the backend were a raw pointer
        // captured from unique_ptr, this would trigger use-after-free.
    }

    // Give the detached worker up to 5 s to finish probing and invoke the
    // callback. If the use-after-free is reintroduced, this process typically
    // dies with SIGSEGV well before the timeout and the test fails hard.
    for (int i = 0; i < 500 && !fired.load(); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }

    REQUIRE(fired.load());
    REQUIRE_FALSE(received.status.empty());
}

TEST_CASE("Ethernet selection reports the interface that carries traffic",
          "[network][ethernet_link]") {
    struct Row {
        const char* name;
        std::vector<helix::ethernet::InterfaceState> listed;
        const char* port;
        bool connected;
        const char* status;
        const char* ip;
    };
    const Row rows[] = {
        {"no interfaces", {}, "", false, "No Ethernet interface", ""},
        {"unplugged port keeps no address",
         {{"eth0", "192.168.1.50", "aa:bb:cc:dd:ee:ff", "down"}},
         "eth0",
         false,
         "No cable",
         ""},
        {"unknown state with an address",
         {{"eth0", "192.168.1.50", "", "unknown"}},
         "eth0",
         true,
         "Connected",
         "192.168.1.50"},
        {"live port over an earlier unplugged one",
         {{"eth0", "192.168.1.50", "", "down"}, {"eth1", "10.0.0.7", "", "unknown"}},
         "eth1",
         true,
         "Connected",
         "10.0.0.7"},
        {"up port over an earlier unknown one",
         {{"eth0", "192.168.1.50", "", "unknown"}, {"eth1", "10.0.0.7", "", "up"}},
         "eth1",
         true,
         "Connected",
         "10.0.0.7"},
        {"no address", {{"eth0", "", "", "up"}}, "eth0", false, "No connection", ""},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        const EthernetInfo info = helix::ethernet::select_interface(row.listed);
        CHECK(info.interface == row.port);
        CHECK(info.connected == row.connected);
        CHECK(info.status == row.status);
        CHECK(info.ip_address == row.ip);
        if (!row.listed.empty()) {
            CHECK(info.mac_address == row.listed.front().mac);
        }
    }
}

// Link observers (#1976)

TEST_CASE_METHOD(LVGLTestFixture, "EthernetManager tells link observers about a cable change",
                 "[network][ethernet_link][1976]") {
    auto eth = std::make_shared<EthernetBackendMock>();
    EthernetManager mgr(eth);
    helix::AsyncLifetimeGuard owner;

    int calls = 0;
    mgr.add_link_observer(owner.token(), [&calls]() { ++calls; });
    REQUIRE(mgr.watching_link());
    auto check = [&]() {
        mgr.check_link();
        helix::ui::UpdateQueue::instance().drain();
    };

    // No change, no call.
    check();
    CHECK(calls == 0);

    eth->set_connected_state(false);
    check();
    CHECK(calls == 1);

    // Setting the same state again is not a change.
    eth->set_connected_state(false);
    check();
    CHECK(calls == 1);

    eth->set_connected_state(true);
    check();
    CHECK(calls == 2);

    // Once the observer expires it is not called, and the watch stops.
    owner.invalidate();
    eth->set_connected_state(false);
    check();
    CHECK(calls == 2);
    CHECK_FALSE(mgr.watching_link());
}
