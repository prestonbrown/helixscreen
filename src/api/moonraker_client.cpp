// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
/**
 * @file moonraker_client.cpp
 * @brief WebSocket client for Moonraker printer API communication
 *
 * @pattern libhv WebSocketClient with atomic state machine
 * @threading Callbacks run on libhv event loop thread - use helix::ui::queue_update() for LVGL
 * @gotchas is_destroying_ flag blocks callbacks during destruction; skip cleanup during static
 * destruction
 *
 * @see moonraker_manager.cpp, printer_state.cpp
 */

#include "moonraker_client.h"

#include "abort_manager.h"
#include "app_globals.h"
#include "callback_drain.h"
#include "core/error_reporting.h"
#include "core/update_queue.h"
#include "exception_policy.h"
#include "helix_thread.h"
#include "helix_version.h"
#include "host_identity.h"
#include "i_moonraker_api.h"
#include "json_nonfinite.h"
#include "json_utils.h"
#include "klippy_notification.h"
#include "moonraker_auth.h"
#include "moonraker_auth_http.h"
#include "moonraker_liveness.h"
#include "moonraker_status_notification.h"
#include "printer_discovery.h"
#include "printer_network_state.h"
#include "printer_state.h"
#include "system/telemetry_manager.h"
#include "translation_loader.h"
#include "utils/network_validation.h"

#include <cerrno>
#include <sys/socket.h>

using namespace helix;

using namespace hv;

// Anonymous namespace for file-scoped state
namespace {
// Rate limiting flags for reconnection notifications
std::atomic<bool> g_already_notified_disconnect{false};

// How long disconnect() waits for in-flight callbacks to drain before giving up.
// Generous enough that a merely slow callback still wins the race, short enough
// that a wedged one costs a visible stutter instead of a dead touchscreen.
constexpr std::chrono::milliseconds kCallbackDrainTimeout{3000};

// "ws://192.168.1.171:7125/websocket" -> "192.168.1.171:7125". The bare
// host:port is what a user can act on: compare it against the printer, or find
// it under Settings > Connection > Host. Falls back to the input unchanged
// if it does not look like a URL.
std::string format_ws_endpoint(const std::string& url) {
    std::string s = url;
    const size_t scheme = s.find("://");
    if (scheme != std::string::npos) {
        s.erase(0, scheme + 3);
    }
    const size_t slash = s.find('/');
    if (slash != std::string::npos) {
        s.erase(slash);
    }
    return s.empty() ? url : s;
}

// "127.0.0.1:7125" -> "127.0.0.1". Handles the bracketed IPv6 literal form
// ("[::1]:7125") so a v6 loopback is not mistaken for a remote host, and leaves
// a bare v6 address (no brackets, no port) alone rather than truncating it at
// its first colon.
std::string host_of_endpoint(const std::string& endpoint) {
    if (!endpoint.empty() && endpoint.front() == '[') {
        const size_t close = endpoint.find(']');
        return (close != std::string::npos) ? endpoint.substr(1, close - 1) : endpoint;
    }
    const size_t colon = endpoint.find(':');
    if (colon == std::string::npos)
        return endpoint;
    // More than one colon and no brackets: an unbracketed IPv6 literal.
    if (endpoint.find(':', colon + 1) != std::string::npos)
        return endpoint;
    return endpoint.substr(0, colon);
}

// Reset notification flags on successful connection
void reset_notification_flags() {
    g_already_notified_disconnect.store(false);
}

} // namespace

MoonrakerClient::MoonrakerClient(EventLoopPtr loop)
    : WebSocketClient(loop), discovery_(*this), was_connected_(false),
      connection_state_(ConnectionState::DISCONNECTED),
      connection_timeout_ms_(10000) // Default 10 seconds
      ,
      keepalive_interval_ms_(10000) // Default 10 seconds
      ,
      reconnect_min_delay_ms_(200) // Default 200ms
      ,
      reconnect_max_delay_ms_(2000) { // Default 2 seconds
    upgrade_request_ = std::make_shared<HttpRequest>();
    setHttpRequest(upgrade_request_);
    helix::moonraker_auth::install_http_request_hook();
}

PrinterDiscovery MoonrakerClient::hardware() const {
    return discovery_.hardware();
}

void MoonrakerClient::start_health_timer() {
    if (health_timer_id_ != 0) {
        return; // Already running
    }
    auto l = loop();
    if (!l) {
        return;
    }
    health_timer_id_ = l->setInterval(kHealthCheckIntervalMs, [this](hv::TimerID) {
        // Acquire shared lock to prevent destructor from proceeding while we execute.
        // try_to_lock ensures we never block if destructor holds the exclusive lock.
        // Without this lock, the destructor can destroy members (logger, tracker_)
        // while this callback is mid-execution — SIGBUS after long uptimes. (#717)
        std::shared_lock<std::shared_mutex> lk(callback_lifecycle_mutex_, std::try_to_lock);
        if (!lk.owns_lock() || is_destroying_.load(std::memory_order_acquire)) {
            return;
        }

        on_health_tick(std::chrono::steady_clock::now());
    });
    spdlog::debug("[Moonraker Client] Health check timer started ({}ms interval)",
                  kHealthCheckIntervalMs);
}

void MoonrakerClient::on_health_tick(std::chrono::steady_clock::time_point now) {
    // Check pending request timeouts
    process_timeouts();

    poll_klippy_state();
    rediscover_after_settle(now);

    discovery_.restart_if_stalled(now, discovery_stall_limit());
    discovery_.retry_if_due(now);

    // Check for stalled reconnection
    ConnectionState state = connection_state_.load();
    if (state == ConnectionState::RECONNECTING) {
        auto elapsed = steady_ms_since(reconnect_started_at_.load(std::memory_order_relaxed));
        if (elapsed > kMaxReconnectStallMs) {
            spdlog::error("[Moonraker Client] Reconnection stalled for {}ms, giving up", elapsed);
            set_connection_state(ConnectionState::FAILED);
            emit_event(moonraker_event::reconnect_stalled());
        }
    }
}

void MoonrakerClient::stop_health_timer() {
    const hv::TimerID timer_id = health_timer_id_.exchange(0);
    if (timer_id == 0) {
        return;
    }
    auto l = loop();
    if (l) {
        l->killTimer(timer_id);
    }
    spdlog::debug("[Moonraker Client] Health check timer stopped");
}

void MoonrakerClient::set_watch_only(std::string api_key) {
    watch_api_key_ = std::move(api_key);
    watch_only_.store(true, std::memory_order_release);
}

std::string MoonrakerClient::api_key_for_connect(std::string_view url) const {
    return watch_only_.load(std::memory_order_acquire) ? watch_api_key_
                                                       : helix::moonraker_auth::key_for_url(url);
}

void MoonrakerClient::start_klippy_state_poll() {
    klippy_state_poll_->generation.fetch_add(1);
    klippy_state_poll_->in_flight.store(false);
    klippy_state_poll_->for_discovery.store(false);
    klippy_state_poll_->server_reports_error.store(false);
    klippy_state_poll_->rediscover.store(false);
    klippy_state_poll_->overdue.store(false);
    klippy_state_poll_->started_at.store(steady_ticks_now());
    spdlog::debug("[Moonraker Client] Polling printer.info until Klippy's state settles");
}

namespace {
/// Hand a Klippy state learned outside the subscription to PrinterState, on the
/// main thread. Any thread.
void queue_klippy_status(json webhooks) {
    const uint64_t epoch = get_printer_state().network_state().klippy_epoch();
    helix::ui::queue_update("MoonrakerClient::klippy_status", [webhooks = std::move(webhooks),
                                                               epoch]() {
        // A state from before the socket last closed describes a
        // session that is gone.
        if (get_printer_state().network_state().klippy_epoch() != epoch) {
            return;
        }
        json status = webhooks;
        if (!status.contains("state_message") &&
            lv_subject_get_int(get_printer_state().network_state().get_klippy_state_subject()) !=
                static_cast<int>(KlippyState::ERROR)) {
            // The message still held describes an earlier fault, not this one.
            status["state_message"] = "";
        }
        get_printer_state().apply_klippy_status(status, 0.0, false, epoch);
    });
}
} // namespace

void MoonrakerClient::poll_klippy_state_until_settled(bool server_reports_error) {
    start_klippy_state_poll();
    klippy_state_poll_->for_discovery.store(true);
    if (server_reports_error) {
        klippy_state_poll_->server_reports_error.store(true);
        // No state_message: only printer.info knows the reason.
        queue_klippy_status(json{{"state", "error"}});
    }
    poll_klippy_state();
}

void MoonrakerClient::rediscover_after_settle(std::chrono::steady_clock::time_point now) {
    KlippyStatePoll& poll = *klippy_state_poll_;
    if (!poll.rediscover.load() || now.time_since_epoch().count() < poll.rerun_not_before.load()) {
        return;
    }
    if (!poll.rediscover.exchange(false)) {
        return;
    }
    const auto delay = MoonrakerDiscoverySequence::retry_delay(poll.reruns.fetch_add(1));
    poll.rerun_not_before.store(
        (now + std::chrono::duration_cast<std::chrono::steady_clock::duration>(delay))
            .time_since_epoch()
            .count());
    helix::SharedCallback<void()> on_connected;
    {
        std::lock_guard<std::mutex> lk(reconnect_mutex_);
        on_connected = last_on_connected_;
    }
    spdlog::info("[Moonraker Client] Running the deferred discovery: Klippy has settled");
    invoke_connected_callback(on_connected, "Klippy settled");
}

void MoonrakerClient::stop_klippy_state_poll(const char* why) {
    klippy_state_poll_->rediscover.store(false);
    klippy_state_poll_->reruns.store(0);
    klippy_state_poll_->rerun_not_before.store(0);
    if (klippy_state_poll_->started_at.exchange(0) == 0) {
        return;
    }
    klippy_state_poll_->generation.fetch_add(1);
    spdlog::debug("[Moonraker Client] Klippy state poll stopped: {}", why);
}

void MoonrakerClient::poll_klippy_state() {
    auto poll = klippy_state_poll_;
    const SteadyTicks started = poll->started_at.load();
    if (started == 0) {
        return;
    }
    if (const long long elapsed = steady_ms_since(started); elapsed > kKlippyStatePollMaxMs) {
        // A deferred discovery has nothing else that is sure to run it, so its poll goes on,
        // slowly, for as long as the socket is up.
        const bool keep_asking = poll->for_discovery.load();
        if (!poll->overdue.exchange(true)) {
            spdlog::warn("[Moonraker Client] Klippy state still unsettled {}ms after polling "
                         "began — {} polling printer.info",
                         elapsed, keep_asking ? "slowing down" : "no longer");
            if (!keep_asking) {
                stop_klippy_state_poll("unsettled");
            }
            if (!poll->server_reports_error.load()) {
                emit_event(moonraker_event::klippy_never_ready());
            }
        }
        if (!keep_asking || steady_ms_since(poll->asked_at.load()) < kKlippyStateSlowPollMs) {
            return;
        }
    }
    if (poll->in_flight.exchange(true)) {
        return;
    }
    poll->asked_at.store(steady_ticks_now());

    const uint64_t generation = poll->generation.load();
    send_jsonrpc(
        "printer.info", json::object(),
        [poll, generation](const json& response) {
            poll->in_flight.store(false);
            const json* result = helix::json_util::find_member(response, "result");
            const KlippyStatus status = result ? parse_klippy_status(*result) : KlippyStatus{};
            const std::string& state = status.state;
            const std::string& message = status.state_message;

            // "disconnected" (Moonraker's own) and "startup" are Klippy still on its way.
            const std::optional<KlippyState> parsed = parse_klippy_state(state);
            if (!parsed || *parsed == KlippyState::STARTUP) {
                spdlog::debug("[Moonraker Client] Klippy state poll: '{}', still waiting", state);
                return;
            }
            // Only the poll that is still current may settle it: a notify_klippy_ready
            // or a socket close since this request was sent owns the state now.
            uint64_t expected = generation;
            if (!poll->generation.compare_exchange_strong(expected, generation + 1)) {
                return;
            }
            poll->started_at.store(0);
            poll->rediscover.store(
                poll->for_discovery.load() &&
                (*parsed == KlippyState::READY || *parsed == KlippyState::SHUTDOWN));

            spdlog::info("[Moonraker Client] Klippy state settled: '{}' ({})", state, message);
            queue_klippy_status(json{{"state", state}, {"state_message", message}});
        },
        [poll](const MoonrakerError& err) {
            poll->in_flight.store(false);
            spdlog::debug("[Moonraker Client] Klippy state poll failed: {}", err.message);
        },
        0, /*silent=*/true);
}

MoonrakerClient::~MoonrakerClient() {
    // Set destroying flag FIRST so callbacks see it immediately
    is_destroying_.store(true, std::memory_order_release);

    // Stop health timer before waiting for callbacks (timer fires on event loop thread)
    stop_health_timer();

    // Wait for any in-flight callbacks to finish. Callbacks hold a shared lock;
    // acquiring an exclusive lock here blocks until all shared locks are released.
    // Once acquired, no new callback can start (try_to_lock will fail).
    // The two lines bracket the one wait here with no bound: a log that shows the
    // first and not the second is a callback that never returned.
    spdlog::debug("[Moonraker Client] Destroying: waiting for in-flight callbacks");
    {
        std::unique_lock<std::shared_mutex> lk(callback_lifecycle_mutex_);
    } // Release immediately — just needed to wait for in-flight callbacks
    spdlog::debug("[Moonraker Client] Destroying: callbacks drained");

    // Now safe to reset the guard (no callbacks can be mid-execution). This is the
    // only place it is reset, so resetting it here is what signals object destruction
    // to everything that gates on it: the WS trampolines, which hold a weak_ptr, and
    // SubscriptionGuard and other external holders, which reach it via lifetime_weak().
    destruction_guard_.reset();

    // Disable auto-reconnect BEFORE closing - prevents libhv from attempting
    // reconnection after we've started destruction (avoids stderr "No route to host")
    setReconnect(nullptr);

    // NOTE: We intentionally do NOT reassign onopen/onmessage/onclose to no-ops here.
    // Reassigning the inherited std::function members while the libhv event-loop thread
    // may be mid-invoke frees the running lambda's storage → UAF. The install-once trampolines
    // self-cancel safely: destruction_guard_ was reset above (before the base hv::WebSocketClient
    // destructor runs), so any callback firing during teardown sees dg.expired() and bails before
    // touching `this`.

    // Under state_callback_mutex_ like every other write. Being in the destructor
    // is not an excuse to skip it: set_connection_state() copies this member on
    // the libhv event loop thread, and that thread is still alive here — the base
    // hv::WebSocketClient destructor, which stops the loop, has not run yet.
    // Holding the lock cannot deadlock, since the reader only copies under it and
    // invokes the callback after releasing.
    {
        std::lock_guard<std::mutex> lock(state_callback_mutex_);
        state_change_callback_ = nullptr;
    }

    // Pending requests are dropped without invoking error callbacks.
    // During destruction, callback targets (UI panels, file providers, etc.) may
    // already be destroyed — invoking them would be use-after-free.
    // The tracker_'s default destructor will clear the map automatically.

    // Clear method callbacks safely. Lambdas in this map may capture shared_ptrs
    // to objects (e.g. NoiseCheckCollector) whose destructors call
    // unregister_method_callback(). By moving the map to a local first, the member
    // is empty when those destructors fire, so unregister finds nothing and returns
    // harmlessly. The mutex is safe here since we're on the main thread and not
    // in static destruction (we got here through normal Application::shutdown()).
    if (callbacks_mutex_.try_lock()) {
        decltype(method_callbacks_) doomed_callbacks = std::move(method_callbacks_);
        method_callbacks_.clear();
        callbacks_mutex_.unlock();
        // doomed_callbacks destructs here - lambda destructors may call unregister,
        // but method_callbacks_ is now empty so they'll no-op
    }
}

void MoonrakerClient::set_last_url(const std::string& url) {
    std::lock_guard<std::mutex> lock(reconnect_mutex_);
    last_url_ = url;
}

void MoonrakerClient::set_connection_state(ConnectionState new_state) {
    ConnectionState old_state = connection_state_.exchange(new_state);
    if (!watch_only_.load(std::memory_order_acquire)) {
        helix::telemetry_context::conn_state.publish(static_cast<int>(new_state));
    }

    if (old_state != new_state) {
        const char* state_names[] = {"DISCONNECTED", "CONNECTING", "CONNECTED", "RECONNECTING",
                                     "FAILED"};
        spdlog::debug("[Moonraker Client] Connection state: {} -> {}",
                      state_names[static_cast<int>(old_state)],
                      state_names[static_cast<int>(new_state)]);

        // Handle state-specific logic
        if (new_state == ConnectionState::RECONNECTING) {
            if (old_state != ConnectionState::RECONNECTING) {
                reconnect_started_at_.store(steady_ticks_now(), std::memory_order_relaxed);
            }
        }

        // Copy callback under lock to prevent race with destructor clearing it
        // We invoke OUTSIDE the lock so we don't hold mutex during LVGL operations
        std::function<void(ConnectionState, ConnectionState)> callback_copy;
        {
            std::lock_guard<std::mutex> lock(state_callback_mutex_);
            if (state_change_callback_ && !is_destroying_.load()) {
                callback_copy = state_change_callback_;
            }
        }

        // Double-check is_destroying_ AFTER releasing lock but BEFORE invoking callback
        // This catches the race where destructor set the flag between our copy and invocation
        if (callback_copy && !is_destroying_.load()) {
            helix::contain_exceptions("[Moonraker Client] State change callback",
                                      [&] { callback_copy(old_state, new_state); });
        }
    }
}

void MoonrakerClient::disconnect() {
    // Serialize with connect() — both modify callbacks and call close()
    std::lock_guard<std::recursive_mutex> connect_lock(connect_mutex_);

    ConnectionState current_state = connection_state_.load();

    // Only log if we're actually connected/connecting
    if (current_state != ConnectionState::DISCONNECTED &&
        current_state != ConnectionState::FAILED) {
        spdlog::debug("[Moonraker Client] Disconnecting from WebSocket server");
    }

    // Arm a short suppression window so the close that THIS intentional disconnect
    // triggers does not produce a "connection lost / reconnecting" toast. on_ws_close()
    // checks is_disconnect_modal_suppressed() to gate the reconnect side-effects.
    // Nothing here cancels the close callback, so suppressing its side effects is the
    // only way an intentional disconnect stays quiet.
    suppress_disconnect_modal(2000);

    // Disable auto-reconnect before closing, so libhv does not immediately undo the
    // close() below with a retry.
    setReconnect(nullptr);

    // Do NOT replace onopen/onmessage/onclose with no-op lambdas here. Reassigning an
    // inherited std::function that the event loop thread may be mid-call on frees the
    // running lambda's storage. The trampolines are installed once and stay installed
    // for the life of the client; a later connect() reuses them as they are.

    // Wait for any in-flight callbacks to finish before we modify shared state.
    // Callbacks hold a shared lock; acquiring exclusive waits until they complete.
    //
    // Bounded, unlike the destructor's drain. Callers reach this from the UI
    // thread (printer switch, wizard, force_reconnect), and blocking that thread
    // forever is a lit screen that ignores touch — a failure the watchdog cannot
    // even see, because the process is still alive and merely parked in
    // pthread_rwlock_wrlock.
    //
    // It is also the backstop for re-entry. A caller that already holds this
    // mutex shared and then reaches disconnect() self-deadlocks outright, since
    // std::shared_mutex is neither recursive nor upgradeable. on_ws_message()
    // defers its disconnect on an oversized frame for that reason; the bound
    // keeps any caller that does not to a logged stall rather than a dead event
    // loop.
    //
    // A callback still running after this long is wedged, not slow, and blocking
    // on it forever is the worse failure either way.
    //
    // On timeout the drain gives up and disconnect() proceeds while that callback is
    // still running — and nothing below stops it. The trampolines gate only on
    // destruction_guard_ (reset in the destructor), callback_lifecycle_mutex_ and
    // is_destroying_; disconnect() changes none of the three, so a callback that
    // outlasts the drain keeps running straight through the close() below and a
    // dispatch arriving afterwards is admitted as usual. The error log is the only
    // signal that happened, which is why it is an error rather than a silent carry-on.
    if (!helix::drain_shared_holders(callback_lifecycle_mutex_, kCallbackDrainTimeout)) {
        spdlog::error("[Moonraker Client] In-flight callbacks still running after {}ms — "
                      "proceeding with disconnect anyway",
                      kCallbackDrainTimeout.count());
    }

    // Stop the timer and close. A successful drain means no callback is running at
    // this point; a timed-out drain means one still is, and close() races it.
    // stop_reconnect false: the setReconnect(nullptr) above is the clear, and this
    // call has nothing left to do but close the channel, on the loop thread.
    stop_health_timer();
    close(false);

    // Clean up any pending requests (invokes error callbacks)
    tracker_.cleanup_all();
    stop_klippy_state_poll("disconnect");

    // Reset discovery state for next connection
    discovery_.reset_identified();
    discovery_.reset_completion();

    // Reset connection state
    set_connection_state(ConnectionState::DISCONNECTED);
}

void MoonrakerClient::force_reconnect() {
    spdlog::info("[Moonraker Client] Force reconnect requested - full state reset");

    // Copy stored connection info under lock
    std::string url;
    helix::SharedCallback<void()> on_connected;
    helix::SharedCallback<void()> on_disconnected;
    helix::SharedCallback<void()> on_discovery_complete;
    {
        std::lock_guard<std::mutex> lock(reconnect_mutex_);
        url = last_url_;
        on_connected = last_on_connected_;
        on_disconnected = last_on_disconnected_;
        on_discovery_complete = last_discovery_complete_;
    }

    // Verify we have stored connection info
    if (url.empty()) {
        spdlog::warn(
            "[Moonraker Client] force_reconnect() called but no previous connection info - "
            "call connect() first");
        return;
    }

    // 1. Disconnect cleanly (clears pending requests, resets state)
    disconnect();

    // 2. Connect using stored URL and callbacks
    int result = connect(url.c_str(), on_connected, on_disconnected);
    if (result != 0) {
        spdlog::error("[Moonraker Client] force_reconnect() connect failed: {}", result);
        return;
    }

    // 3. Re-run discovery if we have a stored callback
    //    Note: discover_printer() is typically called in on_connected callback,
    //    so it will be triggered automatically. But if the caller wants explicit
    //    discovery, we provide the mechanism.
    spdlog::debug("[Moonraker Client] force_reconnect() complete - connection initiated");
}

int MoonrakerClient::connect(const char* url, helix::SharedCallback<void()> on_connected,
                             helix::SharedCallback<void()> on_disconnected) {
    // Serialize concurrent connect() calls — the close/callback-setup/open sequence
    // is not atomic and concurrent callers race on libhv internal state.
    std::lock_guard<std::recursive_mutex> connect_lock(connect_mutex_);

    // The previous session is replaced inside open(), on the loop thread: the dial
    // it posts closes the current channel first, in queue order behind any dial a
    // caller already posted. open() refuses a stopped loop or an unresolvable host
    // before it posts anything; that path still replaces the session, with nothing.

    // Apply connection timeout to libhv (must be called before open())
    setConnectTimeout(static_cast<int>(connection_timeout_ms_));

    spdlog::debug("[Moonraker Client] WebSocket connecting to {}", url);
    set_connection_state(ConnectionState::CONNECTING);
    connection_generation_.fetch_add(1);

    // Anchor the initial-connection window. libhv's auto-reconnect re-enters its
    // own startConnect(), never this function, so this timestamp stays put for
    // the whole never-connected streak — which is exactly what we want to
    // measure. A fresh connect() (new host, wizard, force_reconnect) re-arms it.
    connect_started_at_.store(steady_ticks_now(), std::memory_order_relaxed);
    initial_failure_notified_.store(false, std::memory_order_relaxed);
    last_connect_failure_.store(ConnectFailureKind::Unknown, std::memory_order_relaxed);

    // Install the inherited libhv callbacks exactly ONCE. Reassigning onopen/onmessage/
    // onclose per connect() races the libhv event-loop thread, which may be mid-invoke on
    // the old std::function — freeing its heap storage under the running lambda → UAF
    // (bundle UK9QCFY3). The install-once trampolines forward to on_ws_open/on_ws_message/
    // on_ws_close, which read per-connect state from last_url_/last_on_connected_/
    // last_on_disconnected_ (stored below under reconnect_mutex_) instead of captures.
    // Guarded by the already-held connect_mutex_.
    if (!ws_callbacks_installed_) {
        install_ws_callbacks();
        ws_callbacks_installed_ = true;
    }

    // WebSocket ping (keepalive) - use configured interval
    setPingInterval(static_cast<int>(keepalive_interval_ms_));

    // Automatic reconnection with exponential backoff - use configured values
    apply_reconnect_settings();

    // Store connection info for force_reconnect() AND for the install-once trampolines,
    // which snapshot these (under reconnect_mutex_) on every invocation rather than
    // capturing the per-connect callbacks/url by value.
    {
        std::lock_guard<std::mutex> lock(reconnect_mutex_);
        last_url_ = url ? url : "";
        last_on_connected_ = on_connected;
        last_on_disconnected_ = on_disconnected;
    }

    // Connect
    http_headers headers;
    headers["User-Agent"] = HELIX_USER_AGENT;
    // The upgrade bypasses the request hook, and the previous printer's key must not
    // survive into a connection to another one. The handshake dumps this request on the
    // loop thread, so the header is written there too: through open()'s merge when
    // there is a key, and ahead of open() when there is none. The request is captured,
    // not this: a client destroyed before the loop runs the erase must not be touched.
    const std::string key = api_key_for_connect(url ? url : "");
    if (!key.empty()) {
        headers[helix::moonraker_auth::kApiKeyHeader] = key;
    } else {
        const HttpRequestPtr upgrade_request = upgrade_request_;
        loop()->runInLoop([upgrade_request]() {
            upgrade_request->headers.erase(helix::moonraker_auth::kApiKeyHeader);
        });
    }
    const int result = open(url, headers);
    if (result != 0) {
        close();
    }
    return result;
}

void MoonrakerClient::apply_reconnect_settings() {
    reconn_setting_t reconn;
    reconn_setting_init(&reconn);
    reconn.min_delay = reconnect_min_delay_ms_;
    reconn.max_delay = reconnect_max_delay_ms_;
    reconn.delay_policy = 2; // Exponential backoff
    setReconnect(&reconn);
}

void MoonrakerClient::set_auto_reconnect(bool enabled) {
    if (enabled) {
        apply_reconnect_settings();
    } else {
        setReconnect(nullptr);
    }
}

void MoonrakerClient::set_connection_callbacks(helix::SharedCallback<void()> on_connected,
                                               helix::SharedCallback<void()> on_disconnected) {
    std::lock_guard<std::mutex> lock(reconnect_mutex_);
    last_on_connected_ = std::move(on_connected);
    last_on_disconnected_ = std::move(on_disconnected);
}

void MoonrakerClient::install_ws_callbacks() {
    // Each trampoline captures ONLY [this, dg] — a weak_ptr to destruction_guard_, which
    // is reset only in the destructor. CRITICAL ordering: dg.lock() is checked FIRST,
    // before any `this` deref, so a callback firing during the hv::WebSocketClient base-class
    // destructor (after destruction_guard_.reset()) bails without touching destroyed members.
    onopen = [this, dg = std::weak_ptr<bool>(destruction_guard_)]() {
        // libhv owns this loop thread, so its signal stack is installed from
        // the first callback that runs on it: onopen, or onclose when the
        // connection never comes up.
        helix::install_thread_altstack();
        // Liveness check that never dereferences `this`: a null lock() means the destructor
        // already ran (it resets destruction_guard_ before the base-class dtor). See above.
        auto live = dg.lock();
        if (!live)
            return;
        helix::contain_exceptions("[Moonraker Client] onopen trampoline", [&] {
            std::shared_lock<std::shared_mutex> lk(callback_lifecycle_mutex_, std::try_to_lock);
            if (!lk.owns_lock() || is_destroying_.load(std::memory_order_acquire))
                return;
            on_ws_open();
        });
    };

    onmessage = [this, dg = std::weak_ptr<bool>(destruction_guard_)](const std::string& msg) {
        // Liveness check that never dereferences `this`: a null lock() means the destructor
        // already ran (it resets destruction_guard_ before the base-class dtor). See above.
        auto live = dg.lock();
        if (!live)
            return;
        helix::contain_exceptions("[Moonraker Client] onmessage trampoline", [&] {
            std::shared_lock<std::shared_mutex> lk(callback_lifecycle_mutex_, std::try_to_lock);
            if (!lk.owns_lock() || is_destroying_.load(std::memory_order_acquire))
                return;
            on_ws_message(msg);
        });
    };

    onclose = [this, dg = std::weak_ptr<bool>(destruction_guard_)]() {
        helix::install_thread_altstack();
        // Liveness check that never dereferences `this`: a null lock() means the destructor
        // already ran (it resets destruction_guard_ before the base-class dtor). See above.
        auto live = dg.lock();
        if (!live)
            return;
        helix::contain_exceptions("[Moonraker Client] onclose trampoline", [&] {
            std::shared_lock<std::shared_mutex> lk(callback_lifecycle_mutex_, std::try_to_lock);
            if (!lk.owns_lock() || is_destroying_.load(std::memory_order_acquire))
                return;
            on_ws_close();
        });
    };
}

void MoonrakerClient::on_ws_open() {
    // Snapshot per-connect callback + url; the install-once trampoline no longer captures them.
    helix::SharedCallback<void()> on_connected;
    std::string url_owned;
    {
        std::lock_guard<std::mutex> lk(reconnect_mutex_);
        on_connected = last_on_connected_;
        url_owned = last_url_;
    }

    // Note: getHttpResponse() available here if needed for upgrade response inspection
    spdlog::debug("[Moonraker Client] WebSocket connected to {}", url_owned);

    // Check if this is a reconnection (was_connected_ is true from previous session)
    // Emit RECONNECTED event BEFORE updating was_connected_
    if (was_connected_.load()) {
        emit_event(moonraker_event::reconnected());
    }

    was_connected_ = true;
    set_connection_state(ConnectionState::CONNECTED);

    // Start periodic health checks (timeout detection, reconnect staleness)
    start_health_timer();

    // Reset notification flags on successful connection
    if (!watch_only_.load(std::memory_order_acquire)) {
        reset_notification_flags();
    }
    // The initial connection this escalation tracks has been achieved. Only
    // connect() re-arms it (new host, wizard, force_reconnect); libhv's own
    // auto-reconnect never re-enters connect(), so a session that came up and
    // later dies must not re-fire the never-connected notification with an
    // elapsed time measured from the original connect() — that window belongs
    // to the health timer's stall check.
    initial_failure_notified_.store(true, std::memory_order_relaxed);

    invoke_connected_callback(on_connected, "WebSocket opened");
}

void MoonrakerClient::on_ws_message(const std::string& msg) {
    // Snapshot per-connect callbacks; the install-once trampoline no longer captures them.
    helix::SharedCallback<void()> on_connected;
    helix::SharedCallback<void()> on_disconnected;
    {
        std::lock_guard<std::mutex> lk(reconnect_mutex_);
        on_connected = last_on_connected_;
        on_disconnected = last_on_disconnected_;
    }

    // DEBUG: Log every raw message received to diagnose AD5M WebSocket issue
    spdlog::trace("[Moonraker Client] onmessage received {} bytes", msg.size());

    try {
        // Validate message size to prevent memory exhaustion
        static constexpr size_t kMaxMessageSize = 5 * 1024 * 1024; // 5 MB
        if (msg.size() > kMaxMessageSize) {
            spdlog::error("[Moonraker Client] Message too large: {} bytes (max: {})", msg.size(),
                          kMaxMessageSize);

            // The dropped reply is reported, so a request that then fails has a cause on screen.
            emit_event(MoonrakerEvent::translatable(
                MoonrakerEventType::MESSAGE_OVERSIZED,
                TR_NOOP("Received oversized data from printer ({} bytes). "
                        "This may indicate a communication error."),
                {std::to_string(msg.size())}, true));

            // Drop the frame and keep the connection. A frame is complete when it
            // arrives, so the stream stays in sync, and the oversized one is usually
            // Moonraker's valid reply to a large request: the request it answered
            // times out and fails like any other. Disconnecting here would also
            // switch off auto-reconnect, leaving the screen offline until restart.
            return;
        }

        // Check for timed out requests on each message (opportunistic cleanup)
        process_timeouts();

        // DEBUG: Log large messages to help diagnose history issue
        if (msg.size() > 50000) {
            spdlog::debug("[Moonraker Client] Received large message: {} bytes", msg.size());
        }

        // Parse JSON message, into the block the frame consumers share. Nothing writes to it
        // once the callbacks below have run: another thread may be reading it.
        const auto message = std::make_shared<json>();
        json& j = *message;
        try {
            j = json::parse(msg);
        } catch (const json::parse_error& e) {
            // Moonraker without orjson writes a NaN sensor reading as a bare NaN;
            // read it as null rather than dropping every other field in the frame.
            std::string repaired;
            if (json_util::nonfinite_literals_to_null(msg, repaired)) {
                j = json::parse(repaired, nullptr, false);
            }
            if (j.is_null() || j.is_discarded()) {
                LOG_ERROR_INTERNAL("[Moonraker Client] JSON parse error: {}", e.what());
                if (!watch_only_.load(std::memory_order_acquire)) {
                    TelemetryManager::instance().record_error(
                        "websocket", "parse_error", fmt::format("JSON parse: {}", e.what()));
                }
                return;
            }
            spdlog::trace("[Moonraker Client] Read non-finite numbers in a frame as null");
        }

        // Route responses with request IDs through the tracker
        if (helix::json_util::has_member(j, "id")) {
            tracker_.route_response(
                j, [this](const MoonrakerEvent& evt) { emit_event(evt); },
                []() { return AbortManager::instance().is_handling_shutdown(); });
        }

        // Handle notifications (no request ID)
        if (helix::json_util::has_member(j, "method")) {
            // Validate 'method' field type
            if (!j["method"].is_string()) {
                LOG_ERROR_INTERNAL("[Moonraker Client] Invalid 'method' type in notification: {}",
                                   j["method"].type_name());
                return;
            }

            std::string method = j["method"].get<std::string>();

            // Copy callbacks to invoke (to avoid holding lock during callback execution)
            std::vector<helix::SharedCallback<void(const NotificationPtr&)>> frame_callbacks;
            std::vector<helix::SharedCallback<void(const json&)>> callbacks_to_invoke;

            {
                std::lock_guard<std::mutex> lock(callbacks_mutex_);

                // Printer status updates (most common)
                if (method == "notify_status_update" || method == "notify_filelist_changed") {
                    // Copy all notify callbacks from map
                    frame_callbacks.reserve(notify_callbacks_.size());
                    for (const auto& [id, cb] : notify_callbacks_) {
                        frame_callbacks.push_back(cb);
                    }
                }

                // Method-specific persistent callbacks
                auto method_it = method_callbacks_.find(method);
                if (method_it != method_callbacks_.end()) {
                    for (auto& [handler_name, cb] : method_it->second) {
                        callbacks_to_invoke.push_back(cb);
                    }
                }
            } // Release lock

            // Parse bed mesh updates before invoking user callbacks
            if (method == "notify_status_update" && helix::json_util::has_member(j, "params") &&
                j["params"].is_array() && !j["params"].empty()) {
                const json& params = j["params"][0];
                if (const json* bed_mesh = helix::json_util::find_object(params, "bed_mesh")) {
                    parse_bed_mesh(*bed_mesh);
                }
                // Before the callbacks deliver the frame: a pending snapshot replay
                // either strips its fields or is delivered before it.
                snapshot_freshness_.note_live(params);
            }

            // Invoke callbacks outside lock to prevent deadlock
            const auto invoke = [&method](const auto& cb, const auto& arg) {
                // Defense-in-depth: a moved-from or empty std::function in the
                // registration map would SIGSEGV on invocation (#765 class).
                if (!cb)
                    return;
                try {
                    cb(arg);
                } catch (const std::exception& e) {
                    LOG_ERROR_INTERNAL("[Moonraker Client] Callback for {} threw exception: {}",
                                       method, e.what());
                } catch (...) {
                    LOG_ERROR_INTERNAL("[Moonraker Client] Callback for {} threw unknown exception",
                                       method);
                }
            };
            const NotificationPtr frame = message;
            for (const auto& cb : frame_callbacks) {
                invoke(cb, frame);
            }
            for (const auto& cb : callbacks_to_invoke) {
                invoke(cb, *frame);
            }

            handle_klippy_notification(method, on_connected, on_disconnected);
        }
    } catch (const std::exception& e) {
        LOG_ERROR_INTERNAL("[Moonraker Client] onmessage callback threw unexpected exception: {}",
                           e.what());
    } catch (...) {
        LOG_ERROR_INTERNAL("[Moonraker Client] onmessage callback threw unknown exception");
    }
}

void MoonrakerClient::handle_klippy_notification(
    const std::string& method, const helix::SharedCallback<void()>& on_connected,
    const helix::SharedCallback<void()>& on_disconnected) {
    const std::optional<KlippyNotification> klippy =
        classify_klippy_notification(method, discovery_.is_completed());
    if (!klippy) {
        return;
    }

    switch (klippy->kind) {
    case KlippyNotificationKind::Disconnected:
        spdlog::warn("[Moonraker Client] Klipper disconnected from Moonraker");
        break;
    case KlippyNotificationKind::Shutdown:
        spdlog::warn("[Moonraker Client] Klipper entered shutdown state");
        break;
    case KlippyNotificationKind::Ready:
        spdlog::info("[Moonraker Client] Klipper ready");
        stop_klippy_state_poll("Klippy ready");
        break;
    }

    if (!watch_only_.load(std::memory_order_acquire)) {
        get_printer_state().set_klippy_state(klippy->state);
    }

    if (klippy->abandon_requests) {
        tracker_.cleanup_all();
    }
    if (klippy->kind == KlippyNotificationKind::Disconnected &&
        !watch_only_.load(std::memory_order_acquire)) {
        start_klippy_state_poll();
    }

    emit_event(klippy->event);

    if (klippy->kind == KlippyNotificationKind::Disconnected && on_disconnected) {
        helix::contain_exceptions("[Moonraker Client] Disconnection callback", on_disconnected);
    }

    if (klippy->rediscover) {
        spdlog::info("[Moonraker Client] Running discovery after {}", method);
        invoke_connected_callback(on_connected, method.c_str());
    }
}

void MoonrakerClient::on_ws_close() {
    // Snapshot per-connect callback; the install-once trampoline no longer captures it.
    helix::SharedCallback<void()> on_disconnected;
    {
        std::lock_guard<std::mutex> lk(reconnect_mutex_);
        on_disconnected = last_on_disconnected_;
    }

    try {
        spdlog::debug("[Moonraker Client] onclose callback invoked");

        ConnectionState current = connection_state_.load();

        // Best-effort suppression of "connection lost / reconnecting" side-effects when the
        // close was triggered by an intentional teardown (disconnect() arms a short suppress
        // window). The unconditional cleanup below always runs. A rare residual race during
        // change-host-to-unreachable-host may still surface one rate-limited notification —
        // this is accepted.
        const bool suppressed = is_disconnect_modal_suppressed();

        // Cleanup all pending requests (invoke error callbacks) — unconditional.
        tracker_.cleanup_all();
        stop_klippy_state_poll("socket closed");

        // Drop the klippy-state freshness watermark, also unconditionally — this
        // is the one point every close funnels through, intentional teardown and
        // dropped link alike. Klipper's eventtime is monotonic within one host
        // uptime, so a reboot (or a switch to a different printer) restarts it near
        // zero; carrying the old watermark across would make the next session's
        // genuinely-current frames look older than the last session's and be
        // rejected for the life of the process. Touches two POD fields under their
        // own lock, no LVGL: safe from this event-loop thread.
        if (!watch_only_.load(std::memory_order_acquire)) {
            get_printer_state().network_state().reset_klippy_state_freshness();
            // A close the app asked for (a reconnect) reaches no on_disconnected, yet
            // whatever the next session reports is what proves the printer idle.
            get_printer_state().mark_status_unproven();
        }
        // A replay this connection has not run yet is dropped; recording for it
        // would only cost every later frame until the next subscription.
        snapshot_freshness_.stop();
        // After cleanup_all(): the requests it failed can have scheduled a retry.
        discovery_.end_pass();
        discovery_.cancel_retry();

        if (was_connected_) {
            spdlog::warn("[Moonraker Client] WebSocket connection closed");
            // A close inside the suppression window is one this app asked for
            // (disconnect(), an expected Klippy restart), not a dropped link, so it
            // is not reported as an error. connection_stability still counts it.
            if (!suppressed && !watch_only_.load(std::memory_order_acquire)) {
                TelemetryManager::instance().record_error("websocket", "disconnected",
                                                          "connection closed unexpectedly");
            }
            was_connected_ = false;
            // Reset so re-identification + retry-on-klippy-state happen on reconnect
            discovery_.reset_identified();
            discovery_.reset_completion();

            if (!suppressed) {
                // Emit event with rate limiting to prevent spam during reconnect loop. A
                // restart this app asked for drops the link by design; if Moonraker never
                // returns, the outage monitor says so after the same grace.
                if (!watch_only_.load(std::memory_order_acquire) &&
                    !helix::moonraker_liveness::restart_expected() &&
                    !g_already_notified_disconnect.load()) {
                    emit_event(moonraker_event::connection_lost_reconnecting());
                    g_already_notified_disconnect.store(true);
                }

                // Check if this is a reconnection scenario
                if (current != ConnectionState::FAILED) {
                    set_connection_state(ConnectionState::RECONNECTING);
                }

                // Invoke user callback with exception safety
                if (on_disconnected) {
                    helix::contain_exceptions("[Moonraker Client] Disconnection callback",
                                              on_disconnected);
                }
            }
        } else {
            // This runs inside the closing socket's close callback, before libhv
            // closes its fd, so the socket's pending error is still readable.
            int io_error = 0;
            int socket_error = 0;
            if (auto ch = channel_ref()) {
                io_error = ch->error();
                if (connect_failure_reads_socket_error(io_error) && ch->fd() >= 0) {
                    socklen_t len = sizeof(socket_error);
                    if (getsockopt(ch->fd(), SOL_SOCKET, SO_ERROR, &socket_error, &len) != 0) {
                        socket_error = 0;
                    }
                }
            }
            const ConnectFailureKind failure = classify_connect_failure(io_error, socket_error);
            last_connect_failure_.store(failure, std::memory_order_relaxed);
            spdlog::debug("[Moonraker Client] WebSocket connection failed (printer not available, "
                          "io_error={}, so_error={}, kind={})",
                          io_error, socket_error, static_cast<int>(failure));

            // Initial connection failed. NOT suppressed — we want failed-new-host
            // notifications to surface (this is the initial-connection branch, not a
            // reconnect of a previously-established session).
            if (current == ConnectionState::CONNECTING) {
                set_connection_state(ConnectionState::DISCONNECTED);
            }

            // Escalate a connection that has NEVER opened. Both existing
            // escalations are unreachable here: the health timer that owns the
            // stall check is started from on_ws_open(), and that check requires
            // RECONNECTING while this path sets DISCONNECTED. So without this,
            // a stale/wrong host retries silently forever — bundle XRK8KPTF sat
            // in exactly that state, and the only feedback was a disconnected
            // icon that never names the address being dialed.
            //
            // Latched: libhv retries roughly every 3s and re-opening the modal
            // on each one would be unusable. Retries continue regardless, so
            // the app still heals itself if the printer comes up later.
            const auto connect_anchor = connect_started_at_.load(std::memory_order_relaxed);
            if (!initial_failure_notified_.load(std::memory_order_relaxed) && connect_anchor != 0) {
                const auto elapsed = steady_ms_since(connect_anchor);
                if (elapsed > static_cast<long long>(initial_connect_failure_ms_)) {
                    initial_failure_notified_.store(true, std::memory_order_relaxed);

                    std::string endpoint;
                    {
                        std::lock_guard<std::mutex> lk(reconnect_mutex_);
                        endpoint = last_url_;
                    }
                    endpoint = format_ws_endpoint(endpoint);

                    // A watched printer being off is normal, not an error of this app.
                    spdlog::log(watch_only_.load(std::memory_order_acquire) ? spdlog::level::info
                                                                            : spdlog::level::err,
                                "[Moonraker Client] Never reached {} after {}ms — giving up on "
                                "the initial connection (retries continue)",
                                endpoint, elapsed);
                    set_connection_state(ConnectionState::FAILED);
                    // "Check that the printer is powered on and that this
                    // address is correct" is wrong advice when the address is
                    // this machine: HelixScreen is running on the printer, so
                    // it is demonstrably powered on and the address is not in
                    // question — Moonraker is simply not up. The AD5X bundles
                    // TAU4PW4H / 865DXBQ7 are exactly that: instant connection
                    // refusals on 127.0.0.1:7125 for two boots running, and a
                    // dialog telling the user to check the address and offering
                    // to change it.
                    emit_event(MoonrakerEvent::translatable(
                        MoonrakerEventType::CONNECTION_FAILED,
                        helix::is_moonraker_on_same_host(host_of_endpoint(endpoint))
                            ? TR_NOOP("Moonraker is not responding at {}. It runs on this "
                                      "printer, so check that the Klipper and Moonraker "
                                      "services started.")
                            : TR_NOOP("Unable to reach printer at {}. Check that the printer "
                                      "is powered on and that this address is correct."),
                        {endpoint}, true));
                }
            }

            // Call on_disconnected() to notify about connection failure
            // Callers can use their own state tracking (e.g. connection_testing flag)
            // to distinguish initial connection failures from reconnection scenarios
            if (on_disconnected) {
                helix::contain_exceptions("[Moonraker Client] Disconnection callback",
                                          on_disconnected);
            }
        }
    } catch (const std::exception& e) {
        LOG_ERROR_INTERNAL("[Moonraker Client] onclose callback threw unexpected exception: {}",
                           e.what());
    } catch (...) {
        LOG_ERROR_INTERNAL("[Moonraker Client] onclose callback threw unknown exception");
    }
}

SubscriptionId
MoonrakerClient::register_notify_update(helix::SharedCallback<void(const json&)> cb) {
    if (!cb) {
        spdlog::warn("[Moonraker Client] register_notify_update called with null callback");
        return kInvalidSubscriptionId;
    }
    return register_notify_frame(
        [cb = std::move(cb)](const NotificationPtr& notification) { cb(*notification); });
}

SubscriptionId
MoonrakerClient::register_notify_frame(helix::SharedCallback<void(const NotificationPtr&)> cb) {
    if (!cb) {
        spdlog::warn("[Moonraker Client] register_notify_frame called with null callback");
        return kInvalidSubscriptionId;
    }

    SubscriptionId id = next_subscription_id_.fetch_add(1);
    {
        std::lock_guard<std::mutex> lock(callbacks_mutex_);
        notify_callbacks_.emplace(id, std::move(cb));
    }
    spdlog::trace("[Moonraker Client] Registered notify callback with ID {}", id);
    return id;
}

bool MoonrakerClient::unsubscribe_notify_update(SubscriptionId id) {
    if (id == kInvalidSubscriptionId) {
        return false;
    }

    std::lock_guard<std::mutex> lock(callbacks_mutex_);
    auto it = notify_callbacks_.find(id);
    if (it != notify_callbacks_.end()) {
        notify_callbacks_.erase(it);
        spdlog::debug("[Moonraker Client] Unsubscribed notify callback ID {}", id);
        return true;
    }
    spdlog::debug("[Moonraker Client] Unsubscribe failed: notify callback ID {} not found", id);
    return false;
}

void MoonrakerClient::register_event_handler(MoonrakerEventCallback cb) {
    std::lock_guard<std::mutex> lock(event_handler_mutex_);
    event_handler_ = std::move(cb);
    spdlog::debug("[Moonraker Client] Event handler {}",
                  event_handler_ ? "registered" : "unregistered");
}

void MoonrakerClient::suppress_disconnect_modal(uint32_t duration_ms) {
    std::lock_guard<std::mutex> lock(suppress_mutex_);
    suppress_disconnect_modal_until_ =
        std::chrono::steady_clock::now() + std::chrono::milliseconds(duration_ms);
    spdlog::info("[Moonraker Client] Suppressing disconnect modal for {}ms", duration_ms);
}

bool MoonrakerClient::is_disconnect_modal_suppressed() const {
    std::lock_guard<std::mutex> lock(suppress_mutex_);
    return std::chrono::steady_clock::now() < suppress_disconnect_modal_until_;
}

void MoonrakerClient::emit_event(MoonrakerEventType type, const std::string& message, bool is_error,
                                 const std::string& details) {
    emit_event(MoonrakerEvent{type, message, details, is_error});
}

void MoonrakerClient::emit_event(const MoonrakerEvent& evt) {
    MoonrakerEventCallback handler;
    {
        std::lock_guard<std::mutex> lock(event_handler_mutex_);
        handler = event_handler_;
    }

    if (handler) {
        try {
            handler(evt);
        } catch (const std::exception& e) {
            spdlog::error("[Moonraker Client] Event handler threw exception: {}", e.what());
        }
    } else if (watch_only_.load(std::memory_order_acquire)) {
        // A watched printer's events are the dashboard's to show, through its own state.
        spdlog::debug("[Moonraker Event] {}: {}", static_cast<int>(evt.type), evt.message);
    } else {
        // No handler registered - just log the event
        if (evt.is_error) {
            spdlog::error("[Moonraker Event] {}: {}", static_cast<int>(evt.type), evt.message);
        } else {
            spdlog::warn("[Moonraker Event] {}: {}", static_cast<int>(evt.type), evt.message);
        }
    }
}

void MoonrakerClient::dispatch_status_update(const json& status, bool from_cached_snapshot,
                                             bool whole_objects) {
    // A live dispatch is one of the writes a pending snapshot replay must not undo.
    if (!from_cached_snapshot) {
        snapshot_freshness_.note_live(status);
    }
    deliver_status(status, from_cached_snapshot, whole_objects);
}

void MoonrakerClient::replay_status_snapshot(const json& status, uint64_t generation) {
    snapshot_freshness_.deliver_replay(generation, status, [this](const json& fresh) {
        deliver_status(fresh, /*from_cached_snapshot=*/true, /*whole_objects=*/true);
    });
}

void MoonrakerClient::deliver_status(const json& status, bool from_cached_snapshot,
                                     bool whole_objects) {
    // Parse bed mesh data before dispatching (mirrors WebSocket handler behavior)
    // This ensures bed mesh is populated on initial subscription response,
    // not just on subsequent notify_status_update messages
    if (const json* bed_mesh = json_util::find_object(status, "bed_mesh")) {
        parse_bed_mesh(*bed_mesh);
        // NOTE: Do NOT set build_volume from mesh bounds here!
        // Mesh bounds represent the probe area, not bed dimensions.
        // Actual bed dimensions come from stepper config in moonraker_api_motion.cpp.
    }

    // Extract kinematics type from toolhead data (for printer detection)
    if (const json* toolhead = json_util::find_object(status, "toolhead")) {
        if (auto found = json_util::read_field<std::string>(*toolhead, "kinematics")) {
            auto kinematics = std::move(*found);
            discovery_.modify_hardware(
                [&](PrinterDiscovery& hw) { hw.set_kinematics(kinematics); });
            spdlog::debug("[Moonraker Client] Kinematics type: {}", kinematics);
        }
    }

    const NotificationPtr notification = std::make_shared<const json>(
        make_status_notification(status, from_cached_snapshot, whole_objects));

    // Dispatch to all registered callbacks
    // Two-phase: copy under lock, invoke outside to avoid deadlock
    std::vector<helix::SharedCallback<void(const NotificationPtr&)>> callbacks_copy;
    {
        std::lock_guard<std::mutex> lock(callbacks_mutex_);
        callbacks_copy.reserve(notify_callbacks_.size());
        for (const auto& [id, cb] : notify_callbacks_) {
            callbacks_copy.push_back(cb);
        }
    }

    // Each callback is wrapped in try/catch, as on_ws_message wraps the live path's:
    // replay_status_snapshot delivers the discovery snapshot synchronously on the main
    // thread, where an unhandled exception unwinds through run_main_loop into main()'s
    // top-level catch and exits the app, which the watchdog then restarts into the same
    // crash.
    for (const auto& cb : callbacks_copy) {
        if (!cb)
            continue;
        try {
            cb(notification);
        } catch (const std::exception& e) {
            LOG_ERROR_INTERNAL(
                "[Moonraker Client] dispatch_status_update callback threw exception: {}", e.what());
            if (!watch_only_.load(std::memory_order_acquire)) {
                TelemetryManager::instance().record_error("websocket", "status_dispatch_exception",
                                                          e.what());
            }
        } catch (...) {
            LOG_ERROR_INTERNAL(
                "[Moonraker Client] dispatch_status_update callback threw unknown exception");
        }
    }

    on_status_delivered(*notification);

    spdlog::trace(
        "[Moonraker Client] Dispatched status update to {} callbacks (has print_stats: {})",
        callbacks_copy.size(), helix::json_util::has_member(status, "print_stats"));
}

void MoonrakerClient::register_method_callback(const std::string& method,
                                               const std::string& handler_name,
                                               helix::SharedCallback<void(const json&)> cb) {
    std::lock_guard<std::mutex> lock(callbacks_mutex_);
    auto it = method_callbacks_.find(method);
    if (it == method_callbacks_.end()) {
        spdlog::debug("[Moonraker Client] Registering new method callback: {} (handler: {})",
                      method, handler_name);
        std::map<std::string, helix::SharedCallback<void(const json&)>> handlers;
        handlers.insert({handler_name, cb});
        method_callbacks_.insert({method, handlers});
    } else {
        spdlog::debug("[Moonraker Client] Adding handler to existing method {}: {}", method,
                      handler_name);
        it->second.insert({handler_name, cb});
    }
}

bool MoonrakerClient::unregister_method_callback(const std::string& method,
                                                 const std::string& handler_name) {
    // During destruction, method_callbacks_ may already be cleared or mid-destruction.
    // Skip the erase to avoid use-after-free on the map's internal tree.
    if (is_destroying_.load()) {
        return false;
    }
    std::lock_guard<std::mutex> lock(callbacks_mutex_);
    auto method_it = method_callbacks_.find(method);
    if (method_it == method_callbacks_.end()) {
        spdlog::debug("[Moonraker Client] Unregister failed: method '{}' not found", method);
        return false;
    }

    auto handler_it = method_it->second.find(handler_name);
    if (handler_it == method_it->second.end()) {
        spdlog::debug(
            "[Moonraker Client] Unregister failed: handler '{}' not found for method '{}'",
            handler_name, method);
        return false;
    }

    method_it->second.erase(handler_it);
    spdlog::debug("[Moonraker Client] Unregistered handler '{}' from method '{}'", handler_name,
                  method);

    // Clean up empty method entries to avoid memory leaks
    if (method_it->second.empty()) {
        method_callbacks_.erase(method_it);
        spdlog::debug("[Moonraker Client] Removed empty method entry for '{}'", method);
    }

    return true;
}

// libhv's WebSocketClient::send only checks `channel != NULL`, NOT the WS
// protocol state. Sending while the channel exists but state ∈ {CONNECTING,
// WS_UPGRADING, WS_CLOSED} writes WS frame bytes into the wrong phase of the
// underlying TCP stream — Moonraker silently drops the malformed bytes and the
// request sits pending until 60 s timeout (or never, if the panel cleared its
// in-flight flag and stopped expecting a response). Surfaced as #909 (K2 Plus
// startup race: get_directory issued before onopen → request lost, panel stuck
// in refresh_in_flight_ for hours, no timeout warning fired because the timer
// was scheduled but the request wasn't where the timer expected).
//
// Fail fast unless our connection_state_ is CONNECTED — that flag flips ONLY
// in the onopen callback after WS_OPENED, and back out on disconnect/close.
bool MoonrakerClient::ready_to_send(const char* method) const {
    auto state = connection_state_.load(std::memory_order_acquire);
    if (state == ConnectionState::CONNECTED) {
        return true;
    }
    spdlog::debug("[Moonraker Client] Refusing send for '{}' — connection_state={}",
                  method ? method : "?", static_cast<int>(state));
    return false;
}

int MoonrakerClient::send_jsonrpc(const std::string& method) {
    if (!ready_to_send(method.c_str())) {
        return -1;
    }
    return tracker_.send_fire_and_forget(*this, method, json());
}

int MoonrakerClient::send_jsonrpc(const std::string& method, const json& params) {
    if (!ready_to_send(method.c_str())) {
        return -1;
    }
    return tracker_.send_fire_and_forget(*this, method, params);
}

RequestId MoonrakerClient::send_jsonrpc(const std::string& method, const json& params,
                                        helix::SharedCallback<void(const json&)> cb) {
    // Forward to new overload with null error callback
    return send_jsonrpc(method, params, cb, nullptr, 0);
}

RequestId MoonrakerClient::send_jsonrpc(const std::string& method, const json& params,
                                        helix::SharedCallback<void(const json&)> success_cb,
                                        helix::SharedCallback<void(const MoonrakerError&)> error_cb,
                                        uint32_t timeout_ms, bool silent,
                                        std::optional<rpc_error_policy::CallerIntent> intent) {
    if (!ready_to_send(method.c_str())) {
        // Invoke error callback synchronously so callers (panels with
        // in_flight flags, etc.) see immediate failure instead of a stuck
        // request that never times out (#909).
        if (error_cb) {
            try {
                error_cb(MoonrakerError::connection_lost_unsent(method));
            } catch (const std::exception& e) {
                spdlog::error("[Moonraker Client] Pre-send error cb for '{}' threw: {}", method,
                              e.what());
            }
        }
        return kInvalidRequestId;
    }
    return tracker_.send(*this, method, params, success_cb, error_cb, timeout_ms, silent, intent);
}

int MoonrakerClient::gcode_script(const std::string& gcode) {
    // Transmitted VERBATIM — see moonraker_gcode_guards.h.
    json params = {{"script", gcode}};
    int result = send_jsonrpc("printer.gcode.script", params);
    // send() returns bytes sent (positive) on success, negative on error.
    // Normalize to match API contract: 0 = success, negative = error.
    return result < 0 ? result : 0;
}

void MoonrakerClient::get_gcode_store(
    int count, std::function<void(const std::vector<GcodeStoreEntry>&)> on_success,
    helix::SharedCallback<void(const MoonrakerError&)> on_error) {
    json params = {{"count", count}};

    send_jsonrpc(
        "server.gcode_store", params,
        [on_success](const json& response) {
            std::vector<GcodeStoreEntry> entries;

            // Parse response: {"result": {"gcode_store": [...]}}
            if (const json* gcode_store = json_util::find_path(response, "result", "gcode_store")) {
                const auto& store = *gcode_store;
                entries.reserve(store.size());

                for (const auto& item : store) {
                    GcodeStoreEntry entry;
                    entry.message = item.value("message", "");
                    entry.time = item.value("time", 0.0);
                    entry.type = item.value("type", "response");
                    entries.push_back(entry);
                }
            }

            if (on_success) {
                on_success(entries);
            }
        },
        on_error);
}

TemperatureStore MoonrakerClient::parse_temperature_store(const json& result) {
    TemperatureStore store;
    if (!result.is_object()) {
        return store;
    }

    // Each entry is a sensor name → {temperatures:[], targets:[], powers:[]}.
    // Any array may be absent (a temperature_sensor has no targets/powers).
    json_util::for_each_member(result, [&](const std::string& key, const json& series_json) {
        if (!series_json.is_object()) {
            return;
        }
        TemperatureStoreSeries series;
        auto load_array = [&series_json](const char* field, std::vector<float>& out) {
            if (const json* found = json_util::find_array(series_json, field)) {
                const auto& arr = *found;
                out.reserve(arr.size());
                for (const auto& v : arr) {
                    if (v.is_number()) {
                        out.push_back(v.get<float>());
                    }
                }
            }
        };
        load_array("temperatures", series.temperatures);
        load_array("targets", series.targets);
        load_array("powers", series.powers);
        store.emplace(key, std::move(series));
    });

    return store;
}

void MoonrakerClient::get_temperature_store(
    std::function<void(const TemperatureStore&)> on_success,
    helix::SharedCallback<void(const MoonrakerError&)> on_error) {
    json params = {{"include_monitors", false}};

    send_jsonrpc(
        "server.temperature_store", params,
        [on_success](const json& response) {
            TemperatureStore store;
            if (const json* result = json_util::find_member(response, "result")) {
                store = parse_temperature_store(*result);
            }
            if (on_success) {
                on_success(store);
            }
        },
        on_error);
}

void MoonrakerClient::invoke_connected_callback(const helix::SharedCallback<void()>& cb,
                                                const char* cause) {
    if (cb) {
        helix::contain_exceptions(fmt::format("[Moonraker Client] {} callback", cause), cb);
    }

    // Fan out to any registered observers. Copy under lock to avoid holding the
    // mutex while user code runs.
    std::vector<std::pair<std::string, helix::SharedCallback<void()>>> observers_copy;
    {
        std::lock_guard<std::mutex> lock(connected_observers_mutex_);
        observers_copy.reserve(connected_observers_.size());
        for (const auto& [name, fn] : connected_observers_) {
            observers_copy.emplace_back(name, fn);
        }
    }
    for (auto& [name, fn] : observers_copy) {
        if (!fn)
            continue;
        helix::contain_exceptions(fmt::format("[Moonraker Client] {} observer '{}'", cause, name),
                                  fn);
    }
}

void MoonrakerClient::add_connected_observer(const std::string& handler_name,
                                             helix::SharedCallback<void()> cb) {
    bool fire_immediately = false;
    helix::SharedCallback<void()> immediate_cb;
    {
        std::lock_guard<std::mutex> lock(connected_observers_mutex_);
        connected_observers_[handler_name] = cb;
        if (connection_state_.load(std::memory_order_acquire) == ConnectionState::CONNECTED) {
            fire_immediately = true;
            immediate_cb = cb;
        }
    }
    if (fire_immediately && immediate_cb) {
        // Already-connected handshake: fire on the caller's thread (typically
        // the main/UI thread). Observers that need to touch LVGL should defer
        // via UpdateQueue / AsyncLifetimeGuard::bg_cb themselves.
        helix::contain_exceptions(
            fmt::format("[Moonraker Client] connected observer '{}' immediate-fire", handler_name),
            immediate_cb);
    }
}

bool MoonrakerClient::remove_connected_observer(const std::string& handler_name) {
    std::lock_guard<std::mutex> lock(connected_observers_mutex_);
    return connected_observers_.erase(handler_name) > 0;
}

void MoonrakerClient::discover_printer(
    helix::SharedCallback<void()> on_complete,
    helix::SharedCallback<void(const std::string& reason)> on_error) {
    // Store callback for force_reconnect()
    {
        std::lock_guard<std::mutex> lock(reconnect_mutex_);
        last_discovery_complete_ = on_complete;
    }

    discovery_.start(on_complete, on_error);
}

// Discovery methods (continue_discovery, complete_discovery_subscription, parse_objects,
// parse_bed_mesh) moved to MoonrakerDiscoverySequence
// Request tracking methods (check_request_timeouts, cleanup_pending_requests) moved to
// MoonrakerRequestTracker
// cancel_request() is now an inline delegation in the header
