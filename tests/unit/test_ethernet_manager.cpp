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

TEST_CASE("EthernetManager: async get_info returns without blocking", "[network][async][slow]") {
    EthernetManager manager;

    std::mutex m;
    std::condition_variable cv;
    std::atomic<bool> fired{false};
    EthernetInfo received;
    std::thread::id caller_tid = std::this_thread::get_id();
    std::atomic<bool> fired_on_caller_synchronously{false};

    auto t0 = std::chrono::steady_clock::now();

    manager.get_info_async([&](const EthernetInfo& info) {
        // If this runs before get_info_async() returns AND on the caller
        // thread, the implementation is still synchronous — flag it.
        if (!fired.load() && std::this_thread::get_id() == caller_tid) {
            // fired is still false here — set a sentinel only if we detect
            // synchronous invocation on the caller thread during the call.
            // (We set 'fired' below, after this check, so the first time
            // through this branch indicates a synchronous in-line fire.)
            fired_on_caller_synchronously.store(true);
        }
        {
            std::lock_guard<std::mutex> lock(m);
            received = info;
            fired.store(true);
            // Notify while still holding the lock. Released first, the waiter can
            // observe the flag, return, and destroy the condition variable while
            // this thread is still inside notify_all() - destroying a condition
            // variable another thread is signalling is undefined behaviour, and
            // TSan reports it as a race on pthread_cond_destroy.
            cv.notify_all();
        }
    });

    auto elapsed_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0)
            .count();

    // The call must return quickly — the blocking probe must be off-thread.
    // 10 ms is generous; a synchronous libhv ifconfig() + sysfs read typically
    // takes noticeably longer on a wonky host and is the whole bug.
    REQUIRE(elapsed_ms < 10);

    // The callback must NOT have been invoked synchronously on the caller
    // thread before get_info_async() returned.
    REQUIRE_FALSE(fired_on_caller_synchronously.load());

    // The callback must fire eventually with a populated info struct.
    {
        std::unique_lock<std::mutex> lock(m);
        bool ok = cv.wait_for(lock, std::chrono::seconds(5), [&]() { return fired.load(); });
        REQUIRE(ok);
    }
    REQUIRE_FALSE(received.status.empty());
}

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

TEST_CASE("Ethernet link: an address on a down link is not connected", "[network][ethernet_link]") {
    // The address outlives the cable; operstate is what says the link is gone.
    CHECK_FALSE(helix::ethernet::is_link_connected(true, "down"));
    CHECK_FALSE(helix::ethernet::is_link_connected(false, "down"));
    CHECK_FALSE(helix::ethernet::is_link_connected(false, "up"));

    CHECK(helix::ethernet::is_link_connected(true, "up"));
    // Drivers that never report link state leave operstate at unknown or dormant.
    CHECK(helix::ethernet::is_link_connected(true, "unknown"));
    CHECK(helix::ethernet::is_link_connected(true, "dormant"));
    CHECK(helix::ethernet::is_link_connected(true, ""));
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
