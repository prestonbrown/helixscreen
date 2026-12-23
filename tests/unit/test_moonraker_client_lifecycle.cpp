// SPDX-License-Identifier: GPL-3.0-or-later

#include "../../include/moonraker_client.h"
#include "../helix_test_fixture.h"
#include "../test_helpers/moonraker_client_test_access.h"
#include "hv/EventLoopThread.h"
#include "moonraker_client.h"
#include "moonraker_error.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <future>
#include <memory>
#include <mutex>
#include <set>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix;

// Every client here is default-constructed, so it owns its loop and destruction
// joins the loop thread. A client on a supplied hv::EventLoop frees its members
// while that thread still runs (#1146).

TEST_CASE("destroying a client in the middle of connecting releases every callback",
          "[connection][security][uaf][exception][issue357][eventloop][slow]") {
    struct Seen {
        std::atomic<bool> opened{false};
        std::atomic<int> state_changes{0};
        std::atomic<int> refused{0};
    };
    std::vector<std::shared_ptr<Seen>> all;
    std::vector<int> changes_at_destroy;

    for (int i = 0; i < 20; i++) {
        CAPTURE(i);
        auto seen = std::make_shared<Seen>(); // Every callback holds a reference.
        auto client = std::make_unique<MoonrakerClient>();

        client->set_state_change_callback([seen](ConnectionState, ConnectionState) {
            seen->state_changes++;
            throw std::runtime_error("state");
        });
        client->register_notify_update([seen](const json&) { throw std::runtime_error("notify"); });
        client->register_method_callback(
            "test_method", "handler", [seen](const json&) { throw std::runtime_error("method"); });
        REQUIRE_NOTHROW(client->connect(
            "ws://127.0.0.1:19999/websocket",
            [seen]() {
                seen->opened = true;
                throw std::runtime_error("onopen");
            },
            [seen]() { throw std::runtime_error("onclose"); }));

        // Refused inline while not connected; the error callback sends again from inside.
        REQUIRE_NOTHROW(client->send_jsonrpc(
            "printer.info", json(), [seen](json) { throw std::runtime_error("success"); },
            [seen, raw = client.get()](const MoonrakerError&) {
                seen->refused++;
                raw->send_jsonrpc(
                    "server.info", json(), [](json) {},
                    [seen](const MoonrakerError&) { seen->refused++; });
                throw std::runtime_error("error");
            }));
        CHECK(seen->refused == 2);
        CHECK(seen->state_changes >= 1); // CONNECTING

        REQUIRE_NOTHROW(client.reset());

        CHECK(seen.use_count() == 1);
        changes_at_destroy.push_back(seen->state_changes);
        all.push_back(std::move(seen));
    }

    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    for (size_t i = 0; i < all.size(); ++i) {
        CAPTURE(i);
        CHECK_FALSE(all[i]->opened);
        CHECK(all[i]->state_changes == changes_at_destroy[i]);
    }
}

TEST_CASE("MoonrakerClient state change callback is exception safe",
          "[connection][security][exception][issue9][eventloop][slow]") {
    auto client = std::make_unique<MoonrakerClient>();

    SECTION("State change callback that throws doesn't crash") {
        // The refused connect's onclose changes state on the loop thread, possibly after
        // the body returns, while the client still holds this callback.
        auto callback_invoked = std::make_shared<std::atomic<bool>>(false);

        client->set_state_change_callback([callback_invoked](ConnectionState, ConnectionState) {
            *callback_invoked = true;
            throw std::runtime_error("Test exception in state callback");
        });

        // Trigger state change by attempting connection
        // Exception should be caught and logged, not propagate
        REQUIRE_NOTHROW(client->connect("ws://127.0.0.1:19999/websocket", []() {}, []() {}));

        REQUIRE(callback_invoked->load());
    }
}

// Subscription-restricted-null safety
//
// Background: Moonraker delivers JSON null for subscribed fields the underlying
// Klipper object lacks. nlohmann::json::value("k", default) and unguarded
// .get<T>() throw type_error.302 on null. dispatch_status_update is the
// initial-subscription apply path that runs synchronously on the main thread
// (Application::on_discovery_complete), where a throwing callback would unwind
// into main()'s top-level catch and exit 134. The dispatch path wraps each
// callback in try/catch so a single rogue parser cannot crash the app.

TEST_CASE("MoonrakerClient::dispatch_status_update absorbs throwing callbacks",
          "[connection][regression][subscription-null]") {
    // Build a client without connecting, dispatch_status_update is callable
    // standalone since it just walks the registered notify callbacks.
    MoonrakerClient client;

    int good_calls = 0;
    bool bad_call_attempted = false;

    // First callback throws (simulates a parser hitting JSON null)
    client.register_notify_update([&bad_call_attempted](const json& /*notif*/) {
        bad_call_attempted = true;
        throw nlohmann::json::type_error::create(302, "type must be number, but is null", nullptr);
    });
    // Second callback is well-behaved, must still fire after the first throws
    client.register_notify_update([&good_calls](const json& /*notif*/) { ++good_calls; });

    // dispatch_status_update wraps a status payload as notify_status_update
    // and walks the notify_callbacks_ map. The throw must not escape this
    // loop: it is caught and logged, and the second cb fires.
    json status = {{"some_object", {{"some_field", nullptr}}}};
    REQUIRE_NOTHROW(client.dispatch_status_update(status));
    REQUIRE(bad_call_attempted);
    REQUIRE(good_calls == 1);
}

// Tests for the connection_state_ send gate (#909).
//
// Context: libhv's WebSocketClient::send() only checks `channel != NULL`,
// not the WS protocol state. A send issued while the client is CONNECTING /
// RECONNECTING / DISCONNECTED writes WS frame bytes onto a stream that's not
// in WS-frame phase, Moonraker silently drops the malformed bytes and the
// request stalls indefinitely. MoonrakerClient::ready_to_send() guards
// against this by refusing to send unless connection_state_ == CONNECTED;
// the 5-arg send_jsonrpc invokes the error callback synchronously with
// CONNECTION_LOST so callers (panels with in_flight flags, etc.) see
// immediate failure instead of a stuck request.

namespace {

/// Minimal client wrapper, owns an event loop thread so the WS client base
/// is happy, but never connects. connection_state_ stays DISCONNECTED.
struct UnconnectedClient {
    UnconnectedClient() : loop_(std::make_shared<hv::EventLoopThread>()) {
        loop_->start();
        client_ = std::make_unique<MoonrakerClient>(loop_->loop());
    }
    ~UnconnectedClient() {
        // JOIN the loop thread BEFORE destroying the client. With an external loop
        // is_loop_owner is false, so ~WebSocketClient's stop() skips the join and
        // the client's std::function members would be freed under a live thread
        // (#1146).
        loop_->stop();
        loop_->join();
        client_.reset();
    }

    std::shared_ptr<hv::EventLoopThread> loop_;
    std::unique_ptr<MoonrakerClient> client_;
};

} // namespace

TEST_CASE("every send_jsonrpc overload refuses when not connected",
          "[moonraker][client][regression][eventloop][slow]") {
    std::vector<MoonrakerError> errors;
    UnconnectedClient u;
    auto must_not_run = [](const json&) { FAIL("Nothing was sent"); };

    CHECK(u.client_->send_jsonrpc("printer.info") < 0);
    CHECK(u.client_->send_jsonrpc("printer.objects.query",
                                  json{{"objects", {{"toolhead", nullptr}}}}) < 0);
    CHECK(u.client_->send_jsonrpc("printer.info", json(), must_not_run) == kInvalidRequestId);
    REQUIRE(errors.empty());

    CHECK(u.client_->send_jsonrpc("server.files.get_directory", json{{"path", "gcodes"}},
                                  must_not_run, [&errors](const MoonrakerError& err) {
                                      errors.push_back(err);
                                  }) == kInvalidRequestId);
    REQUIRE(errors.size() == 1);
    CHECK(errors[0].method == "server.files.get_directory");
    CHECK(errors[0].type == MoonrakerErrorType::CONNECTION_LOST);
}

TEST_CASE("a throwing error callback at the send gate does not escape send_jsonrpc",
          "[connection][edge][lifecycle][priority5][eventloop][slow]") {
    UnconnectedClient u;
    int thrown = 0;

    // Each refused send invokes its error callback inline; a throw from it must
    // be absorbed so the caller's next send still runs and is refused the same way.
    for (int i = 0; i < 5; i++) {
        REQUIRE_NOTHROW(u.client_->send_jsonrpc(
            "printer.info", json(), [](json) {},
            [&thrown](const MoonrakerError& err) {
                CHECK(err.type == MoonrakerErrorType::CONNECTION_LOST);
                thrown++;
                throw std::runtime_error("Test exception " + std::to_string(thrown));
            }));
    }

    CHECK(thrown == 5);
}

/**
 * @brief Disconnect a client and stop+join its borrowed EventLoopThread.
 *
 * Declare this AFTER the client it guards: reverse declaration order then runs
 * the disconnect and the join while both the client and the loop are still
 * alive, which is the ordering these tests need.
 *
 * The point of doing it in a destructor rather than inline is that a failing
 * REQUIRE throws. Teardown written at the end of the test body only runs when
 * every assertion above it passed, so one local failure leaves the loop thread
 * running with a reconnect timer armed on a client that is about to be
 * destroyed — and the SIGSEGV then lands in hio_get during some unrelated test
 * later in the run. RAII keeps a failure local to the test that caused it.
 *
 * Note this cannot help a fatal signal: SIGSEGV does not unwind, so a crash
 * inside the body still skips teardown. It bounds the assertion-failure case.
 */
struct BorrowedEventLoopGuard {
    MoonrakerClient* client;
    std::shared_ptr<hv::EventLoopThread> loop_thread;

    ~BorrowedEventLoopGuard() {
        if (client != nullptr) {
            client->disconnect();
        }
        if (loop_thread) {
            loop_thread->stop(true);
        }
    }
};

// force_reconnect() Method Tests

TEST_CASE("MoonrakerClient force_reconnect state transitions", "[connection][eventloop][slow]") {
    // The state callback runs on the loop thread until the guard below joins
    // it, so what it writes must outlive the guard: declared first, destroyed
    // last.
    std::vector<ConnectionState> state_history;
    std::mutex state_mutex;

    auto loop_thread = std::make_shared<hv::EventLoopThread>();
    loop_thread->start();

    MoonrakerClient client(loop_thread->loop());
    BorrowedEventLoopGuard guard{&client, loop_thread};

    SECTION("force_reconnect transitions through DISCONNECTED state") {
        client.set_state_change_callback(
            [&state_history, &state_mutex]([[maybe_unused]] ConnectionState old_state,
                                           ConnectionState new_state) {
                std::lock_guard<std::mutex> lock(state_mutex);
                state_history.push_back(new_state);
            });

        // Connect to a non-existent server (will fail quickly)
        client.connect("ws://127.0.0.1:19999/websocket", []() {}, []() {});

        std::this_thread::sleep_for(std::chrono::milliseconds(200));

        // Clear history and force reconnect
        {
            std::lock_guard<std::mutex> lock(state_mutex);
            state_history.clear();
        }

        client.force_reconnect();

        // Should go through DISCONNECTED. Polled against a deadline rather than
        // one fixed sleep, which a loaded sanitizer run outlasts.
        auto saw_disconnected = [&state_history, &state_mutex] {
            std::lock_guard<std::mutex> lock(state_mutex);
            return std::find(state_history.begin(), state_history.end(),
                             ConnectionState::DISCONNECTED) != state_history.end();
        };
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (!saw_disconnected() && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        REQUIRE(saw_disconnected());
    }

    // force_reconnect() above scheduled a reconnect timer; BorrowedEventLoopGuard
    // disarms it and joins the loop before `client` destructs.
}

// Thread Safety Tests

TEST_CASE("threads can subscribe and unsubscribe at the same time",
          "[connection][thread_safety][eventloop][slow]") {
    MoonrakerClient client;
    std::vector<SubscriptionId> ids(100);
    std::atomic<int> unsubscribed{0};
    std::vector<std::thread> threads;

    for (int t = 0; t < 10; t++) {
        threads.emplace_back([&client, &ids, &unsubscribed, t]() {
            for (int i = 0; i < 10; i++) {
                const int index = t * 10 + i;
                ids[index] = client.register_notify_update([](json) {});
                if (i % 2 == 1) {
                    unsubscribed += client.unsubscribe_notify_update(ids[index]) ? 1 : 0;
                }
            }
        });
    }
    for (auto& thread : threads) {
        thread.join();
    }

    CHECK(unsubscribed == 50);
    std::set<SubscriptionId> unique_ids(ids.begin(), ids.end());
    unique_ids.erase(kInvalidSubscriptionId);
    CHECK(unique_ids.size() == 100);
}

// Client teardown against the event loop (#1212) and a running callback
//
// libhv arms an auto-reconnect timer whenever a connect attempt fails, and
// never stores its TimerID, so nothing can cancel it. Two consequences,
// one test each:
//
// 1. The armed timer calls TcpClientEventLoopTmpl::startConnect() on the event
//    loop thread long after the client has been disconnected.
//
// 2. startConnect() -> createsocket() calls hio_get(loop_->loop(), fd), and a
//    loop that has stopped hands out a NULL hloop_t*: hv::EventLoop::run()
//    clears it once hloop_run() has returned. A connect() issued after that
//    dereferences the null hloop:
//
//      thread #9, EXC_BAD_ACCESS (code=1, address=0x130)
//      frame #0: hio_get + 28
//      ->  ldr x8, [x0, #0x130]        ; x0 == NULL, 0x130 == loop->ios.maxsize
//
// Reachable outside tests: ~MoonrakerClient stops and joins the loop the same
// way, so a connect() issued from another thread while the client is
// destroyed meets the stopped loop.

namespace {

// A port nothing listens on, so connect() fails fast and libhv arms its
// auto-reconnect timer. Deliberately distinct from the 19999 other client
// tests share, so a stray listener there cannot influence these.
constexpr const char* kDeadUrl = "ws://127.0.0.1:19997/websocket";

// MoonrakerClient's reconnect_min_delay_ms_ default (moonraker_client.cpp).
constexpr int kReconnectMinDelayMs = 200;

} // namespace

TEST_CASE_METHOD(HelixTestFixture,
                 "MoonrakerClient connect() on a stopped event loop does not deref a null hloop",
                 "[connection][eventloop][1212]") {
    auto loop_thread = std::make_shared<hv::EventLoopThread>();
    loop_thread->start();

    MoonrakerClient client(loop_thread->loop());

    // Stop the loop FIRST and wait for its thread: hv::EventLoop::run() clears
    // the hloop_t* once hloop_run() has returned (evpp/EventLoop.h).
    loop_thread->stop(true);
    // Precondition: the loop is gone.
    REQUIRE(loop_thread->loop()->loop() == nullptr);

    // Reaches createsocket() -> hio_get(NULL, fd). Without the null guard this
    // is the SIGSEGV above, so a failure kills the process rather than
    // failing the assertion.
    int rc = client.connect(kDeadUrl, []() {}, []() {});

    REQUIRE(rc < 0);
    REQUIRE(client.get_connection_state() != ConnectionState::CONNECTED);
}

TEST_CASE_METHOD(HelixTestFixture,
                 "MoonrakerClient disconnect() stops a pending libhv auto-reconnect timer",
                 "[connection][eventloop][slow][1212]") {
    auto loop_thread = std::make_shared<hv::EventLoopThread>();
    loop_thread->start();

    MoonrakerClient client(loop_thread->loop());

    client.connect(kDeadUrl, []() {}, []() {});

    // Long enough for the connect to be refused and libhv to arm the retry,
    // short enough that the retry has not yet fired.
    std::this_thread::sleep_for(std::chrono::milliseconds(kReconnectMinDelayMs / 2));

    client.disconnect();
    const hv::WebSocketChannel* channel_at_disconnect = client.channel.get();

    // Well past the retry delay. A live timer runs startConnect(), whose
    // createsocket() installs a brand-new channel, observable proof that the
    // cancelled reconnect ran anyway.
    std::this_thread::sleep_for(std::chrono::milliseconds(kReconnectMinDelayMs * 3));

    CHECK(client.channel.get() == channel_at_disconnect);
    CHECK(client.get_connection_state() == ConnectionState::DISCONNECTED);

    loop_thread->stop(true);
}

// disconnect() drops the WebSocket but does not retire the client. It takes the
// callback lifecycle lock with a bounded wait, so a running callback delays it
// without parking the UI thread for good.
TEST_CASE("disconnect()'s callback drain is bounded by a running callback, not blocked by it",
          "[moonraker][connection][reconnect][disconnect][1474][slow]") {
    using namespace std::chrono;

    MoonrakerClient client;

    std::atomic<bool> holding{false};
    std::atomic<bool> release{false};
    std::thread holder([&] {
        auto lk = MoonrakerClientTestAccess::hold_callback_lock(client);
        holding.store(true);
        while (!release.load()) {
            std::this_thread::sleep_for(milliseconds(2));
        }
    });
    while (!holding.load()) {
        std::this_thread::sleep_for(milliseconds(1));
    }

    // disconnect() runs on its own thread: a shared_mutex is not upgradeable, so the
    // holder cannot be the thread that calls it. The future is the failure channel, an
    // unbounded drain would park here forever rather than reporting anything.
    auto elapsed_ms = std::async(std::launch::async, [&] {
        auto started = steady_clock::now();
        client.disconnect();
        return duration_cast<milliseconds>(steady_clock::now() - started).count();
    });

    const auto status = elapsed_ms.wait_for(seconds(30));

    // Release the holder before asserting, so a failure reports instead of hanging.
    release.store(true);
    holder.join();

    REQUIRE(status == std::future_status::ready);
    const auto waited = elapsed_ms.get();

    // It waits for the callback to finish...
    REQUIRE(waited >= 1000);
    // ...and then proceeds anyway, because a UI thread parked in pthread_rwlock_wrlock
    // is a lit screen that ignores touch.
    REQUIRE(waited < 20000);
}

// What on_ws_message() does with a frame over kMaxMessageSize.
//
// The onmessage trampoline holds callback_lifecycle_mutex_ SHARED for as long as
// on_ws_message() runs, so anything there that takes that mutex EXCLUSIVE (as
// disconnect() does) blocks the libhv loop on itself. An oversized frame is dropped
// and the connection kept: the frame is usually Moonraker's valid reply to a large
// request, and disconnect() would also switch off auto-reconnect.

namespace {

// on_ws_message()'s kMaxMessageSize is 5 MB; comfortably over it.
constexpr size_t kOversizedBytes = 6 * 1024 * 1024;

} // namespace

TEST_CASE_METHOD(HelixTestFixture,
                 "MoonrakerClient drops an oversized frame without deadlocking or disconnecting",
                 "[connection][eventloop][drain]") {
    auto loop_thread = std::make_shared<hv::EventLoopThread>();
    loop_thread->start();

    MoonrakerClient client(loop_thread->loop());

    // The onmessage trampoline is the half that takes the shared lock; without it
    // there is no lock to collide with and the test proves nothing. Installed
    // without connecting, so nothing but this frame can change the connection.
    MoonrakerClientTestAccess::install_ws_callbacks(client);
    REQUIRE(client.onmessage != nullptr);
    MoonrakerClientTestAccess::force_connection_state(client, ConnectionState::CONNECTED);

    const std::string huge(kOversizedBytes, 'x');

    // Drive the trampoline from a helper thread so a regression fails the
    // assertion instead of hanging the whole suite.
    std::atomic<bool> returned{false};
    std::atomic<long long> elapsed_ms{0};
    std::thread driver([&client, &huge, &returned, &elapsed_ms]() {
        const auto started = std::chrono::steady_clock::now();
        client.onmessage(huge);
        elapsed_ms.store(std::chrono::duration_cast<std::chrono::milliseconds>(
                             std::chrono::steady_clock::now() - started)
                             .count());
        returned.store(true);
    });

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (!returned.load() && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }

    const bool came_back = returned.load();
    if (came_back) {
        driver.join();
    } else {
        // Deadlocked: the thread owns a lock on `client` and will never release
        // it, so joining would hang the suite and destroying `client` under it
        // would be a use-after-free. Detach and let the process exit carry it.
        driver.detach();
    }
    REQUIRE(came_back);

    // "Came back at all" is too weak on its own: disconnect()'s drain barrier is
    // bounded, so an inline disconnect() self-deadlocks and then gets rescued by
    // that timeout, returning in ~3s and passing a mere liveness check. The
    // deferral is what makes this return immediately, so hold it to that, the
    // bound is the backstop, not the mechanism under test here.
    CAPTURE(elapsed_ms.load());
    REQUIRE(elapsed_ms.load() < 1000);

    // The connection survives the dropped frame: no teardown is queued for later either.
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
    CHECK(client.get_connection_state() == ConnectionState::CONNECTED);

    loop_thread->stop(true);
}

namespace {

// Unreachable loopback port — open() fails fast, no external dependency.
constexpr const char* kBadUrl = "ws://127.0.0.1:19998/websocket";

constexpr const char* kBadUrl2 = "ws://127.0.0.1:19997/websocket";

// Brief settle to let libhv's internal loop drain the prior close before the next open().
inline void settle() {
    std::this_thread::sleep_for(std::chrono::milliseconds(15));
}

} // namespace

TEST_CASE("MoonrakerClient install-once: destruction during pending connect is safe",
          "[moonraker][connection][reconnect][cleanup][eventloop][slow]") {
    // Construct, connect to an unreachable host, then destroy immediately while the
    // event loop thread may still be servicing the failing connection. The install-once
    // trampolines must self-cancel via destruction_guard_ (reset in the dtor before the
    // base hv::WebSocketClient destructor runs) and not touch a destroyed `this`.
    SECTION("destroy right after connect") {
        auto loop_thread = std::make_shared<hv::EventLoopThread>();
        loop_thread->start();
        {
            MoonrakerClient client(loop_thread->loop());
            client.connect(kBadUrl, []() {}, []() {});
            settle(); // let the failing connect start churning on the libhv thread
            // Client destroyed here at scope exit — the dtor resets destruction_guard_
            // before the base hv::WebSocketClient destructor, so any in-flight trampoline
            // sees dg.expired() and bails. No crash expected.
        }
        // JOIN before scope exit. The client was destroyed above mid-connect; a
        // bare stop() leaves the loop thread running a reconnect timer that fires
        // startConnect() on freed io in a later test. stop(true) drains the loop
        // (the dtor's setReconnect(nullptr) keeps the drained timer from
        // reconnecting).
        loop_thread->stop(true);
        REQUIRE(true);
    }

    SECTION("destroy after a connect/disconnect churn") {
        auto loop_thread = std::make_shared<hv::EventLoopThread>();
        loop_thread->start();
        {
            MoonrakerClient client(loop_thread->loop());
            for (int i = 0; i < 5; ++i) {
                client.connect(kBadUrl, []() {}, []() {});
                client.disconnect();
                settle();
            }
            client.connect(kBadUrl2, []() {}, []() {});
            settle();
            // Destroyed while last connect is still pending — dtor must self-cancel the
            // install-once trampolines via destruction_guard_.
        }
        // JOIN before scope exit (see the section above) — stop(true) drains the
        // loop so no reconnect timer fires on freed io in a later test.
        loop_thread->stop(true);
        REQUIRE(true);
    }
}
