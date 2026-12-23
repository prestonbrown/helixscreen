// SPDX-License-Identifier: GPL-3.0-or-later

#include "../lvgl_test_fixture.h"
#include "../test_helpers/abort_manager_test_access.h"
#include "../test_helpers/mock_client_subclass.h"
#include "../test_helpers/moonraker_request_tracker_test_access.h"
#include "abort_manager.h"
#include "app_globals.h"
#include "core/update_queue.h"
#include "moonraker_client_mock.h"
#include "moonraker_event_routing.h"
#include "moonraker_events.h"
#include "moonraker_request.h"
#include "moonraker_request_tracker.h"
#include "rpc_error_policy.h"

#include <spdlog/fmt/fmt.h>

#include <atomic>
#include <chrono>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix;
using helix::decide_moonraker_event;
using helix::MoonrakerEventRoute;
using helix::MoonrakerEventSuppression;

// Test Helper: Testable Mock with Protected emit_event Access

/**
 * @brief Test helper that exposes protected emit_event() for unit testing
 *
 * MoonrakerClient::emit_event() is protected to prevent external code from
 * emitting fake events. This subclass exposes it for testing purposes.
 *
 * Connection- and Klippy-lifecycle events are NOT simulated here: those tests
 * drive MoonrakerClient::on_ws_open() / on_ws_message() directly, so the
 * emission decisions under test are production's, not the test helper's.
 */
class TestableMoonrakerClient : public helix::testing::MockClientSubclass {
  public:
    using MockClientSubclass::MockClientSubclass;

    void test_emit_event(MoonrakerEventType type, const std::string& message, bool is_error = false,
                         const std::string& details = "") {
        emit_event(type, message, is_error, details);
    }
};

// Test Fixture

/**
 * @brief Test fixture for event emission tests
 *
 * Provides a testable mock client and event capture infrastructure.
 */
class EventTestFixture : public LVGLTestFixture {
  public:
    EventTestFixture()
        : client_(std::make_unique<helix::testing::ShutdownFirst<TestableMoonrakerClient>>(
              MoonrakerClientMock::PrinterType::VORON_24)) {
        // The real notify_klippy_* handlers write PrinterState's klippy subject
        // through UpdateQueue. LVGLTestFixture owns that queue's lifecycle and
        // drains it on teardown; init_subjects() gives the drained callback a
        // subject to land on instead of a half-built one.
        get_printer_state().init_subjects(false);
    }

    ~EventTestFixture() override {
        helix::ui::UpdateQueue::instance().drain();
    }

    /**
     * @brief Create an event handler that captures received events
     */
    MoonrakerEventCallback create_capture_handler() {
        return [this](const MoonrakerEvent& event) {
            std::lock_guard<std::mutex> lock(mutex_);
            captured_events_.push_back(event);
            event_received_.store(true);
        };
    }

    /**
     * @brief Get count of captured events (thread-safe)
     */
    size_t event_count() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return captured_events_.size();
    }

    /**
     * @brief Get a copy of captured events (thread-safe)
     */
    std::vector<MoonrakerEvent> get_events() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return captured_events_;
    }

    /**
     * @brief Get the last captured event (thread-safe)
     * @throws std::runtime_error if no events captured
     */
    MoonrakerEvent get_last_event() const {
        std::lock_guard<std::mutex> lock(mutex_);
        if (captured_events_.empty()) {
            throw std::runtime_error("No events captured");
        }
        return captured_events_.back();
    }

    /**
     * @brief Check if any event was received
     */
    bool has_event() const {
        return event_received_.load();
    }

    std::unique_ptr<TestableMoonrakerClient> client_;

  private:
    mutable std::mutex mutex_;
    std::vector<MoonrakerEvent> captured_events_;
    std::atomic<bool> event_received_{false};
};

// Test Cases: Thread Safety (Basic)

TEST_CASE_METHOD(EventTestFixture, "MoonrakerClient event emission is thread-safe",
                 "[state][integration][threadsafe][slow]") {
    SECTION("concurrent registration and emission") {
        std::atomic<int> received_count{0};
        std::atomic<bool> stop_flag{false};

        client_->register_event_handler(
            [&received_count](const MoonrakerEvent&) { received_count++; });

        std::thread register_thread([this, &stop_flag, &received_count]() {
            while (!stop_flag.load()) {
                client_->register_event_handler(
                    [&received_count](const MoonrakerEvent&) { received_count++; });
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
        });

        constexpr int kNumEvents = 50;
        for (int i = 0; i < kNumEvents; i++) {
            REQUIRE_NOTHROW(client_->test_emit_event(MoonrakerEventType::RPC_ERROR,
                                                     "Event " + std::to_string(i), true));
        }

        stop_flag.store(true);
        register_thread.join();

        // received_count only ever increments, so `>= 0` held even if every emit was
        // dropped. Exactly one handler is registered at a time (register_event_handler
        // replaces), so the count cannot exceed the number of emits either.
        int received = received_count.load();
        CHECK(received > 0);
        CHECK(received <= kNumEvents);
    }
}

// Test Cases: Reconnection Event Behavior

TEST_CASE_METHOD(EventTestFixture, "MoonrakerClient RECONNECTED event behavior",
                 "[state][integration][reconnection]") {
    client_->register_event_handler(create_capture_handler());

    // on_ws_open() is the real WebSocket onopen body. Its whole reconnection rule is
    // the `was_connected_` latch it reads BEFORE setting: the first open of a process
    // is not a reconnection, every later one is. Calling it directly means the latch
    // decides, instead of the test passing itself a flag and asserting the flag back.
    SECTION("first connection does NOT emit RECONNECTED event") {
        client_->on_ws_open();

        CHECK(event_count() == 0);
        CHECK_FALSE(has_event());
    }

    SECTION("the SECOND open emits exactly one RECONNECTED event") {
        client_->on_ws_open(); // first connect — latches was_connected_
        REQUIRE(event_count() == 0);

        client_->on_ws_open(); // reconnect

        REQUIRE(event_count() == 1);
        auto event = get_last_event();
        CHECK(event.type == MoonrakerEventType::RECONNECTED);
        CHECK(event.message == "Connection restored");
        CHECK(event.is_error == false);
    }

    SECTION("every subsequent reconnection emits its own event") {
        client_->on_ws_open(); // first connect
        client_->on_ws_open(); // reconnect 1
        client_->on_ws_open(); // reconnect 2

        REQUIRE(event_count() == 2);
        auto events = get_events();
        CHECK(events[0].type == MoonrakerEventType::RECONNECTED);
        CHECK(events[1].type == MoonrakerEventType::RECONNECTED);
    }
}

// Test Cases: Klippy State Event Behavior

namespace {

/// A Moonraker notification frame: no "id", so the client routes it to the
/// notification arm of on_ws_message() rather than the request tracker.
std::string klippy_notification(const char* method) {
    return json{{"jsonrpc", "2.0"}, {"method", method}, {"params", json::array()}}.dump();
}

} // namespace

TEST_CASE_METHOD(EventTestFixture, "MoonrakerClient KLIPPY_READY event behavior",
                 "[state][integration][klippy]") {
    client_->register_event_handler(create_capture_handler());

    // Feed real Moonraker notification frames through the real onmessage body, so the
    // method-name dispatch, the event type, and the user-facing message text are all
    // production's. The disconnected message in particular is a fixed string that comes
    // from production, not from the test.
    SECTION("notify_klippy_ready emits KLIPPY_READY") {
        client_->on_ws_message(klippy_notification("notify_klippy_ready"));

        REQUIRE(event_count() == 1);
        auto event = get_last_event();
        CHECK(event.type == MoonrakerEventType::KLIPPY_READY);
        CHECK(event.message == "Klipper ready");
        CHECK(event.is_error == false);
    }

    SECTION("notify_klippy_disconnected emits KLIPPY_DISCONNECTED as an error") {
        client_->on_ws_message(klippy_notification("notify_klippy_disconnected"));

        REQUIRE(event_count() == 1);
        auto event = get_last_event();
        CHECK(event.type == MoonrakerEventType::KLIPPY_DISCONNECTED);
        CHECK(event.is_error == true);
        CHECK(event.message.find("disconnected from Moonraker") != std::string::npos);
    }

    SECTION("notify_klippy_shutdown is distinct from a disconnect") {
        // Klipper is still talking to Moonraker, just halted, a different event type
        // and a different recovery path in the UI.
        client_->on_ws_message(klippy_notification("notify_klippy_shutdown"));

        REQUIRE(event_count() == 1);
        auto event = get_last_event();
        CHECK(event.type == MoonrakerEventType::KLIPPY_SHUTDOWN);
        CHECK(event.is_error == true);
    }

    SECTION("disconnect then ready emits both, in order") {
        client_->on_ws_message(klippy_notification("notify_klippy_disconnected"));
        client_->on_ws_message(klippy_notification("notify_klippy_ready"));

        REQUIRE(event_count() == 2);
        auto events = get_events();
        CHECK(events[0].type == MoonrakerEventType::KLIPPY_DISCONNECTED);
        CHECK(events[0].is_error == true);
        CHECK(events[1].type == MoonrakerEventType::KLIPPY_READY);
        CHECK(events[1].is_error == false);
    }
}

// Test Cases: Shutdown Suppression
//
// MoonrakerClient::on_ws_message() hands the request tracker
// `AbortManager::instance().is_handling_shutdown()` as its suppress_error_toast
// predicate. The tracker feeds that to rpc_error_policy::decide() as
// RequestFacts::suppress_all, and only the resulting Decision decides whether an
// RPC_ERROR event reaches the UI. Driving route_response() with that same real
// predicate is what makes these assertions production's rather than the test's.
//
// The shipped rule is not `!is_silent && !suppress_toast`: a request carrying an error
// callback, or one on a method Klipper mirrors as `!!` (printer.gcode.script), is already
// reported by its owner and must NOT also raise the generic toast.

// The routing table for Moonraker events (#1219): what each one shows, with the
// wizard up or a modal open. The caller translates the title on the main thread,
// so the titles here are the untranslated source strings.

TEST_CASE("Moonraker events route by type, wizard and open modal",
          "[moonraker][routing][1219][regression][api-key]") {
    using Type = MoonrakerEventType;
    using Route = MoonrakerEventRoute;
    using Why = MoonrakerEventSuppression;
    const MoonrakerEvent never_ready = helix::moonraker_event::klippy_never_ready();
    const struct {
        const char* name;
        Type type;
        bool is_error;
        bool wizard;
        bool modal;
        Route route;
        Why why;
        const char* title;
    } rows[] = {
        {"disconnected", Type::KLIPPY_DISCONNECTED, true, false, false, Route::RecoveryDisconnected,
         Why::None, nullptr},
        {"shutdown", Type::KLIPPY_SHUTDOWN, true, false, false, Route::RecoveryShutdown, Why::None,
         nullptr},
        {"Klippy never ready", never_ready.type, never_ready.is_error, false, false,
         Route::RecoveryDisconnected, Why::None, nullptr},
        {"disconnected in the wizard", Type::KLIPPY_DISCONNECTED, false, true, false,
         Route::RecoveryDisconnected, Why::None, nullptr},
        {"shutdown in the wizard", Type::KLIPPY_SHUTDOWN, true, true, false,
         Route::RecoveryShutdown, Why::None, nullptr},
        {"disconnected over a modal", Type::KLIPPY_DISCONNECTED, true, false, true,
         Route::RecoveryDisconnected, Why::None, nullptr},
        {"shutdown over a modal", Type::KLIPPY_SHUTDOWN, true, false, true, Route::RecoveryShutdown,
         Why::None, nullptr},
        {"connection failed", Type::CONNECTION_FAILED, true, false, false,
         Route::ConnectionFailedModal, Why::None, "Connection Failed"},
        {"connection failed over a modal", Type::CONNECTION_FAILED, true, false, true,
         Route::ErrorToast, Why::None, "Connection Failed"},
        {"connection failed in the wizard", Type::CONNECTION_FAILED, true, true, false,
         Route::Ignore, Why::Wizard, nullptr},
        {"connection failed in the wizard over a modal", Type::CONNECTION_FAILED, true, true, true,
         Route::Ignore, Why::Wizard, nullptr},
        {"RPC error", Type::RPC_ERROR, true, false, false, Route::ErrorToast, Why::None,
         "Request Failed"},
        {"RPC error in the wizard", Type::RPC_ERROR, true, true, false, Route::ErrorToast,
         Why::None, "Request Failed"},
        {"other error", Type::KLIPPY_READY, true, false, false, Route::ErrorToast, Why::None,
         "Printer Error"},
        {"deferred discovery", Type::DISCOVERY_DEFERRED, true, false, false, Route::Ignore,
         Why::DiscoveryDeferred, nullptr},
        {"Klipper ready", Type::KLIPPY_READY, false, false, false, Route::Ignore, Why::KlippyReady,
         nullptr},
        {"Klipper ready in the wizard over a modal", Type::KLIPPY_READY, false, true, true,
         Route::Ignore, Why::KlippyReady, nullptr},
        {"reconnected", Type::RECONNECTED, false, false, true, Route::SuccessToast, Why::None,
         nullptr},
        {"reconnected in the wizard", Type::RECONNECTED, false, true, false, Route::Ignore,
         Why::Wizard, nullptr},
        {"connection lost", Type::CONNECTION_LOST, false, false, true, Route::WarningToast,
         Why::None, nullptr},
        {"RPC warning", Type::RPC_ERROR, false, false, false, Route::WarningToast, Why::None,
         nullptr},
        {"login refused", Type::LOGIN_REFUSED, true, false, false, Route::LoginRefusedPrompt,
         Why::None, "Login Required"},
        {"login refused over a modal", Type::LOGIN_REFUSED, true, false, true,
         Route::LoginRefusedToast, Why::None, "Login Required"},
        {"login refused in the wizard", Type::LOGIN_REFUSED, true, true, false, Route::Ignore,
         Why::Wizard, nullptr},
    };
    for (const auto& r : rows) {
        INFO(r.name);
        const auto d = decide_moonraker_event(r.type, r.is_error, r.wizard, r.modal);
        CHECK(d.route == r.route);
        CHECK(d.suppressed_because == r.why);
        REQUIRE((d.title_tag != nullptr) == (r.title != nullptr));
        if (r.title) {
            CHECK(std::string(d.title_tag) == r.title);
        }
    }
}
