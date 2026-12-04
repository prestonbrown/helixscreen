// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_moonraker_manager_shutdown.cpp
 * @brief MoonrakerManager::shutdown() never waits without a bound on the client's callbacks.
 */

#include "../test_helpers/moonraker_client_test_access.h"
#include "../test_helpers/moonraker_manager_test_access.h"
#include "moonraker_client.h"
#include "moonraker_manager.h"

#include <chrono>
#include <future>
#include <memory>
#include <thread>

#include "../catch_amalgamated.hpp"

using namespace helix;
using namespace std::chrono_literals;

// A thread holding the client's callback lock shared stands in for a callback that
// never returns. The client's destructor takes that lock exclusively with no bound,
// so a shutdown that destroys the client anyway parks the main thread in
// pthread_rwlock_wrlock for as long as the hold lasts: the black screen of #2252.
TEST_CASE("MoonrakerManager shutdown leaves a client whose callback never returns allocated and "
          "returns (#2252)",
          "[moonraker_manager][2252]") {
    MoonrakerManager manager;
    auto owned = std::make_unique<MoonrakerClient>();
    MoonrakerClient& client = *owned;
    MoonrakerManagerTestAccess::install_client(manager, std::move(owned));
    MoonrakerManagerTestAccess::set_client_drain_timeout(manager, 20ms);

    // The hold ends when the test says so, or after kHoldLimit: a shutdown that
    // still waits on it returns then, late, instead of hanging the run.
    static constexpr auto kHoldLimit = 2s;
    std::promise<void> held;
    std::promise<void> let_go;
    std::shared_future<void> let_go_signal = let_go.get_future().share();
    std::thread holder([&client, &held, let_go_signal] {
        auto lock = MoonrakerClientTestAccess::hold_callback_lock(client);
        held.set_value();
        let_go_signal.wait_for(kHoldLimit);
    });
    held.get_future().wait();

    const auto start = std::chrono::steady_clock::now();
    manager.shutdown();
    const auto elapsed = std::chrono::steady_clock::now() - start;

    let_go.set_value();
    holder.join();

    CHECK(elapsed < kHoldLimit / 2);
    CHECK(MoonrakerManagerTestAccess::abandoned_client_count() == 1);
    MoonrakerManagerTestAccess::free_abandoned_clients();
}

TEST_CASE("MoonrakerManager shutdown destroys a client with no callback running (#2252)",
          "[moonraker_manager][2252]") {
    MoonrakerManager manager;
    MoonrakerManagerTestAccess::install_client(manager, std::make_unique<MoonrakerClient>());

    manager.shutdown();

    CHECK(MoonrakerManagerTestAccess::abandoned_client_count() == 0);
}
