// SPDX-License-Identifier: GPL-3.0-or-later

#include "../mocks/mock_websocket_server.h"
#include "hv/EventLoopThread.h"
#include "moonraker_client.h"
#include "moonraker_error.h"

#include <arpa/inet.h>
#include <atomic>
#include <chrono>
#include <functional>
#include <memory>
#include <mutex>
#include <netinet/in.h>
#include <poll.h>
#include <string>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix;
using namespace std::chrono;

// A never-opened connection reports why it failed, from the real socket.
//
// The setup wizard tells a refused port apart from a host that never answered.
// That only works if MoonrakerClient reads the cause off the closing socket
// before libhv closes its fd, so these drive real loopback sockets.

namespace {

/// A loopback socket on an ephemeral port. Listening, it takes connections.
/// Not listening, it releases the port again: a port nothing is bound to is
/// refused at once on every OS, while a socket bound without listen() is
/// refused by Linux but silently dropped by macOS. Another process could claim
/// the freed port before the test connects; on loopback that window is tiny.
class LoopbackListener {
  public:
    explicit LoopbackListener(bool listening) {
        fd_ = ::socket(AF_INET, SOCK_STREAM, 0);
        REQUIRE(fd_ >= 0);
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = 0;
        REQUIRE(::bind(fd_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0);
        if (listening) {
            REQUIRE(::listen(fd_, 8) == 0);
        }
        socklen_t len = sizeof(addr);
        REQUIRE(::getsockname(fd_, reinterpret_cast<sockaddr*>(&addr), &len) == 0);
        port_ = ntohs(addr.sin_port);
        if (!listening) {
            close_listener();
        }
    }
    ~LoopbackListener() {
        stop_accepting();
        close_listener();
    }

    /// Accept connections and drop them without answering the upgrade.
    void accept_and_drop() {
        // The thread works from its own copy of the descriptor: fd_ is the
        // test thread's, and it is closed only once this thread has been joined.
        const int fd = fd_;
        accepting_.store(true);
        thread_ = std::thread([this, fd]() {
            // Polls rather than blocking in accept(), so stop_accepting() ends
            // it without closing the socket from under a blocked call.
            while (accepting_.load(std::memory_order_relaxed)) {
                pollfd pending{fd, POLLIN, 0};
                if (::poll(&pending, 1, 20) > 0 && (pending.revents & POLLIN) != 0) {
                    int c = ::accept(fd, nullptr, nullptr);
                    if (c >= 0) {
                        ::close(c);
                    }
                }
            }
        });
    }

    /// Fill the accept queue and never drain it. Linux then drops every new SYN, so a
    /// connect gets no answer at all and runs to its connect timeout.
    void hold_backlog_full() {
        REQUIRE(::listen(fd_, 0) == 0);
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = htons(port_);
        filler_ = ::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0);
        REQUIRE(filler_ >= 0);
        ::connect(filler_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr));
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }

    /// Ends the accept thread. Runs before the socket is closed.
    void stop_accepting() {
        accepting_.store(false);
        if (thread_.joinable()) {
            thread_.join();
        }
    }

    void close_listener() {
        if (filler_ >= 0) {
            ::close(filler_);
            filler_ = -1;
        }
        if (fd_ >= 0) {
            ::shutdown(fd_, SHUT_RDWR);
            ::close(fd_);
            fd_ = -1;
        }
    }

    std::string url() const {
        return "ws://127.0.0.1:" + std::to_string(port_) + "/websocket";
    }

  private:
    int fd_{-1};
    int filler_{-1};
    uint16_t port_{0};
    std::atomic<bool> accepting_{false};
    std::thread thread_;
};

/// Connect once with reconnect off and wait for the attempt's on_disconnected.
ConnectFailureKind failure_after_one_attempt(const std::string& url,
                                             std::chrono::seconds wait = std::chrono::seconds(5)) {
    auto loop = std::make_shared<hv::EventLoopThread>();
    loop->start();
    auto client = std::make_unique<MoonrakerClient>(loop->loop());
    client->set_initial_connect_failure_timeout(60000);

    std::atomic<bool> closed{false};
    client->connect(url.c_str(), []() {}, [&closed]() { closed.store(true); });
    client->set_auto_reconnect(false);

    const auto deadline = std::chrono::steady_clock::now() + wait;
    while (!closed.load() && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    REQUIRE(closed.load());
    const ConnectFailureKind kind = client->last_connect_failure();

    client->disconnect();
    loop->stop();
    loop->join();
    client.reset();
    return kind;
}

} // namespace

TEST_CASE("A peer that accepts TCP and drops the upgrade is not called refused",
          "[moonraker][client][connect_failure][eventloop][slow]") {
    LoopbackListener listener(/*listening=*/true);
    listener.accept_and_drop();

    CHECK(failure_after_one_attempt(listener.url()) == ConnectFailureKind::Unknown);
}

// A proxy up with its backend hung accepts TCP and never answers the upgrade. The
// attempt must still end, at the upgrade deadline (10 s at least), so the
// reconnect and the connection-failed escalation run.
TEST_CASE("An upgrade nobody answers ends the attempt",
          "[moonraker][client][connect_failure][eventloop][slow]") {
    LoopbackListener silent(/*listening=*/true);
    failure_after_one_attempt(silent.url(), std::chrono::seconds(15));
}

TEST_CASE("A new attempt does not report the previous attempt's failure",
          "[moonraker][client][connect_failure][eventloop][slow]") {
    LoopbackListener refusing(/*listening=*/false);
    // Listens but never accepts: the TCP handshake completes from the backlog
    // and the upgrade waits unanswered, so the attempt stays in flight.
    LoopbackListener silent(/*listening=*/true);

    auto loop = std::make_shared<hv::EventLoopThread>();
    loop->start();
    auto client = std::make_unique<MoonrakerClient>(loop->loop());
    client->set_initial_connect_failure_timeout(60000);

    std::atomic<bool> closed{false};
    client->connect(refusing.url().c_str(), []() {}, [&closed]() { closed.store(true); });
    client->set_auto_reconnect(false);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!closed.load() && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    REQUIRE(closed.load());
    REQUIRE(client->last_connect_failure() == ConnectFailureKind::Refused);

    client->connect(silent.url().c_str(), []() {}, []() {});
    client->set_auto_reconnect(false);
    CHECK(client->last_connect_failure() == ConnectFailureKind::Unknown);

    client->disconnect();
    loop->stop();
    loop->join();
    client.reset();
}

// A loopback listener with its accept queue held full never answers a SYN, so
// every attempt runs to the configured timeout, with or without a network.

static constexpr uint32_t kTestTimeoutMs = 1000; // 1 second for fast tests

class MoonrakerConnectionRetryFixture {
  public:
    MoonrakerConnectionRetryFixture() {
        silent_.hold_backlog_full();
        loop_thread_ = std::make_shared<hv::EventLoopThread>();
        loop_thread_->start();

        client_ = std::make_unique<MoonrakerClient>(loop_thread_->loop());

        client_->set_connection_timeout(kTestTimeoutMs);
        client_->set_default_request_timeout(kTestTimeoutMs);

        client_->setReconnect(nullptr);
    }

    ~MoonrakerConnectionRetryFixture() {
        // disconnect() posts a close event to the libhv loop. The Channel
        // must remain alive until either the event is dispatched or the
        // loop is stopped, deleting client_ first races with the loop
        // thread running Channel::close() on freed memory (a heap-use-after-free).
        if (client_) {
            client_->disconnect();
        }
        loop_thread_->stop(true);
        client_.reset();
    }

    std::string silent_url() const {
        return silent_.url();
    }

    LoopbackListener silent_{/*listening=*/true};
    std::shared_ptr<hv::EventLoopThread> loop_thread_;
    std::unique_ptr<MoonrakerClient> client_;
};

TEST_CASE("Moonraker connection retries work correctly", "[connection][eventloop][slow]") {
    // Declared before the fixture: its destructor pumps the loop, which can still
    // dispatch a disconnect callback that reads all of these.
    std::atomic<bool> connected{false};
    std::atomic<bool> all_done{false};
    std::atomic<int> attempt{0};
    std::mutex mutex;
    std::vector<ConnectionState> states;
    std::vector<milliseconds> durations;
    std::function<void()> do_attempt;
    MoonrakerConnectionRetryFixture fixture;

    fixture.client_->set_state_change_callback([&](ConnectionState, ConnectionState new_state) {
        std::lock_guard<std::mutex> lock(mutex);
        states.push_back(new_state);
    });

    // The second attempt is made from inside the first one's disconnect callback.
    do_attempt = [&]() {
        int current_attempt = ++attempt;
        auto start = steady_clock::now();
        fixture.client_->connect(
            fixture.silent_url().c_str(), [&]() { connected = true; },
            [&, start, current_attempt]() {
                {
                    std::lock_guard<std::mutex> lock(mutex);
                    durations.push_back(duration_cast<milliseconds>(steady_clock::now() - start));
                }
                if (current_attempt < 2) {
                    do_attempt();
                } else {
                    all_done = true;
                }
            });
    };
    do_attempt();

    for (int i = 0; i < 50 && !all_done; i++) {
        std::this_thread::sleep_for(milliseconds(100));
    }

    {
        std::lock_guard<std::mutex> lock(mutex);
        REQUIRE(durations.size() == 2);
        for (const auto& duration : durations) {
            CHECK(duration.count() >= kTestTimeoutMs - 500);
            CHECK(duration.count() < kTestTimeoutMs * 2);
        }
        REQUIRE(states.size() >= 4);
        CHECK(states[0] == ConnectionState::CONNECTING);
        CHECK(states[1] == ConnectionState::DISCONNECTED);
        CHECK(states[2] == ConnectionState::CONNECTING);
        CHECK(states[3] == ConnectionState::DISCONNECTED);
    }

    // A disconnect in the middle of an attempt
    fixture.client_->connect(fixture.silent_url().c_str(), [&]() { connected = true; }, []() {});
    std::this_thread::sleep_for(milliseconds(200));
    fixture.client_->disconnect();
    std::this_thread::sleep_for(milliseconds(300));

    CHECK_FALSE(connected);
    CHECK(fixture.client_->get_connection_state() == ConnectionState::DISCONNECTED);
}

// A socket that never opens must eventually say so.
//
// With a stale Moonraker host the WebSocket never opens, and the client retries
// every ~3.1s. A disconnected icon alone does not name the host it is failing to
// reach, so the user must be told.
//
// The health-timer escalation cannot cover this case, for two independent reasons:
//   1. start_health_timer() is called only from on_ws_open(), so a socket that
//      never opens never starts the timer that owns the stall check.
//   2. That check requires state RECONNECTING, but the never-connected close
//      path sets DISCONNECTED.
//
// Both are conditioned on having connected once. This pins the initial-connect
// case: after initial_connect_failure_timeout elapses with no socket ever
// opened, emit CONNECTION_FAILED (which MoonrakerManager routes to an error
// modal) and settle in FAILED (which PrinterStatusIcon renders red).

namespace {

// Closed port on loopback: connect() fails fast with RST, so the reconnect
// chain cycles quickly instead of waiting on a SYN timeout.
constexpr const char* kDeadUrl = "ws://127.0.0.1:19998/websocket";

struct LoopClient {
    LoopClient() : loop_(std::make_shared<hv::EventLoopThread>()) {
        loop_->start();
        client_ = std::make_unique<MoonrakerClient>(loop_->loop());
    }
    ~LoopClient() {
        // JOIN before destroying the client (#1146).
        loop_->stop();
        loop_->join();
        client_.reset();
    }

    std::shared_ptr<hv::EventLoopThread> loop_;
    std::unique_ptr<MoonrakerClient> client_;
};

} // namespace

TEST_CASE("A never-opened WebSocket escalates to CONNECTION_FAILED",
          "[moonraker][client][regression][eventloop][slow]") {
    LoopClient c;

    std::mutex m;
    std::vector<MoonrakerEvent> events;
    c.client_->register_event_handler([&](const MoonrakerEvent& e) {
        std::lock_guard<std::mutex> lk(m);
        events.push_back(e);
    });

    // Production default is 60s; shorten so the test does not sit through it.
    c.client_->set_initial_connect_failure_timeout(200);

    c.client_->connect(kDeadUrl, []() {}, []() {});

    // Poll rather than sleep a fixed span: the reconnect cadence is libhv's.
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    bool saw_failure = false;
    std::string failure_message;
    while (std::chrono::steady_clock::now() < deadline) {
        {
            std::lock_guard<std::mutex> lk(m);
            for (const auto& e : events) {
                if (e.type == MoonrakerEventType::CONNECTION_FAILED) {
                    saw_failure = true;
                    failure_message = e.message;
                    break;
                }
            }
        }
        if (saw_failure) {
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(25));
    }

    REQUIRE(saw_failure);

    // The message must name the endpoint we could not reach, since a stale host
    // in settings is otherwise invisible.
    CHECK(failure_message.find("19998") != std::string::npos);

    // kDeadUrl is loopback, i.e. the printer HelixScreen is running on. Telling
    // that user to "check that the printer is powered on and that this address
    // is correct" is advice they cannot act on, the screen in their hand proves
    // the printer is up, and 127.0.0.1 is not wrong.
    CHECK(failure_message.find("this printer") != std::string::npos);
    CHECK(failure_message.find("address is correct") == std::string::npos);

    // FAILED (not DISCONNECTED) is what PrinterStatusIcon renders as an error.
    CHECK(c.client_->get_connection_state() == ConnectionState::FAILED);

    // Emitted once, not once per ~3s retry, the modal must not re-open forever.
    {
        std::lock_guard<std::mutex> lk(m);
        int failures = 0;
        for (const auto& e : events) {
            if (e.type == MoonrakerEventType::CONNECTION_FAILED) {
                ++failures;
            }
        }
        CHECK(failures == 1);
    }

    c.client_->disconnect();
}

TEST_CASE("A session that opened once does not re-fire the escalation after a drop",
          "[moonraker][client][regression][eventloop][slow]") {
    // The escalation is for a host that never answers. A session that DID open
    // and later dropped is the health timer's domain: a failed reconnect after
    // a successful session must not fire the never-connected notification.
    // libhv's internal auto-reconnect never re-enters connect(), so the
    // escalation's anchor still holds the original connect() timestamp and an
    // elapsed time measured from it is meaningless there.
    MockWebSocketServer server;
    REQUIRE(server.start(0) > 0);

    LoopClient c;

    std::mutex m;
    std::vector<MoonrakerEvent> events;
    c.client_->register_event_handler([&](const MoonrakerEvent& e) {
        std::lock_guard<std::mutex> lk(m);
        events.push_back(e);
    });

    // Count disconnect callbacks: the drop itself is one firing, and every
    // failed reconnect attempt adds another (onclose runs the callback in both
    // its arms). The assertions below prove nothing unless a retry actually
    // happened, so this is the precondition, not a convenience.
    std::atomic<int> disconnects{0};
    c.client_->set_initial_connect_failure_timeout(200);
    c.client_->connect(server.url().c_str(), []() {}, [&]() { disconnects.fetch_add(1); });

    // Precondition: the socket must open before we kill the server, or the
    // case collapses into the never-opened one above.
    const auto opened_by = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (std::chrono::steady_clock::now() < opened_by &&
           c.client_->get_connection_state() != ConnectionState::CONNECTED) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    REQUIRE(c.client_->get_connection_state() == ConnectionState::CONNECTED);
    REQUIRE(disconnects.load() == 0);

    // Refuse the port so libhv's auto-reconnect (left at its default) fails
    // fast on loopback and runs the close-side escalation check.
    server.stop();

    const auto retried_by = std::chrono::steady_clock::now() + std::chrono::seconds(15);
    while (std::chrono::steady_clock::now() < retried_by && disconnects.load() < 2) {
        std::this_thread::sleep_for(std::chrono::milliseconds(25));
    }
    // The drop plus at least one failed reconnect attempt.
    REQUIRE(disconnects.load() >= 2);

    {
        std::lock_guard<std::mutex> lk(m);
        for (const auto& e : events) {
            CHECK(e.type != MoonrakerEventType::CONNECTION_FAILED);
        }
    }
    CHECK(c.client_->get_connection_state() != ConnectionState::FAILED);

    c.client_->disconnect();
}

// Backoff must survive a peer that accepts TCP but never upgrades.
//
// libhv's TcpClient resets the reconnect backoff in its onconnect handler,
// i.e. when the TCP handshake completes, before the WebSocket upgrade has been
// attempted. For a plain TCP client that is right. For a WebSocket client it
// means any peer that accepts a connection and then fails the upgrade resets
// cur_delay to min_delay on every single cycle, so the exponential backoff
// never engages and the client reconnects at min_delay forever.
//
// That is not exotic: a reverse proxy up with Moonraker down (502/503), a wrong
// WS path (404), a non-Moonraker server on 7125, or a Sec-WebSocket-Accept
// mismatch all land here. At the shipped 200ms min_delay that is a 5Hz
// reconnect loop against a printer, indefinitely.
//
// patches/libhv-websocket-backoff-on-upgrade.patch snapshots the backoff at TCP
// connect and restores it on close unless WS_OPENED was reached. This test
// drives a listener that accepts and immediately closes, then counts how many
// connections arrive in a fixed window: pinned-at-min is an order of magnitude
// more than a backoff that actually grows.

namespace {

/// Listener that accepts a connection and closes it at once, without ever
/// answering the WebSocket upgrade. Counts how many times it was reached.
class RudeListener {
  public:
    RudeListener() {
        fd_ = ::socket(AF_INET, SOCK_STREAM, 0);
        REQUIRE(fd_ >= 0);
        int one = 1;
        ::setsockopt(fd_, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));

        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        // No leading :: on htonl/ntohs, they are macros on macOS.
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = 0; // ephemeral
        REQUIRE(::bind(fd_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0);
        REQUIRE(::listen(fd_, 8) == 0);

        socklen_t len = sizeof(addr);
        REQUIRE(::getsockname(fd_, reinterpret_cast<sockaddr*>(&addr), &len) == 0);
        port_ = ntohs(addr.sin_port);

        thread_ = std::thread([this]() {
            while (!stop_.load()) {
                int c = ::accept(fd_, nullptr, nullptr);
                if (c < 0) {
                    return;
                }
                accepts_.fetch_add(1);
                ::close(c); // never upgrade
            }
        });
    }

    ~RudeListener() {
        stop_.store(true);
        ::shutdown(fd_, SHUT_RDWR);
        ::close(fd_);
        if (thread_.joinable()) {
            thread_.join();
        }
    }

    uint16_t port() const {
        return port_;
    }
    int accepts() const {
        return accepts_.load();
    }

  private:
    int fd_{-1};
    uint16_t port_{0};
    std::atomic<bool> stop_{false};
    std::atomic<int> accepts_{0};
    std::thread thread_;
};

} // namespace

TEST_CASE("A failed WebSocket upgrade still backs off",
          "[moonraker][client][regression][libhv][eventloop][slow]") {
    RudeListener server;

    auto loop = std::make_shared<hv::EventLoopThread>();
    loop->start();
    auto client = std::make_unique<MoonrakerClient>(loop->loop());

    // min 100ms, max 1600ms. Unpatched, every cycle resets to 100ms.
    // Patched: 100, 200, 400, 800, 1600, 1600...
    client->configure_timeouts(/*connection*/ 2000, /*request*/ 2000, /*keepalive*/ 10000,
                               /*reconnect_min*/ 100, /*reconnect_max*/ 1600);
    // Keep the initial-connection escalation out of this measurement.
    client->set_initial_connect_failure_timeout(60000);

    const std::string url = "ws://127.0.0.1:" + std::to_string(server.port()) + "/websocket";
    client->connect(url.c_str(), []() {}, []() {});

    std::this_thread::sleep_for(std::chrono::milliseconds(2500));

    const int hits = server.accepts();

    client->disconnect();
    loop->stop();
    loop->join();
    client.reset();

    INFO("connections accepted in 2.5s: " << hits);

    // It must keep trying, a backoff that stops retrying is a different bug.
    CHECK(hits >= 2);

    // Pinned at 100ms this is ~20-25 in the window. Growing 100/200/400/800/1600
    // it is ~6. The gap is wide enough that 12 separates them without being
    // sensitive to scheduler jitter or connect latency.
    CHECK(hits < 12);
}
