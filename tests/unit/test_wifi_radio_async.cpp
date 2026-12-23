// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../../include/async_lifetime_guard.h"
#include "../../include/config.h"
#include "../../include/core/http_executor.h"
#include "../../include/core/update_queue.h"
#include "../../include/wifi_backend.h"
#include "../../include/wifi_backend_mock.h"
#include "../../include/wifi_manager.h"
#include "../../include/wifi_radio_toggle.h"
#include "../ui_test_utils.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <thread>

#include "../catch_amalgamated.hpp"

using namespace helix;

// Backends that make the blocking window observable

namespace {

/// Mock backend whose set_radio_enabled() parks until the test releases it,
/// standing in for wpa_ctrl's 5s send retry + 10s reply deadline (twice per
/// direction). Lets a test prove the call site returned while the radio work
/// was still in flight.
class LatchedRadioBackend : public WifiBackendMock {
  public:
    WiFiError set_radio_enabled(bool on) override {
        entered_.store(true);
        {
            std::unique_lock<std::mutex> lock(mutex_);
            cv_.wait(lock, [this] { return released_; });
        }
        if (fail_) {
            // A failure that leaves the radio where it was — the shape of an
            // rfkill write denied by permissions.
            return WiFiError(WiFiResult::RF_KILL_BLOCKED, "latched failure",
                             "Could not turn WiFi radio off");
        }
        return WifiBackendMock::set_radio_enabled(on);
    }

    bool entered() const {
        return entered_.load();
    }

    void fail_next() {
        fail_ = true;
    }

    void release() {
        // Notify under the lock: the parked set_radio_enabled() returns as soon
        // as released_ flips, and this backend is destroyed with the manager, so
        // notifying after the unlock races cv_'s destructor.
        std::lock_guard<std::mutex> lock(mutex_);
        released_ = true;
        cv_.notify_all();
    }

  private:
    std::atomic<bool> entered_{false};
    std::mutex mutex_;
    std::condition_variable cv_;
    bool released_ = false;
    bool fail_ = false;
};

/// Spins the UpdateQueue on the calling (main) thread until `pred` holds.
/// set_enabled_async delivers through LifetimeToken::defer(), which lands in
/// the queue — see tests/CLAUDE.md "Deferred work needs an explicit drain".
bool drain_until(const std::function<bool()>& pred, int timeout_ms = 5000) {
    auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while (std::chrono::steady_clock::now() < deadline) {
        helix::ui::UpdateQueue::instance().drain();
        if (pred()) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    helix::ui::UpdateQueue::instance().drain();
    return pred();
}

/// Constructing a WiFiManager over the mock backend fires READY synchronously,
/// which queues WiFiManager::reassert_stored_radio_state through the
/// UpdateQueue. Run it now, while the radio is still in its default state, so
/// it cannot land in the middle of a later assertion and re-drive the radio.
void settle_construction() {
    helix::ui::UpdateQueue::instance().drain();
}

bool spin_until(const std::function<bool()>& pred, int timeout_ms = 5000) {
    auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while (std::chrono::steady_clock::now() < deadline) {
        if (pred()) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    return pred();
}

} // namespace

// WiFiManager::set_enabled_async — the toggle must not block the LVGL thread

TEST_CASE("set_enabled_async reports whether the radio moved and the state it reached",
          "[wifi][manager][radio][async]") {
    helix::http::HttpExecutor::fast().start();

    struct Row {
        const char* name;
        bool refuses;
        bool success;
        bool radio_on;
    };
    // A refused request leaves the radio on, which is what drives the optimistic switch back.
    const Row rows[] = {
        {"radio goes off", false, true, false},
        {"radio refuses", true, false, true},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        auto backend = std::make_unique<LatchedRadioBackend>();
        LatchedRadioBackend* raw = backend.get();
        if (row.refuses) {
            raw->fail_next();
        }
        raw->release(); // no need to observe the blocking window here
        WiFiManager manager(std::move(backend));
        settle_construction();

        helix::AsyncLifetimeGuard lifetime;
        std::atomic<bool> done{false};
        bool cb_success = !row.success;
        bool cb_actual = !row.radio_on;
        manager.set_enabled_async(false, lifetime.token(), [&](bool success, bool actual) {
            cb_success = success;
            cb_actual = actual;
            done.store(true);
        });

        REQUIRE(drain_until([&done] { return done.load(); }));
        CHECK(cb_success == row.success);
        CHECK(cb_actual == row.radio_on);
        CHECK(raw->is_radio_enabled() == row.radio_on);
        // The backend stays up so the radio can be switched back on.
        CHECK(raw->is_running());

        helix::ui::UpdateQueue::instance().drain();
    }
}

// Reconcile rule — how the optimistic flip folds reality back in

TEST_CASE("reconcile_radio_toggle tracks what the radio reached", "[wifi][radio][reconcile]") {
    // A persisted "off" that never happened feeds the startup reassert a lie. A revert the
    // backend claimed as success (the NetworkManager/macOS shape) has told the user nothing.
    struct Row {
        bool requested;
        bool success;
        bool actual;
        bool reverted;
        bool silent;
    };
    const Row rows[] = {
        {false, true, false, false, false},  {true, true, true, false, false},
        {false, false, true, true, false},   {true, false, false, true, false},
        {false, true, true, true, true},     {true, true, false, true, true},
        {false, false, false, false, false}, {true, false, true, false, false},
    };
    for (const auto& row : rows) {
        CAPTURE(row.requested, row.success, row.actual);
        const auto out =
            helix::wifi::reconcile_radio_toggle(row.requested, row.success, row.actual);
        CHECK(out.enabled == row.actual);
        CHECK(out.reverted == row.reverted);
        CHECK(out.silent_revert == row.silent);
    }
}

// nmcli radio-state parsing (drives WifiBackendNetworkManager::is_radio_enabled)

TEST_CASE("wifi_parse_nm_radio_state reads nmcli's answer and never guesses", "[wifi][nm][radio]") {
    struct Row {
        const char* reply;
        std::optional<bool> expected;
    };
    // Unknown must never read as "enabled": guessing that snaps the switch back on.
    const Row rows[] = {
        {"enabled\n", true},
        {"disabled\n", false},
        {"  enabled  \n", true}, // non-terse nmcli pads the value
        {"DISABLED", false},
        {"", std::nullopt},
        {"   \n\t ", std::nullopt},
        {"missing", std::nullopt},
        {"Error: NetworkManager is not running.", std::nullopt},
    };
    for (const auto& row : rows) {
        CAPTURE(row.reply);
        CHECK(wifi_parse_nm_radio_state(row.reply) == row.expected);
    }
}

TEST_CASE("wifi_parse_nm_device_state reads GENERAL.STATE", "[wifi][nm][wifi_dhcp_pending]") {
    // 70 (DHCP pending) through 100 count as joined, so a poll landing in 80
    // or 90 on the way up does not read as a drop.
    const auto [value, connected, getting_ipv4] = GENERATE(table<const char*, bool, bool>({
        {"100 (connected)", true, false},
        {"70 (connecting (getting IP configuration))", true, true},
        {"80 (connecting (checking IP connectivity))", true, false},
        {"90 (connecting (starting secondary connections))", true, false},
        {"50 (connecting (configuring))", false, false},
        {"110 (deactivating)", false, false},
        {"30 (disconnected)", false, false},
        {"", false, false},
    }));
    const auto state = helix::wifi::wifi_parse_nm_device_state(value);
    CHECK(state.connected == connected);
    CHECK(state.getting_ipv4 == getting_ipv4);
}

// The stored expectation belongs to the radio, not to whoever flipped it

TEST_CASE("A radio toggle records the state the radio reached, caller alive or not",
          "[wifi][manager][radio][async]") {
    helix::http::HttpExecutor::fast().start();
    Config* config = Config::get_instance();

    // A radio that refuses to change: the request is "off" and the state stays
    // "on", so the value a caller assumed when it flipped its switch and the
    // value that must be stored are different values.
    auto backend = std::make_unique<LatchedRadioBackend>();
    LatchedRadioBackend* raw = backend.get();
    raw->fail_next();
    WiFiManager manager(std::move(backend));
    settle_construction();

    // A live caller first. Without this half, the assertion below would hold
    // just as well against a toggle whose expectation nobody ever writes.
    config->set_wifi_expected(false);
    std::atomic<bool> answered{false};
    {
        helix::AsyncLifetimeGuard caller;
        manager.set_enabled_async(false, caller.token(),
                                  [&answered](bool, bool) { answered.store(true); });
        REQUIRE(spin_until([raw] { return raw->entered(); }));
        raw->release();
        REQUIRE(drain_until([&answered] { return answered.load(); }));
    }
    REQUIRE(raw->is_radio_enabled());  // the radio really did stay on
    CHECK(config->is_wifi_expected()); // and that, not the request, was stored

    // Now the same toggle with the caller gone before the queue tick that
    // would have delivered its answer.
    config->set_wifi_expected(false);
    std::atomic<bool> answered_again{false};
    {
        helix::AsyncLifetimeGuard caller;
        manager.set_enabled_async(false, caller.token(),
                                  [&answered_again](bool, bool) { answered_again.store(true); });
        // Owner dies with the result undelivered — nothing has drained yet.
    }

    REQUIRE(drain_until([config] { return config->is_wifi_expected(); }));
    CHECK_FALSE(answered_again.load()); // the caller's half was dropped
    CHECK(config->is_wifi_expected());  // the radio's state was recorded anyway

    helix::ui::UpdateQueue::instance().drain();
}
