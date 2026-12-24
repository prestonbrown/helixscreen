// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// WiFiManager's control lane and breaker: a backend that stops answering must
// never hold the LVGL thread, must not be polled while it is wedged, and must
// not be asked twice for a scan it is already running.

#include "../../include/wifi_control_breaker.h"
#include "../lvgl_test_fixture.h"
#include "../test_helpers/wifi_fallback_recorder.h"
#include "../test_helpers/wifi_manager_test_access.h"
#include "../ui_test_utils.h"
#include "async_lifetime_guard.h"
#include "core/http_executor.h"
#include "core/update_queue.h"
#include "wifi_backend_mock.h"
#include "wifi_control_breaker.h"
#include "wifi_manager.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "../catch_amalgamated.hpp"

using helix::WiFiManager;
using helix::WiFiManagerTestAccess;
using helix::http::HttpExecutor;
using helix::wifi::ControlBreaker;

namespace {

// Outlives any one backend, so a test can ask after the manager is gone.
std::atomic<int> g_forget_calls{0};

/// Every control call parks while `stall()` is in force, standing in for a
/// wpa_supplicant whose driver wedged: wpa_ctrl waits out its reply deadline.
/// The park is bounded so a call made on the test's own thread fails the
/// timing checks instead of hanging the run. get_status() can also be made
/// merely slow, which is what the breaker measures.
class StallingBackend : public WifiBackendMock {
  public:
    static constexpr auto kMaxStall = std::chrono::seconds(3);
    using WifiBackendMock::dispatch_event; // events as the real backends raise them

    WiFiError get_scan_results(std::vector<WiFiNetwork>& networks) override {
        if (fail_results_.load()) {
            networks.clear();
            return WiFiError(WiFiResult::BACKEND_ERROR, "SCAN_RESULTS failed", "");
        }
        return WifiBackendMock::get_scan_results(networks);
    }
    WiFiError trigger_scan() override {
        enter(triggers_);
        if (fail_triggers_.load()) {
            return WiFiError(WiFiResult::BACKEND_ERROR, "FAIL-BUSY", "");
        }
        return WiFiError(WiFiResult::SUCCESS);
    }
    WiFiError connect_network(const std::string&, const std::string&, bool) override {
        enter(connects_);
        if (const int ms = connect_delay_ms_.load()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(ms));
        }
        return WiFiError(WiFiResult::SUCCESS);
    }
    bool supports_wpa_supplicant_fallback() const override {
        return true;
    }
    WiFiError disconnect_network() override {
        enter(disconnects_);
        return WiFiError(WiFiResult::SUCCESS);
    }
    WiFiError forget_network(const std::string&) override {
        g_forget_calls++;
        enter(forgets_);
        return WiFiError(WiFiResult::SUCCESS);
    }
    WiFiError set_radio_enabled(bool on) override {
        enter(radios_);
        return WifiBackendMock::set_radio_enabled(on);
    }
    ConnectionStatus get_status() override {
        enter(statuses_);
        if (const int ms = status_delay_ms_.load()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(ms));
        }
        return WifiBackendMock::get_status();
    }

    void stall() {
        std::lock_guard<std::mutex> lock(mutex_);
        stalled_ = true;
    }
    void release() {
        // Notify under the lock: a parked call returns as soon as stalled_
        // flips, and this backend dies with its manager.
        std::lock_guard<std::mutex> lock(mutex_);
        stalled_ = false;
        cv_.notify_all();
    }
    void set_status_delay_ms(int ms) {
        status_delay_ms_ = ms;
    }
    /// A join that takes this long, the way NetworkManager's does while it
    /// joins the previous nmcli worker.
    void set_connect_delay_ms(int ms) {
        connect_delay_ms_ = ms;
    }
    void fail_triggers() {
        fail_triggers_ = true;
    }
    void fail_results() {
        fail_results_ = true;
    }

    int triggers() const {
        return triggers_.load();
    }
    int connects() const {
        return connects_.load();
    }
    int disconnects() const {
        return disconnects_.load();
    }
    int forgets() const {
        return forgets_.load();
    }
    int radios() const {
        return radios_.load();
    }
    int statuses() const {
        return statuses_.load();
    }
    int calls() const {
        return triggers() + connects() + disconnects() + forgets() + radios() + statuses();
    }
    std::vector<std::thread::id> callers() {
        std::lock_guard<std::mutex> lock(mutex_);
        return callers_;
    }

  private:
    void enter(std::atomic<int>& counter) {
        std::unique_lock<std::mutex> lock(mutex_);
        callers_.push_back(std::this_thread::get_id());
        counter++;
        cv_.wait_for(lock, kMaxStall, [this] { return !stalled_; });
    }

    std::mutex mutex_;
    std::condition_variable cv_;
    bool stalled_ = false;
    std::vector<std::thread::id> callers_;
    std::atomic<int> triggers_{0}, connects_{0}, disconnects_{0}, forgets_{0}, radios_{0},
        statuses_{0};
    std::atomic<int> status_delay_ms_{0};
    std::atomic<int> connect_delay_ms_{0};
    std::atomic<bool> fail_triggers_{false};
    std::atomic<bool> fail_results_{false};
};

struct ControlLaneFixture : LVGLTestFixture {
    StallingBackend* backend = nullptr;
    std::shared_ptr<WiFiManager> wm;
    helix::AsyncLifetimeGuard guard;
    const std::thread::id main_thread = std::this_thread::get_id();

    ControlLaneFixture() {
        HttpExecutor::fast().start();
        auto b = std::make_unique<StallingBackend>();
        backend = b.get();
        wm = std::make_shared<WiFiManager>(std::move(b));
        wm->init_self_reference(wm);
        REQUIRE(WiFiManagerTestAccess::settle(*wm));
    }

    ~ControlLaneFixture() override {
        if (backend) {
            backend->release();
        }
        if (wm) {
            WiFiManagerTestAccess::settle(*wm);
            wm.reset();
        }
        helix::ui::UpdateQueue::instance().drain();
    }

    /// One status read, answered on this (the LVGL) thread.
    /// The answer is held by the callback, not this frame, so a REQUIRE that
    /// gives up leaves nothing for a late answer to write through.
    WifiBackend::ConnectionStatus read_status() {
        auto got = std::make_shared<std::optional<WifiBackend::ConnectionStatus>>();
        wm->get_status_async(guard.token(),
                             [got](const WifiBackend::ConnectionStatus& s) { *got = s; });
        REQUIRE(wait_until([&] { return got->has_value(); }));
        return **got;
    }

    /// Park a status read on the lane and wait until it has outlived the
    /// breaker's slow-call time, so the lane counts as stalled.
    void stall_lane_on_status_read(int slow_call_ms) {
        backend->stall();
        const int before = backend->statuses();
        wm->get_status_async(guard.token(), [](const WifiBackend::ConnectionStatus&) {});
        REQUIRE(wait_until([&] { return backend->statuses() == before + 1; }));
        std::this_thread::sleep_for(std::chrono::milliseconds(slow_call_ms * 2));
    }
};

} // namespace

TEST_CASE_METHOD(ControlLaneFixture,
                 "WiFi UI entry points return at once while the backend is stalled",
                 "[wifi][wifi_control_lane]") {
    backend->stall();

    const auto started = std::chrono::steady_clock::now();
    wm->start_scan([](const std::vector<WiFiNetwork>&) {});
    wm->connect("Net", "password", [](bool, const std::string&, WiFiResult) {});
    wm->disconnect();
    wm->forget("Net", [](bool, const std::string&) {});
    wm->set_enabled_async(true, guard.token(), [](bool, bool) {});
    wm->get_status_async(guard.token(), [](const WifiBackend::ConnectionStatus&) {});
    const auto elapsed = std::chrono::steady_clock::now() - started;

    // One stalled call on this thread would cost StallingBackend::kMaxStall.
    CHECK(elapsed < std::chrono::milliseconds(500));

    // The calls happen, one at a time and in order, on a worker.
    REQUIRE(wait_until([&] { return backend->triggers() == 1; }));
    CHECK(backend->calls() == 1);
    backend->release();
    REQUIRE(wait_until([&] {
        return backend->connects() == 1 && backend->disconnects() == 1 && backend->forgets() == 1 &&
               backend->radios() == 1 && backend->statuses() == 1;
    }));
    for (const auto& id : backend->callers()) {
        CHECK(id != main_thread);
    }
}

TEST_CASE("WiFi scans requested while one is in flight become one scan",
          "[wifi][wifi_control_lane][wifi_breaker]") {
    struct Row {
        const char* name;
        bool trigger_fails;
        bool trigger_returns;
    };
    const Row rows[] = {
        {"the trigger succeeds", false, true},
        {"the trigger fails", true, true},
        {"the trigger never returns", false, false},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        ControlLaneFixture f;
        if (!row.trigger_returns) {
            WiFiManagerTestAccess::set_breaker_config(*f.wm, {200, 3, 400, 2000});
        }
        f.backend->stall();
        if (row.trigger_fails) {
            f.backend->fail_triggers();
        }
        f.wm->start_scan([](const std::vector<WiFiNetwork>&) {});
        REQUIRE(f.wait_until([&] { return f.backend->triggers() == 1; }));

        // The user reopens the list while the first trigger is still out.
        int second = 0;
        f.wm->start_scan([&](const std::vector<WiFiNetwork>&) { second++; });
        if (row.trigger_returns) {
            f.backend->release();
        }
        if (row.trigger_returns && !row.trigger_fails) {
            // The one trigger's results reach the callback that asked second.
            REQUIRE(WiFiManagerTestAccess::settle(*f.wm));
            WiFiManagerTestAccess::fire_scan_complete(*f.wm);
        }
        REQUIRE(f.wait_until([&] { return second == 1; }, 2000));
        CHECK(f.backend->triggers() == 1);
    }
}

TEST_CASE_METHOD(ControlLaneFixture,
                 "the control breaker trips on slow status reads, answers from cache, and "
                 "recovers on a probe",
                 "[wifi][wifi_control_lane][wifi_breaker]") {
    WiFiManagerTestAccess::set_breaker_config(*wm, {50, 3, 400, 2000});
    int notified = 0;
    WiFiManagerTestAccess::add_observer(*wm, guard.token(), [&] { notified++; });

    backend->set_connected_state(true, "Home", "192.168.1.10", 80);
    REQUIRE(read_status().ssid == "Home");

    // The driver wedges: every read now runs past the threshold.
    backend->set_status_delay_ms(80);
    for (int i = 0; i < 3; ++i) {
        read_status();
    }
    REQUIRE(WiFiManagerTestAccess::breaker_open(*wm));
    REQUIRE(wait_until([&] { return notified == 1; }));

    // While open, a poll is answered from the last good read without asking.
    const int asked = backend->statuses();
    const auto cached = read_status();
    CHECK(cached.unresponsive);
    CHECK(cached.connected);
    CHECK(cached.ssid == "Home");
    CHECK(backend->statuses() == asked);

    // So is a scan: nothing is sent, and the caller still hears back.
    bool scan_answered = false;
    wm->start_scan([&](const std::vector<WiFiNetwork>& n) { scan_answered = n.empty(); });
    REQUIRE(wait_until([&] { return scan_answered; }));
    CHECK(backend->triggers() == 0);

    // The driver recovers; once the backoff passes, one poll probes and closes it.
    backend->set_status_delay_ms(0);
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
    const auto fresh = read_status();
    CHECK_FALSE(fresh.unresponsive);
    CHECK(backend->statuses() == asked + 1);
    CHECK_FALSE(WiFiManagerTestAccess::breaker_open(*wm));
    REQUIRE(wait_until([&] { return notified == 2; }));
}

TEST_CASE_METHOD(ControlLaneFixture, "a status answer for a caller that died is dropped",
                 "[wifi][wifi_control_lane]") {
    backend->stall();
    auto owner = std::make_unique<helix::AsyncLifetimeGuard>();
    bool answered = false;
    wm->get_status_async(owner->token(),
                         [&](const WifiBackend::ConnectionStatus&) { answered = true; });
    REQUIRE(wait_until([&] { return backend->statuses() == 1; }));

    owner.reset(); // the overlay closes while the read is parked
    backend->release();
    REQUIRE(WiFiManagerTestAccess::settle(*wm));
    CHECK_FALSE(answered);
}

TEST_CASE_METHOD(ControlLaneFixture,
                 "destroying the manager waits for the call in progress and drops the queue",
                 "[wifi][wifi_control_lane]") {
    backend->stall();
    wm->start_scan([](const std::vector<WiFiNetwork>&) {});
    REQUIRE(wait_until([&] { return backend->triggers() == 1; }));
    g_forget_calls = 0;
    bool forgot = false;
    wm->forget("Net", [&](bool, const std::string&) { forgot = true; });

    std::thread releaser([b = backend] {
        std::this_thread::sleep_for(std::chrono::milliseconds(150));
        b->release();
    });
    const auto started = std::chrono::steady_clock::now();
    wm.reset();
    const auto elapsed = std::chrono::steady_clock::now() - started;
    releaser.join();
    helix::ui::UpdateQueue::instance().drain();

    CHECK(elapsed >= std::chrono::milliseconds(100));
    CHECK(g_forget_calls == 0);
    CHECK_FALSE(forgot);
    backend = nullptr;
}

TEST_CASE_METHOD(ControlLaneFixture, "user actions fail at once while WiFi control is stalled",
                 "[wifi][wifi_control_lane][wifi_breaker]") {
    WiFiManagerTestAccess::set_breaker_config(*wm, {50, 3, 400, 2000});
    // An open WiFi link would hide the radio's toast; this case is about the wording.
    WiFiManagerTestAccess::set_os_link_probe([] { return false; });
    stall_lane_on_status_read(50);
    // Held by the hook, so a REQUIRE that gives up leaves nothing dangling.
    auto toasts = std::make_shared<std::vector<std::string>>();
    helix::ui::set_test_notification_event_hook(
        [toasts](const helix::ui::NotificationEvent& e) { toasts->push_back(e.message); });

    std::optional<WiFiResult> connect_result;
    std::optional<std::string> forget_error;
    std::optional<bool> radio_ok;
    wm->disconnect(); // first: a disconnect supersedes a connect made before it
    wm->connect("Net", "password",
                [&](bool, const std::string&, WiFiResult r) { connect_result = r; });
    wm->forget("Net", [&](bool, const std::string& e) { forget_error = e; });
    wm->set_enabled_async(true, guard.token(), [&](bool ok, bool) { radio_ok = ok; });

    // Answered on the next pass, not after the stuck call.
    REQUIRE(wait_until([&] { return connect_result && forget_error && radio_ok; }, 200));
    CHECK(*connect_result == WiFiResult::UNRESPONSIVE);
    CHECK(*forget_error == "WiFi isn't responding");
    CHECK_FALSE(*radio_ok);

    // One plain message per action, not each action's failure toast with the
    // reason glued on.
    helix::ui::set_test_notification_event_hook(nullptr);
    WiFiManagerTestAccess::reset_os_link_probe();
    CHECK(toasts->size() == 4);
    for (const auto& t : *toasts) {
        CHECK(t == "WiFi isn't responding");
    }

    backend->release();
    REQUIRE(WiFiManagerTestAccess::settle(*wm));
    CHECK(backend->connects() == 0);
    CHECK(backend->forgets() == 0);
    CHECK(backend->radios() == 0);
    CHECK(backend->disconnects() == 0);
}

TEST_CASE_METHOD(ControlLaneFixture, "calls after the lane has closed are not run",
                 "[wifi][wifi_control_lane]") {
    SECTION("closed for shutdown") {
        // A call in progress, so a closed lane that still queued the forget
        // would answer it only once that call returned.
        backend->stall();
        const int asked = backend->statuses();
        wm->get_status_async(guard.token(), [](const WifiBackend::ConnectionStatus&) {});
        REQUIRE(wait_until([&] { return backend->statuses() == asked + 1; }));
        WiFiManagerTestAccess::shut_control_lane(*wm);
        std::optional<bool> forgot;
        wm->forget("Net", [&](bool ok, const std::string&) { forgot = ok; });
        REQUIRE(wait_until([&] { return forgot.has_value(); }, 500));
        CHECK_FALSE(*forgot);
        backend->release();
        REQUIRE(WiFiManagerTestAccess::settle(*wm));
        CHECK(backend->forgets() == 0);
    }
    SECTION("the worker pool stopped") {
        read_status(); // the pool has run this manager's calls
        const int asked = backend->statuses();
        HttpExecutor::fast().stop();
        backend->stall(); // a call run on this thread now would take kMaxStall
        const auto started = std::chrono::steady_clock::now();
        std::optional<bool> forgot;
        wm->forget("Net", [&](bool ok, const std::string&) { forgot = ok; });
        std::optional<WifiBackend::ConnectionStatus> status;
        wm->get_status_async(guard.token(),
                             [&](const WifiBackend::ConnectionStatus& s) { status = s; });
        CHECK(std::chrono::steady_clock::now() - started < std::chrono::milliseconds(500));
        REQUIRE(wait_until([&] { return forgot.has_value() && status.has_value(); }, 1000));
        CHECK_FALSE(*forgot);
        CHECK(status->unresponsive);
        CHECK(backend->forgets() == 0);
        CHECK(backend->statuses() == asked);
        HttpExecutor::fast().start();
    }
}

// The fallback exists on the Linux desktop path alone; wifi_manager.cpp compiles
// the swap out elsewhere, under the same guard.
#if !defined(__APPLE__) && !defined(__ANDROID__) && !defined(ESP_PLATFORM)

#endif

TEST_CASE_METHOD(ControlLaneFixture,
                 "WiFi rescans run on a worker and a failed one keeps the list shown",
                 "[wifi][wifi_control_lane][wifi_breaker]") {
    std::vector<size_t> deliveries;
    wm->start_scan([&](const std::vector<WiFiNetwork>& n) { deliveries.push_back(n.size()); });
    REQUIRE(wait_until([&] { return backend->triggers() == 1; }));
    WiFiManagerTestAccess::fire_scan_complete(*wm);
    REQUIRE(wait_until([&] { return deliveries.size() == 1; }));
    const size_t shown = deliveries.front();
    REQUIRE(shown > 0);
    REQUIRE(WiFiManagerTestAccess::settle(*wm));
    REQUIRE(WiFiManagerTestAccess::scan_should_trigger(*wm));

    // The periodic tick sends its trigger down the lane. SCAN_RESULTS then fails:
    // nothing new was learned.
    backend->fail_results();
    WiFiManagerTestAccess::fire_scan_timer(*wm);
    REQUIRE(wait_until([&] { return backend->triggers() == 2; }));
    const auto callers = backend->callers();
    REQUIRE_FALSE(callers.empty());
    CHECK(callers.back() != main_thread);
    REQUIRE(WiFiManagerTestAccess::settle(*wm));
    WiFiManagerTestAccess::fire_scan_complete(*wm);
    REQUIRE(wait_until([&] { return deliveries.size() == 2; }));
    CHECK(deliveries.back() == shown);

    // A scan refused because the lane is stalled keeps them too.
    WiFiManagerTestAccess::set_breaker_config(*wm, {50, 3, 400, 2000});
    stall_lane_on_status_read(50);
    wm->start_scan([&](const std::vector<WiFiNetwork>& n) { deliveries.push_back(n.size()); });
    REQUIRE(wait_until([&] { return deliveries.size() == 3; }, 1000));
    CHECK(deliveries.back() == shown);
}

// The fallback exists on the Linux desktop path alone; wifi_manager.cpp compiles
// the swap out elsewhere, under the same guard.
#if !defined(__APPLE__) && !defined(__ANDROID__) && !defined(ESP_PLATFORM)
TEST_CASE_METHOD(ControlLaneFixture, "the wpa_supplicant fallback starts with the breaker closed",
                 "[wifi][wifi_control_lane][wifi_breaker]") {
    helix::test::FallbackRecorder recorder;
    WiFiManagerTestAccess::set_breaker_config(*wm, {50, 3, 400, 2000});
    backend->set_status_delay_ms(80);
    for (int i = 0; i < 3; ++i) {
        read_status();
    }
    REQUIRE(WiFiManagerTestAccess::breaker_open(*wm));
    backend->set_status_delay_ms(0);

    WiFiManagerTestAccess::fire_init_failed(*wm, /*silent=*/true, "init failed");
    REQUIRE(wait_until([&] { return recorder.starts() > 0; }));
    backend = nullptr; // freed by the swap
    CHECK_FALSE(WiFiManagerTestAccess::breaker_open(*wm));
}
#endif

TEST_CASE_METHOD(ControlLaneFixture,
                 "a user op that finishes after its deadline still refreshes the UI",
                 "[wifi][wifi_control_lane]") {
    WiFiManagerTestAccess::set_user_op_timeouts(*wm, 300, 300, 60000);
    int notified = 0;
    WiFiManagerTestAccess::add_observer(*wm, guard.token(), [&] { notified++; });

    // Radio off to start with; turning it on fires no backend event of its
    // own, so only the manager can tell the UI it moved.
    backend->set_radio_enabled(false);
    helix::ui::UpdateQueue::instance().drain();
    const int radios = backend->radios();

    backend->stall();
    std::optional<bool> radio_ok;
    wm->set_enabled_async(true, guard.token(), [&](bool ok, bool) { radio_ok = ok; });
    REQUIRE(wait_until([&] { return backend->radios() == radios + 1; }));
    REQUIRE(wait_until([&] { return radio_ok.has_value(); }, 2000));
    REQUIRE_FALSE(*radio_ok);
    const int before = notified;

    // The radio call returns after the user was told it failed: it did move.
    backend->release();
    REQUIRE(WiFiManagerTestAccess::settle(*wm));
    CHECK(backend->is_radio_enabled());
    CHECK(notified > before);
}

TEST_CASE_METHOD(ControlLaneFixture,
                 "An address arriving while a status awaits one wakes the state observers",
                 "[wifi][wifi_dhcp_pending]") {
    std::atomic<int> fires{0};
    wm->add_state_observer(guard.token(), [&fires]() { fires.fetch_add(1); });

    backend->set_connected_state(true, "Home", "", 70);
    REQUIRE(read_status().awaiting_ipv4);
    process_lvgl(50);

    // A CONNECTED knows no address, and the watch must outlast the status it leaves.
    backend->dispatch_event("CONNECTED");
    process_lvgl(1000);

    const int before = fires.load();
    backend->set_connected_state(true, "Home", "10.0.0.9", 70);
    REQUIRE(wait_until([&] { return fires.load() > before; }, 3000));

    // A link that has its address is not watched for one.
    REQUIRE_FALSE(read_status().awaiting_ipv4);
    process_lvgl(500);
    const int settled = fires.load();
    backend->set_connected_state(true, "Home", "10.0.0.12", 70);
    process_lvgl(1500);
    CHECK(fires.load() == settled);
}

// ControlBreaker is a pure state machine with caller-supplied time.
TEST_CASE("ControlBreaker admits one probe per backoff window and doubles it to the cap",
          "[wifi][wifi_breaker]") {
    constexpr uint32_t kSlow = 5000;
    helix::wifi::ControlBreaker b;
    for (int i = 0; i < 3; ++i) {
        b.record(kSlow, 1000);
    }
    REQUIRE(b.open());

    // Nothing before the first window ends.
    CHECK_FALSE(b.allow_call(1000));
    CHECK_FALSE(b.allow_call(1000 + 15000 - 1));

    // The window's one probe, and no second while it is out.
    CHECK(b.allow_call(1000 + 15000));
    CHECK_FALSE(b.allow_call(1000 + 15000));

    // The probe is slow: the next window is twice as long.
    uint64_t now = 16000 + kSlow;
    b.record(kSlow, now);
    CHECK_FALSE(b.allow_call(now + 30000 - 1));
    CHECK(b.allow_call(now + 30000));

    // Keep failing until the cap holds.
    for (int i = 0; i < 6; ++i) {
        now += 200000;
        b.record(kSlow, now);
    }
    CHECK_FALSE(b.allow_call(now + 120000 - 1));
    CHECK(b.allow_call(now + 120000));
}

namespace {

using Change = ControlBreaker::Change;

constexpr uint32_t kFast = 20;

constexpr uint32_t kSlow = 5000;

} // namespace

TEST_CASE("ControlBreaker trips on consecutive slow calls and recovers on a fast one",
          "[wifi][wifi_breaker]") {
    ControlBreaker b;
    REQUIRE(b.config().trip_after == 3);
    REQUIRE(b.config().slow_call_ms == kSlow);

    // A call under the threshold resets the strike count.
    b.record(kSlow, 0);
    b.record(kSlow, 0);
    CHECK(b.record(kSlow - 1, 0) == Change::None);
    CHECK(b.record(kSlow, 0) == Change::None);
    CHECK(b.record(kSlow, 0) == Change::None);
    CHECK_FALSE(b.open());
    CHECK(b.allow_call(0));
    CHECK(b.record(kSlow, 0) == Change::Tripped);
    CHECK(b.open());

    REQUIRE(b.allow_call(15000));
    CHECK(b.record(kFast, 15000) == Change::Recovered);
    CHECK_FALSE(b.open());
    CHECK(b.allow_call(15000));

    // Recovery starts the count over.
    b.record(kSlow, 16000);
    b.record(kSlow, 16000);
    CHECK_FALSE(b.open());

    ControlBreaker injected(ControlBreaker::Config{50, 2, 100, 400});
    injected.record(49, 0);
    injected.record(50, 0);
    CHECK_FALSE(injected.open());
    CHECK(injected.record(50, 0) == Change::Tripped);
    CHECK_FALSE(injected.allow_call(99));
    CHECK(injected.allow_call(100));
}
