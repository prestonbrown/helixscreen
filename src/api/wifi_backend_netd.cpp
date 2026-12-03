// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "wifi_backend_netd.h"

#include "helix_thread.h"
#include "log_redact.h"
#include "spdlog/spdlog.h"
#include "wifi_ui_utils.h"

#if !defined(__APPLE__) && !defined(__ANDROID__)
// ============================================================================
// Linux Implementation: netd line-protocol client
// ============================================================================

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <fstream>
#include <future>
#include <poll.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

namespace {

// Snapshot values are raw strings; a missing or malformed SIGNAL reads as 0
// (absent), never as garbage.
int parse_signal_percent(const std::string& text) {
    if (text.empty())
        return 0;
    char* end = nullptr;
    const long dbm = std::strtol(text.c_str(), &end, 10);
    if (end == text.c_str())
        return 0;
    return wifi_signal_percent_from_dbm(static_cast<int>(dbm));
}

// The first token of a wire command ("SCAN", "CONNECT_WIFI", ...). Commands
// are logged by NAME only — a CONNECT_WIFI line carries base64 ssid/psk,
// which is decodable PII and must never reach a log.
std::string command_name(const std::string& cmd) {
    const size_t space = cmd.find(' ');
    return cmd.substr(0, space);
}

// Production MAC source for the injectable reader: resolve the netdev through
// the sysfs probe — never a hardcoded name; iface is filled even when the link
// is down — then read the address through the shared, redaction-aware helper.
std::string default_mac_reader() {
    const helix::ui::wifi::OsWifiLink link = helix::ui::wifi::probe_os_wifi_link();
    if (link.iface.empty())
        return std::string();
    return helix::ui::wifi::wifi_get_device_mac(link.iface);
}

} // namespace

// ============================================================================
// Lifecycle
// ============================================================================

WifiBackendNetd::WifiBackendNetd(int reconnect_ms, int scan_watchdog_ms, MacReader mac_reader,
                                 int liveness_probe_ms, int liveness_giveup_ms, int phase_grace_ms)
    : hv::EventLoopThread(nullptr), reconnect_ms_(reconnect_ms),
      scan_watchdog_ms_(scan_watchdog_ms), liveness_probe_ms_(liveness_probe_ms),
      liveness_giveup_ms_(liveness_giveup_ms), phase_grace_ms_(phase_grace_ms),
      mac_reader_(mac_reader ? std::move(mac_reader) : MacReader(default_mac_reader)) {
    spdlog::debug("[WifiBackendNetd] Initialized (netd mode)");
}

WifiBackendNetd::~WifiBackendNetd() {
    spdlog::trace("[WifiBackendNetd] Destructor called");

    shutdown_requested_.store(true);
    want_connection_.store(false);

    // Join the async init worker so it cannot call start() into us mid-teardown.
    if (async_init_thread_.joinable()) {
        async_init_thread_.join();
    }

    // Clean up while the loop still runs: the hio belongs to the loop's
    // lifetime, so the close must be scheduled (and finish) BEFORE the loop
    // stops. Same ordering rationale as the wpa backend's destructor.
    schedule_cleanup_bounded();

    hv::EventLoopThread::stop();
    hv::EventLoopThread::join();
}

void WifiBackendNetd::schedule_cleanup_bounded() {
    if (!event_loop_active() || !loop()) {
        // Loop not running: no I/O callbacks can fire, cleanup directly.
        cleanup_netd();
        return;
    }
    auto cleanup_done = std::make_shared<std::promise<void>>();
    std::future<void> cleanup_future = cleanup_done->get_future();
    loop()->runInLoop([this, cleanup_done]() {
        cleanup_netd();
        cleanup_done->set_value();
    });
    if (cleanup_future.wait_for(std::chrono::seconds(2)) == std::future_status::timeout) {
        spdlog::warn("[WifiBackendNetd] Cleanup timed out after 2 seconds");
    }
}

void WifiBackendNetd::emit_init_failed_once(const std::string& error) {
    bool expected = false;
    if (!init_failed_dispatched_.compare_exchange_strong(expected, true))
        return;
    dispatch_event("INIT_FAILED", error);
}

void WifiBackendNetd::signal_init_complete(const std::string& error) {
    {
        std::lock_guard<std::mutex> lock(init_mutex_);
        init_error_ = error;
    }
    init_complete_.store(true);
    init_cv_.notify_all();
}

WiFiError WifiBackendNetd::start() {
    std::lock_guard<std::mutex> start_lock(start_mutex_);
    spdlog::debug("[WifiBackendNetd] Starting...");
    shutdown_requested_.store(false);
    init_failed_dispatched_.store(false);

    if (event_loop_active()) {
        // stop() deliberately leaves the event loop alive (libhv loops cannot
        // restart), so a restart re-runs the init on the live loop. Keyed on
        // init_succeeded_ so a FAILED prior init still retries here.
        if (init_complete_.load() && init_succeeded_.load()) {
            spdlog::debug("[WifiBackendNetd] Already running and initialized");
            return WiFiErrorHelper::success();
        }
        init_complete_.store(false);
        loop()->runInLoop([this]() { init_netd(); });
    } else {
        init_complete_.store(false);
        try {
            spdlog::info("[WifiBackendNetd] Starting event loop thread");
            hv::EventLoopThread::start(true, [this]() -> int {
                helix::install_thread_altstack();
                init_netd();
                return 0;
            });
        } catch (const std::exception& e) {
            return WiFiErrorHelper::connection_failed("Failed to start event loop: " +
                                                      std::string(e.what()));
        }
    }

    {
        std::unique_lock<std::mutex> lock(init_mutex_);
        if (!init_cv_.wait_for(lock, std::chrono::seconds(5),
                               [this] { return init_complete_.load(); })) {
            spdlog::error("[WifiBackendNetd] Initialization timed out after 5 seconds");
            return WiFiError(WiFiResult::TIMEOUT, "Backend initialization timed out",
                             "WiFi system took too long to start");
        }
        if (!init_succeeded_.load()) {
            // Connect failures carry strerror(errno) — socket permissions on
            // this platform are a real risk and the errno must be visible.
            const std::string error = init_error_;
            return WiFiError(WiFiResult::CONNECTION_FAILED,
                             error.empty() ? "netd init did not complete" : error,
                             "Could not reach the printer's network service",
                             "Check that the printer's network service is running");
        }
    }

    spdlog::info("[WifiBackendNetd] Backend initialized successfully");
    return WiFiErrorHelper::success();
}

void WifiBackendNetd::start_async() {
    // Non-blocking variant: run start() on a worker thread and fire READY on
    // success or INIT_FAILED on failure (the wpa backend's exact shape).
    bool expected = false;
    if (!async_init_in_progress_.compare_exchange_strong(expected, true)) {
        spdlog::debug("[WifiBackendNetd] start_async already in progress");
        return;
    }
    if (init_complete_.load() && init_succeeded_.load()) {
        async_init_in_progress_.store(false);
        dispatch_event("READY", "");
        return;
    }

    if (async_init_thread_.joinable()) {
        async_init_thread_.join();
    }

    // Wrap — EAGAIN under thread exhaustion throws std::system_error.
    try {
        async_init_thread_ = helix::make_thread([this]() {
            const WiFiError result = start();
            const bool ran_init = init_complete_.load();
            async_init_in_progress_.store(false);
            if (result.success()) {
                dispatch_event("READY", "");
            } else if (!ran_init) {
                // start() timed out before init_netd() ran; the late init
                // may still dispatch its own failure, so route through the
                // at-most-once guard.
                emit_init_failed_once(result.technical_msg);
            }
        });
    } catch (const std::system_error& e) {
        spdlog::error("[WifiBackendNetd] Failed to spawn init thread: {}", e.what());
        async_init_in_progress_.store(false);
        emit_init_failed_once("system busy");
    }
}

void WifiBackendNetd::stop() {
    // Join any outstanding async init worker so it cannot race teardown.
    if (async_init_thread_.joinable()) {
        async_init_thread_.join();
    }

    // NO CANCEL is ever sent here: stop() detaches this process from the
    // daemon; it does not abort a daemon-owned operation.
    want_connection_.store(false);
    // Guard a still-QUEUED init_netd(): if start() timed out waiting for it,
    // the task is pending on the loop, and without this flag it would later
    // open a connection and resurrect a backend the caller just stopped
    // (re-arming want_connection_ and is_running_). start() clears the flag
    // again on the next explicit start.
    shutdown_requested_.store(true);

    if (!init_complete_.load()) {
        spdlog::trace("[WifiBackendNetd] stop(): never initialized");
        return;
    }

    spdlog::info("[WifiBackendNetd] Stopping (keeping the event loop alive)");

    init_succeeded_.store(false);
    init_complete_.store(false);

    schedule_cleanup_bounded();

    spdlog::debug("[WifiBackendNetd] Stopped");
}

bool WifiBackendNetd::is_running() const {
    // Mirrors init success only: a dropped daemon socket does NOT flip this
    // (the reconnect timer owns that); the last snapshot keeps being served.
    return init_succeeded_.load();
}

// ============================================================================
// Init / connection management (loop thread)
// ============================================================================

void WifiBackendNetd::init_netd() {
    read_mac_address_if_empty();

    if (shutdown_requested_.load()) {
        signal_init_complete("shutdown requested during init");
        return;
    }

    std::string error;
    if (!open_connection(error)) {
        spdlog::warn("[WifiBackendNetd] Init failed: {}", helix::redact::names_in_text(error));
        emit_init_failed_once(error);
        signal_init_complete(error);
        return;
    }

    // stop() early-returns without cleanup when init has not completed yet,
    // so it can have run entirely inside open_connection(): without this
    // re-check the completing init would resurrect a stopped backend with a
    // live socket.
    if (shutdown_requested_.load()) {
        close_connection();
        signal_init_complete("shutdown requested during init");
        return;
    }

    want_connection_.store(true);
    // MODE=ETHERNET or NO_CONFIG at this point is STILL SUCCESS: the socket
    // is up and wifi is simply unconfigured. init_succeeded_ mirrors the
    // connection, never the wifi state.
    init_succeeded_.store(true);
    spdlog::info("[WifiBackendNetd] Connected to the network daemon");
    signal_init_complete({});
}

void WifiBackendNetd::cleanup_netd() {
    spdlog::trace("[WifiBackendNetd] Cleaning up daemon connection");

    if (reconnect_timer_ != kNoTimer) {
        loop()->killTimer(reconnect_timer_);
        reconnect_timer_ = kNoTimer;
    }
    if (scan_watchdog_timer_ != kNoTimer) {
        loop()->killTimer(scan_watchdog_timer_);
        scan_watchdog_timer_ = kNoTimer;
    }
    if (phase_grace_timer_ != kNoTimer) {
        loop()->killTimer(phase_grace_timer_);
        phase_grace_timer_ = kNoTimer;
    }
    cancel_liveness_probe();
    // trigger_scan() returning success OBLIGATES an eventual SCAN_COMPLETE —
    // but stop() is the one boundary where the OWNER resolves that obligation
    // instead: WiFiManager unlatches its scheduler when it stops or swaps the
    // backend (prestonbrown/helixscreen#1405), so dispatching a completion
    // here would double-resolve. Clear the internal single-flight flag only,
    // so a stop-then-start reuse begins with no phantom scan in flight; the
    // pending scan died with this connection. A backend that re-establishes
    // its own connection mid-scan (open_connection, below) still dispatches —
    // there the owner never stopped it and cannot know.
    scan_pending_.store(false);
    connect_in_flight_.store(false);

    close_connection();
    spdlog::debug("[WifiBackendNetd] Daemon connection cleaned up");
}

bool WifiBackendNetd::open_connection(std::string& error_out) {
    const std::string path = helix::netd::socket_path();

    // A previous init that outlived its caller's start() timeout may have
    // left a connection open; never overwrite a live hio (its fd would
    // leak until the loop dies).
    if (io_ != nullptr) {
        close_connection();
    }

    // Bounded, non-blocking connect (the protocol module's shared helper): a
    // wedged daemon's full accept backlog must never park this loop thread —
    // every timer and read on it would die with it, including the destructor's
    // join. One second to connect, then the reconnect cadence owns the retry.
    // The fd STAYS nonblocking: libhv owns it from here.
    const int fd = helix::netd::connect_unix(path, 1000, &error_out);
    // Reaching the daemon means it owns the radio, the supplicant and DHCP, so
    // every failure PAST this point still leaves wpa_supplicant locked out;
    // failing the connect is what frees the hardware for it.
    //
    // A failed connect is NOT proof the daemon is gone, and this flag treats it
    // as though it were. ENOENT and ECONNREFUSED do say that. A connect that
    // times out says the opposite: the accept backlog is full, which is a daemon
    // that is running and wedged, and is the case the bounded connect above
    // exists to survive. Classifying it as absent admits wpa_supplicant onto a
    // radio the daemon still holds, which is the outcome this flag exists to
    // prevent. Narrowing it changes when the fallback engages on real hardware,
    // so it is left as-is here and the misread is made visible instead.
    daemon_unreachable_.store(fd < 0);
    if (fd < 0) {
        if (error_out.find("timed out") != std::string::npos) {
            spdlog::warn("[WifiBackendNetd] Connect timed out; treating the daemon as absent and "
                         "allowing the wpa_supplicant fallback. If the daemon is in fact running "
                         "but not accepting, both clients now hold the radio: {}",
                         error_out);
        }
        return false;
    }

    hio_t* io = hio_get(hv::EventLoopThread::loop()->loop(), fd);
    if (io == nullptr) {
        error_out = "hio_get() failed for the daemon connection";
        ::close(fd);
        return false;
    }
    hio_set_context(io, this);
    hio_setcb_read(io, &WifiBackendNetd::_on_read);
    hio_setcb_close(io, &WifiBackendNetd::_on_close);
    hio_read_start(io);

    // A scan pending from the OLD connection cannot be answered on this one:
    // the handshake's seed acks would be consumed as an instant empty-scan
    // completion. The request died with the old connection — so COMPLETE it
    // (trigger_scan's success owes the manager a SCAN_COMPLETE, and a bare
    // flag clear latches the scheduler) from whatever rows arrived before the
    // drop. BEFORE io_ publishes: a trigger_scan() that grabbed the new io_
    // ahead of this clear would have its just-stored pending flag swallowed
    // while its SCAN line really went out — no completion, no watchdog.
    finish_scan();
    {
        std::lock_guard<std::mutex> lock(cmd_mutex_);
        io_ = io;
        fd_ = fd;
    }
    assembler_.reset();
    last_line_at_ = std::chrono::steady_clock::now();

    // Subscribe for pushes, then GET to seed the snapshot: the daemon only
    // pushes on CHANGE, so without the seed a connected printer shows blank
    // until the next state change. Loop-thread sends: no mutex, no waiting.
    if (!write_line_from_loop(helix::netd::encode_subscribe() + "\n") ||
        !write_line_from_loop(helix::netd::encode_get() + "\n")) {
        error_out = std::string("handshake write failed: ") + std::strerror(errno);
        close_connection();
        return false;
    }
    return true;
}

void WifiBackendNetd::close_connection() {
    // The closed connection's liveness question is moot: a stale probe or
    // give-up must not fire into whatever connection comes next.
    cancel_liveness_probe();
    hio_t* io = nullptr;
    {
        std::lock_guard<std::mutex> lock(cmd_mutex_);
        io = io_;
        io_ = nullptr;
        fd_ = -1;
    }
    if (io != nullptr) {
        // hio_close() IS the fd close for this connection — never also
        // ::close(fd_). Safe to call from inside the read callback (the
        // documented libhv teardown chain).
        hio_read_stop(io);
        hio_close(io);
    }
    assembler_.reset();
}

void WifiBackendNetd::arm_reconnect_timer() {
    if (reconnect_timer_ != kNoTimer)
        return;
    spdlog::debug("[WifiBackendNetd] Reconnecting to the daemon in {} ms", reconnect_ms_);
    reconnect_timer_ = loop()->setTimeout(reconnect_ms_, [this](hv::TimerID) {
        reconnect_timer_ = kNoTimer;
        try_reconnect();
    });
}

void WifiBackendNetd::try_reconnect() {
    if (shutdown_requested_.load() || !want_connection_.load())
        return;
    if (io_ != nullptr)
        return; // already re-established

    std::string error;
    if (open_connection(error)) {
        spdlog::info("[WifiBackendNetd] Reconnected to the network daemon");
        return;
    }
    spdlog::debug("[WifiBackendNetd] Reconnect failed: {}", helix::redact::names_in_text(error));
    arm_reconnect_timer();
}

// ============================================================================
// Read path (loop thread)
// ============================================================================

void WifiBackendNetd::_on_read(hio_t* io, void* data, int nbyte) {
    // Static trampoline: extract the instance and forward.
    auto* instance = static_cast<WifiBackendNetd*>(hio_context(io));
    if (instance != nullptr) {
        instance->on_read(data, nbyte);
    } else {
        spdlog::error("[WifiBackendNetd] Read callback invoked with null context");
    }
}

void WifiBackendNetd::on_read(void* data, int nbyte) {
    if (nbyte <= 0) {
        // 0 = orderly EOF, <0 = error: either way the daemon went away. The
        // last snapshot keeps being served; a timer re-establishes the
        // connection. LOSING THE SOCKET NEVER CANCELS a daemon-owned op.
        // (libhv normally closes the hio without delivering this case —
        // on_socket_closed() is the real detection path; this is defense.)
        spdlog::debug("[WifiBackendNetd] Daemon connection lost (read returned {})", nbyte);
        if (scan_pending_.load()) {
            finish_scan(); // the in-flight scan died with the connection
        }
        close_connection();
        if (want_connection_.load() && !shutdown_requested_.load()) {
            arm_reconnect_timer();
        }
        return;
    }

    // Apply the whole read batch, then diff once. A daemon push is one line
    // per field; merging field-by-field and diffing per line would fire
    // events off half-merged snapshots (CONNECTED before the SSID/IP lines
    // of the same push have landed).
    const std::vector<std::string> lines =
        assembler_.feed(std::string_view(static_cast<const char*>(data), nbyte));
    bool merged_any_field = false;
    for (const std::string& line : lines) {
        merged_any_field = handle_line(line) || merged_any_field;
    }
    if (merged_any_field) {
        helix::netd::NetdSnapshot after;
        {
            std::lock_guard<std::mutex> lock(snapshot_mutex_);
            after = snapshot_;
        }
        handle_snapshot_diff(after);
    }
}

void WifiBackendNetd::_on_close(hio_t* io) {
    auto* instance = static_cast<WifiBackendNetd*>(hio_context(io));
    if (instance != nullptr)
        instance->on_socket_closed(io);
}

void WifiBackendNetd::on_socket_closed(hio_t* io) {
    {
        std::lock_guard<std::mutex> lock(cmd_mutex_);
        if (io_ != io) {
            // A deliberate close already nulled io_ (stop(), reconnect,
            // teardown), or this is a stale hio. Nothing to recover from.
            return;
        }
        io_ = nullptr;
        fd_ = -1;
    }
    assembler_.reset();
    // The old connection's liveness question died with it (same rationale as
    // close_connection): a pending probe must not occupy the slot across the
    // reconnect, or the first command on the new connection goes unwatched.
    cancel_liveness_probe();

    spdlog::debug("[WifiBackendNetd] Daemon connection lost");
    // The in-flight scan's answers died with the connection: complete it
    // from whatever rows arrived before the drop, so the scheduler never
    // latches. (Leaving it armed would let the reconnect handshake's seed
    // acks complete it over an emptied cache instead.)
    if (scan_pending_.load()) {
        finish_scan();
    }
    if (want_connection_.load() && !shutdown_requested_.load()) {
        arm_reconnect_timer();
    }
}

bool WifiBackendNetd::handle_line(const std::string& line) {
    // Any daemon line proves the daemon alive: refresh the liveness clock and
    // retire a pending probe — its question ("is the daemon silent?") is
    // answered.
    last_line_at_ = std::chrono::steady_clock::now();
    cancel_liveness_probe();

    // Dispatch order per netd_protocol.h: ack -> scan row -> snapshot field
    // -> ignore. Returns true when a snapshot field merged; the caller diffs
    // once per read batch, not per line.
    const helix::netd::Ack ack = helix::netd::parse_ack(line);
    if (ack.kind != helix::netd::Ack::Kind::None) {
        // Sends are fire-and-forget with no request id on the wire, but at
        // most ONE op is ever outstanding: connect_network() resolves a
        // pending scan before its own bytes leave (a user join outranks a
        // background scan), and trigger_scan() refuses while a join is in
        // flight. Attribution is then the whole rule with no reason-table
        // guesswork — a pending scan owns the next ack, whatever it says;
        // anything else is a late or daemon-initiated verdict on a join.
        // (encode_connect_wifi/encode_scan are the only senders.)
        if (scan_pending_.load()) {
            if (ack.kind == helix::netd::Ack::Kind::Err) {
                spdlog::debug("[WifiBackendNetd] Outstanding scan failed: {}", ack.text);
            }
            finish_scan(ack.kind);
        } else {
            handle_ack(ack);
        }
        return false;
    }

    if (const auto row = helix::netd::parse_scan_row(line)) {
        if (row->frequency_mhz >= 4900) {
            // A 5 GHz BSS answers supports_5ghz() better than any static
            // claim: the radio demonstrably sees the band. True of ANY row
            // the daemon broadcasts, including another client's scan — the
            // radio saw the band either way, so this precedes the
            // ownership check below.
            seen_5ghz_network_.store(true);
        }
        if (!scan_pending_.load()) {
            // The daemon broadcasts to every subscriber, so rows arrive for
            // scans this client never asked for (the vendor UI's, or one our
            // watchdog already abandoned). Staging them would grow without
            // bound on a long-lived connection and then publish someone
            // else's results as ours at the next completion.
            return false;
        }
        // Loop thread only: rows stream in BEFORE the OK that completes the
        // scan, accumulating apart from the published list until
        // finish_scan() swaps them in.
        incoming_rows_.push_back(*row);
        return false;
    }

    {
        std::lock_guard<std::mutex> lock(snapshot_mutex_);
        const std::string state_before = snapshot_.state;
        if (helix::netd::parse_snapshot_line(line, snapshot_)) {
            // PROGRESS names a phase of the current STATE, and the daemon may
            // send the two in separate reads: a new state never inherits the
            // last one's phase.
            if (snapshot_.state != state_before) {
                snapshot_.progress.clear();
            }
            return true;
        }
    }
    // Anything else is a newer daemon's addition: ignored (forward compat).
    return false;
}

void WifiBackendNetd::handle_ack(const helix::netd::Ack& ack) {
    if (ack.kind == helix::netd::Ack::Kind::Ok) {
        // An OK with no outstanding scan is a join's late completion (or a
        // reconnect-handshake seed ack) — the CONNECTED it implies arrives
        // separately as snapshot pushes.
        return;
    }

    // ERR: a late or daemon-initiated join verdict, mapped by reason (the
    // protocol module owns the vocabulary).
    const std::string& reason = ack.text;
    if (helix::netd::is_auth_failure_reason(reason)) {
        // Terminal join failure: fire AUTH_FAILED once per failure, never per
        // RETRYING push or repeated error. The latch clears when a new join
        // is accepted or a CONNECTED lands.
        connect_in_flight_.store(false);
        if (!auth_failure_latched_.exchange(true)) {
            dispatch_event("AUTH_FAILED", reason);
        }
        flush_deferred_scan();
    } else if (connect_in_flight_.exchange(false)) {
        // Any other failure while a join is user-visible ends that attempt
        // as a disconnect.
        dispatch_event("DISCONNECTED", reason);
        flush_deferred_scan();
    }
}

void WifiBackendNetd::handle_snapshot_diff(const helix::netd::NetdSnapshot& after,
                                           bool phase_grace_spent) {
    const ConnectionStatus link = status_from_snapshot(after);

    // A joined link whose STATE alone reads CONNECTING is undecided: the
    // daemon names the phase (DHCP_WAIT keeps the link joined) in a PROGRESS
    // line that can land in the next read. Deciding now would report a
    // disconnect the next line retracts. The verdict waits for that line or
    // for the grace to run out; whichever diff comes first settles it.
    const bool phase_pending = !phase_grace_spent && last_link_.connected && !link.connected &&
                               after.mode == "WIFI" && after.state == "CONNECTING" &&
                               after.progress.empty();
    if (phase_pending) {
        if (phase_grace_timer_ == kNoTimer) {
            phase_grace_timer_ = loop()->setTimeout(phase_grace_ms_, [this](hv::TimerID) {
                phase_grace_timer_ = kNoTimer;
                helix::netd::NetdSnapshot current;
                {
                    std::lock_guard<std::mutex> lock(snapshot_mutex_);
                    current = snapshot_;
                }
                handle_snapshot_diff(current, true);
            });
        }
        return;
    }
    if (phase_grace_timer_ != kNoTimer) {
        loop()->killTimer(phase_grace_timer_);
        phase_grace_timer_ = kNoTimer;
    }
    // CONNECTED is the daemon's own verdict (CONNECTED/ONLINE), so a join
    // whose DHCP times out still ends as a failed join. Never fire CONNECTED
    // for mode==ETHERNET.
    const bool now_connected = after.connected_state() && after.mode == "WIFI";
    // A join in flight ends at the daemon's next connected verdict, even when
    // the old link stayed joined while the daemon moved to the new one.
    const bool join_landed = now_connected && !last_connected_state_ && connect_in_flight_.load();
    // The daemon can send the SSID in a later read than the CONNECTED state.
    // A join whose CONNECTED named another SSID (or none) is answered again
    // when the SSID it asked for lands, so the manager can match it.
    std::string join_target;
    {
        std::lock_guard<std::mutex> lock(snapshot_mutex_);
        join_target = join_target_ssid_;
    }
    const bool target_landed = now_connected && was_connected_ && awaiting_join_ssid_ &&
                               !after.ssid.empty() && after.ssid == join_target;
    if (now_connected && (!was_connected_ || join_landed || target_landed)) {
        awaiting_join_ssid_ = connect_in_flight_.load() && after.ssid != join_target;
        auth_failure_latched_.store(false);
        connect_in_flight_.store(false);
        // Reaching WIFI means the transport flipped and wlan0 exists now; on a
        // box that booted in ETHERNET mode the init-time MAC read found
        // nothing. The empty guard makes this a no-op once resolved.
        read_mac_address_if_empty();
        dispatch_event("CONNECTED", after.ssid.empty()
                                        ? std::string()
                                        : helix::wifi::wifi_connected_event_data(after.ssid));
        flush_deferred_scan();
        was_connected_ = true;
    } else if (!link.connected && was_connected_) {
        // ANY loss of the joined link is a disconnect, including drops that
        // pass through an intermediate state first (RETRYING on beacon loss,
        // or the MODE flipping to ETHERNET): CONNECTED -> RETRYING ->
        // DISCONNECTED surfaces as one DISCONNECTED. A join that ends via
        // this transition (no CONNECTED edge, no ERR ack) is over too, and a
        // latched connect_in_flight_ would block every later trigger_scan()
        // (the single-flight gate).
        connect_in_flight_.store(false);
        awaiting_join_ssid_ = false;
        dispatch_event("DISCONNECTED", after.state);
        flush_deferred_scan();
        was_connected_ = false;
    } else if (link.connected != last_link_.connected || link.ip_address != last_link_.ip_address) {
        // No connection edge announces a join entering DHCP, a connected link
        // renewing it or DHCP finishing, so a change in what get_status()
        // reports is said here.
        spdlog::debug("[WifiBackendNetd] Link changed (state={} progress={} ip={})", after.state,
                      after.progress, link.ip_address.empty() ? "none" : "set");
        dispatch_event("ADDRESS_CHANGED", after.state);
    }
    last_connected_state_ = now_connected;
    last_link_ = link;
}

void WifiBackendNetd::finish_scan(helix::netd::Ack::Kind completing) {
    if (scan_watchdog_timer_ != kNoTimer) {
        loop()->killTimer(scan_watchdog_timer_);
        scan_watchdog_timer_ = kNoTimer;
    }
    if (!scan_pending_.exchange(false)) {
        // No scan was outstanding, so there is nothing to publish, but rows
        // may still be sitting in the staging cache: cleanup_netd() clears
        // scan_pending_ without completing, and open_connection() calls this
        // to retire that orphaned scan. Rows left staged would be swapped
        // into the next scan's published list as networks it never reported.
        std::lock_guard<std::mutex> lock(scan_mutex_);
        incoming_rows_.clear();
        return;
    }
    size_t rows = 0;
    {
        std::lock_guard<std::mutex> lock(scan_mutex_);
        if (!incoming_rows_.empty()) {
            // This scan produced results: they replace whatever was shown.
            scan_rows_.swap(incoming_rows_);
        } else if (completing == helix::netd::Ack::Kind::Ok) {
            // The scan RAN and the world is empty (AP gone, out of range):
            // the previous list is ghosts a user could tap into a join
            // timeout, so clear it honestly.
            scan_rows_.clear();
        }
        // ERR or abandoned: the scan never ran to completion - the previous
        // list stays on screen rather than blanking over a refusal.
        incoming_rows_.clear();
        rows = scan_rows_.size();
    }
    spdlog::debug("[WifiBackendNetd] Scan complete ({} rows)", rows);
    dispatch_event("SCAN_COMPLETE", "");
}

// ============================================================================
// Write path (any thread)
// ============================================================================

bool WifiBackendNetd::write_line_from_loop(const std::string& line) {
    // LOOP THREAD ONLY. io_/fd_ are mutated only by open_connection() and
    // close_connection(), both of which also run on the loop thread — the
    // loop itself serializes this write against them, so no mutex is needed.
    // Never wait here: a wedged peer's full buffer must not stall the loop
    // (timers, reads, the liveness watchdog all share it) — drop the line
    // and let the watchdog force the reconnect.
    if (io_ == nullptr || fd_ < 0)
        return false;
    const char* data = line.data();
    size_t remaining = line.size();
    while (remaining > 0) {
        const ssize_t n = ::send(fd_, data, remaining, MSG_NOSIGNAL);
        if (n > 0) {
            data += n;
            remaining -= static_cast<size_t>(n);
            continue;
        }
        if (n < 0 && errno == EINTR)
            continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
            break; // buffer full: daemon wedged; do not park the loop
        spdlog::debug("[WifiBackendNetd] Daemon write failed: {}", std::strerror(errno));
        return false;
    }
    return remaining == 0;
}

bool WifiBackendNetd::connection_live() {
    // Same predicate write_line_raw() gates its send on, under the same lock,
    // so "this would reach the daemon" and "this may be answered locally"
    // can never disagree.
    std::lock_guard<std::mutex> lock(cmd_mutex_);
    return io_ != nullptr && fd_ >= 0;
}

bool WifiBackendNetd::write_line_raw(const std::string& line) {
    // EXTERNAL THREADS (the LVGL thread's fire-and-forget sends). Same
    // fail-fast policy as the loop path: commands are tiny, so a full
    // buffer means a wedged daemon — report failure immediately and let
    // the liveness/reconnect machinery own recovery. The caller (the UI
    // thread) is never parked.
    std::lock_guard<std::mutex> lock(cmd_mutex_);
    if (io_ == nullptr || fd_ < 0)
        return false;

    const char* data = line.data();
    size_t remaining = line.size();
    while (remaining > 0) {
        const ssize_t n = ::send(fd_, data, remaining, MSG_NOSIGNAL);
        if (n > 0) {
            data += n;
            remaining -= static_cast<size_t>(n);
            continue;
        }
        if (n < 0 && errno == EINTR)
            continue;
        spdlog::debug("[WifiBackendNetd] Daemon write failed: {}", std::strerror(errno));
        return false;
    }
    return true;
}

// Fire-and-forget send from an external thread: the daemon acks operation
// COMPLETION (an OK can trail a join by tens of seconds), so parking the
// caller for a verdict would freeze the UI thread for the length of a radio
// operation. Every command goes out, the caller returns immediately, and
// verdicts arrive as daemon lines that drive events. A failed or wedged
// send reports false on the spot; the liveness/reconnect machinery owns
// daemon-side recovery.
bool WifiBackendNetd::send_line(const std::string& cmd) {
    spdlog::debug("[WifiBackendNetd] Sending '{}'", command_name(cmd));
    if (!write_line_raw(cmd + "\n"))
        return false;
    arm_liveness_probe();
    return true;
}

void WifiBackendNetd::arm_liveness_probe() {
    // Armed from ANY thread (send_line callers include the UI thread) but the
    // timer members are loop-thread-only: hop first, the same discipline as
    // the scan watchdog's arm. One chain at a time: a pending probe (or its
    // give-up) already covers "is the daemon silent while work is
    // outstanding" — stacking one per command only multiplies GETs against a
    // quiet daemon.
    loop()->runInLoop([this]() {
        if (shutdown_requested_.load() || liveness_probe_timer_ != kNoTimer ||
            liveness_giveup_timer_ != kNoTimer)
            return;
        liveness_probe_timer_ = loop()->setTimeout(liveness_probe_ms_, [this](hv::TimerID) {
            liveness_probe_timer_ = kNoTimer;
            if (shutdown_requested_.load() || io_ == nullptr)
                return;
            const bool silent = std::chrono::steady_clock::now() - last_line_at_ >=
                                std::chrono::milliseconds(liveness_probe_ms_);
            if (!silent)
                return;
            // Nudge with a GET only when no scan is pending: the reply's OK
            // would be eaten as the scan's completion. The give-up below arms
            // regardless — silence is measured from the last daemon line, not
            // from the nudge, so a wedged daemon still gets the reconnect.
            if (!scan_pending_.load()) {
                spdlog::debug("[WifiBackendNetd] Daemon silent while an op is pending; sending "
                              "GET");
                (void)write_line_from_loop(helix::netd::encode_get() + "\n");
            }
            liveness_giveup_timer_ = loop()->setTimeout(liveness_giveup_ms_, [this](hv::TimerID) {
                liveness_giveup_timer_ = kNoTimer;
                if (shutdown_requested_.load() || io_ == nullptr)
                    return;
                if (std::chrono::steady_clock::now() - last_line_at_ <
                    std::chrono::milliseconds(liveness_probe_ms_ + liveness_giveup_ms_))
                    return;
                spdlog::warn("[WifiBackendNetd] Daemon unresponsive; forcing reconnect");
                close_connection();
                arm_reconnect_timer();
            });
        });
    });
}

void WifiBackendNetd::cancel_liveness_probe() {
    if (liveness_probe_timer_ != kNoTimer) {
        loop()->killTimer(liveness_probe_timer_);
        liveness_probe_timer_ = kNoTimer;
    }
    if (liveness_giveup_timer_ != kNoTimer) {
        loop()->killTimer(liveness_giveup_timer_);
        liveness_giveup_timer_ = kNoTimer;
    }
}

// ============================================================================
// WifiBackend Interface Implementation
// ============================================================================

WiFiError WifiBackendNetd::trigger_scan() {
    if (!is_running()) {
        return WiFiError(WiFiResult::NOT_INITIALIZED, "Backend not started",
                         "WiFi system not ready");
    }

    // The daemon runs one op at a time. A scan requested mid-join is DEFERRED,
    // not refused: a synchronous failure would toast "scan failed" for an
    // action the UI itself initiated (the manager's association grace is
    // shorter than a netd join's retry ladder), and latches the scanning
    // spinner. The deferred scan goes out the moment the join resolves.
    if (connect_in_flight_.load()) {
        scan_deferred_.store(true);
        return WiFiErrorHelper::success();
    }

    // Rows of this scan accumulate loop-side in incoming_rows_ and publish at
    // completion: a refused scan delivers no rows and the old list stands
    // instead of blanking; a completed-empty scan clears it honestly.
    scan_pending_.store(true);

    // Fire-and-forget: an immediate ERR (BUSY, SCAN_FAILED) arrives as a
    // daemon line and completes the scan through the same attribution as the
    // OK; the caller never waits.
    if (!send_line(helix::netd::encode_scan())) {
        scan_pending_.store(false);
        return WiFiErrorHelper::connection_failed(
            "netd connection is down; scan was not requested");
    }

    // Armed on the loop thread so the timer id is touched there only.
    loop()->runInLoop([this]() { arm_scan_watchdog(); });
    return WiFiErrorHelper::success();
}

void WifiBackendNetd::arm_scan_watchdog() {
    // LOOP THREAD. The scan obligation: trigger_scan() returning SUCCESS
    // obligates an eventual SCAN_COMPLETE, or WiFiManager's scan scheduler
    // latches forever.
    if (!scan_pending_.load() || scan_watchdog_timer_ != kNoTimer)
        return;
    scan_watchdog_timer_ = loop()->setTimeout(scan_watchdog_ms_, [this](hv::TimerID) {
        scan_watchdog_timer_ = kNoTimer;
        spdlog::debug("[WifiBackendNetd] Scan watchdog fired after {} ms", scan_watchdog_ms_);
        finish_scan();
    });
}

void WifiBackendNetd::flush_deferred_scan() {
    loop()->runInLoop([this]() {
        if (!scan_deferred_.exchange(false))
            return;
        if (connect_in_flight_.load() || !is_running() || scan_pending_.load())
            return;
        scan_pending_.store(true);
        if (!send_line(helix::netd::encode_scan())) {
            scan_pending_.store(false);
            return;
        }
        arm_scan_watchdog();
    });
}

WiFiError WifiBackendNetd::get_scan_results(std::vector<WiFiNetwork>& networks) {
    // A STOPPED backend still serves its last completed scan: a consumer that
    // fetches after a stop/swap must not be fed NOT_INITIALIZED plus an empty
    // list — that blanks the network list the surviving rows exist to hold.
    // Only the never-ran/empty state reports NOT_INITIALIZED.
    {
        std::lock_guard<std::mutex> lock(scan_mutex_);
        if (!is_running() && scan_rows_.empty()) {
            return WiFiError(WiFiResult::NOT_INITIALIZED, "Backend not started",
                             "WiFi system not ready");
        }
    }

    std::vector<WiFiNetwork> per_bss;
    {
        std::lock_guard<std::mutex> lock(scan_mutex_);
        per_bss.reserve(scan_rows_.size());
        for (const auto& row : scan_rows_) {
            per_bss.emplace_back(row.ssid, wifi_signal_percent_from_dbm(row.signal_dbm),
                                 row.secured, row.secured ? "PSK" : "", row.frequency_mhz);
            per_bss.back().saved = row.saved;
        }
    }
    // One row per SSID: mesh and dual-band APs broadcast several BSSes, and
    // the picker shows the strongest BSS with the union of the bands.
    networks = wifi_merge_networks_by_ssid(per_bss);
    return WiFiErrorHelper::success();
}

WiFiError WifiBackendNetd::connect_network(const std::string& ssid, const std::string& password,
                                           bool) {
    if (ssid.empty()) {
        return WiFiError(WiFiResult::INVALID_PARAMETERS, "SSID must not be empty",
                         "Enter a network name");
    }
    if (!is_running()) {
        return WiFiError(WiFiResult::NOT_INITIALIZED, "Backend not started",
                         "WiFi system not ready");
    }

    // Credential-free reselect of the network the snapshot says we are ON:
    // nothing new is being asked, and the daemon ignores redundant joins, so
    // answering from the snapshot beats riding the manager's 45 s watchdog
    // (#1399's sibling shape). Three boundaries keep it honest: a provided
    // password is NEWER information than the snapshot (a rotated PSK must
    // reach the wire, not be silently dropped), and a join to another
    // network already in flight owns the wire - a reselect tap must not
    // resolve THAT attempt with a synthetic success. The third is liveness:
    // is_running() deliberately survives socket loss (the reconnect timer
    // owns that), so without connection_live() a dead daemon would answer a
    // join with a synthetic CONNECTED carrying whatever SSID and IP the
    // snapshot held when the socket dropped - a "Connected" the daemon never
    // confirmed and cannot be asked about.
    if (password.empty() && !connect_in_flight_.load() && connection_live()) {
        helix::netd::NetdSnapshot current;
        {
            std::lock_guard<std::mutex> lock(snapshot_mutex_);
            current = snapshot_;
        }
        if (current.connected_state() && current.mode == "WIFI" && current.ssid == ssid) {
            spdlog::debug("[WifiBackendNetd] Join target is the current network; resolving from "
                          "the snapshot");
            // Dispatch on the loop thread, where snapshot diffs fire events,
            // so ordering against real transitions stays single-threaded.
            loop()->runInLoop([this, ssid = current.ssid]() {
                dispatch_event("CONNECTED", helix::wifi::wifi_connected_event_data(ssid));
            });
            return WiFiErrorHelper::success();
        }
    }

    // A new join attempt re-arms the auth latch: a fresh wrong password must
    // fire AUTH_FAILED again even if the previous attempt already had.
    auth_failure_latched_.store(false);
    {
        std::lock_guard<std::mutex> lock(snapshot_mutex_);
        join_target_ssid_ = ssid;
    }
    connect_in_flight_.store(true);

    // Single-flight: the daemon runs one op at a time, and a user-initiated
    // join outranks a background scan. When a scan is outstanding, resolve it
    // FIRST on the loop thread and send the join from there — scan_pending_
    // is false before the join's bytes leave, so the daemon's instant-BUSY
    // rejection can never collide with a pending scan and no ack ever has to
    // be guessed between two outstanding ops.
    if (scan_pending_.load()) {
        loop()->runInLoop([this, ssid, password] {
            finish_scan();
            if (!send_line(helix::netd::encode_connect_wifi(ssid, password))) {
                // Dead-socket edge: the manager's connect watchdog owns
                // reporting; clearing the latch keeps the scan gate honest.
                connect_in_flight_.store(false);
            }
        });
        return WiFiErrorHelper::success();
    }

    // Fire-and-forget: the daemon owns the join, and its verdict arrives as
    // CONNECTED / DISCONNECTED / AUTH_FAILED events (the ERR reasons map
    // through helix::netd::is_auth_failure_reason on the loop thread). The
    // caller never waits; NEVER auto-CANCEL.
    if (!send_line(helix::netd::encode_connect_wifi(ssid, password))) {
        connect_in_flight_.store(false);
        return WiFiErrorHelper::connection_failed(
            "netd connection is down; join was not requested");
    }
    return WiFiErrorHelper::success();
}

WiFiError WifiBackendNetd::connect_saved_network(const std::string& ssid) {
    bool saved = false;
    {
        std::lock_guard<std::mutex> lock(scan_mutex_);
        saved = std::any_of(scan_rows_.begin(), scan_rows_.end(),
                            [&ssid](const auto& row) { return row.saved && row.ssid == ssid; });
    }
    if (!saved) {
        return WiFiError(WiFiResult::NOT_SAVED, "netd reports no saved entry",
                         "This network is not saved", "Enter the network password");
    }
    // A CONNECT_WIFI without psk leaves the daemon on its stored key.
    return connect_network(ssid, "", false);
}

WiFiError WifiBackendNetd::disconnect_network() {
    if (!is_running()) {
        return WiFiError(WiFiResult::NOT_INITIALIZED, "Backend not started",
                         "WiFi system not ready");
    }
    connect_in_flight_.store(false);

    // Timeout-tolerant by design: CANCEL's ack can lag well past any window
    // (the daemon acks once the disconnect completes), so park no slot —
    // fire the line and return. This is the ONLY CANCEL sender.
    if (!write_line_raw(helix::netd::encode_cancel() + "\n")) {
        return WiFiErrorHelper::connection_failed(
            "netd connection is down; disconnect was not requested");
    }
    return WiFiErrorHelper::success();
}

WifiBackend::ConnectionStatus WifiBackendNetd::get_status() {
    ConnectionStatus status;
    helix::netd::NetdSnapshot snapshot;
    {
        // mac_address_ shares this lock: the loop thread can refresh it on a
        // CONNECTED transition while a reader is here.
        std::lock_guard<std::mutex> lock(snapshot_mutex_);
        snapshot = snapshot_;
        status.mac_address = mac_address_;
    }
    // Reads never touch the socket.
    ConnectionStatus mapped = status_from_snapshot(snapshot);
    mapped.mac_address = status.mac_address;
    return mapped;
}

WifiBackend::ConnectionStatus
WifiBackendNetd::status_from_snapshot(const helix::netd::NetdSnapshot& snapshot) {
    ConnectionStatus status;
    // Joined counts before an address arrives (wpa COMPLETED parity), and
    // ethernet mode is not "connected wifi".
    status.connected = snapshot.joined_state() && snapshot.mode == "WIFI";
    status.ssid = snapshot.ssid;
    // The IP field is merged across pushes, so outside a joined link with its
    // address it can still hold the previous link's.
    if (status.connected && !snapshot.awaiting_address()) {
        status.ip_address = snapshot.ip;
    }
    status.signal_strength = parse_signal_percent(snapshot.signal);
    status.frequency_mhz = 0; // the protocol carries no association frequency
    return status;
}

bool WifiBackendNetd::join_displaces_wired_link() {
    // netd runs a single transport: a Wi-Fi join makes it down eth0 and move
    // the address to wlan0, so whatever wired address the caller is reachable
    // on stops answering. The join still goes through - the daemon's own
    // events are the only verdict on it - so this only reports the cost.
    //
    // Liveness is a conjunct because the snapshot outlives the socket: with
    // no daemon to act on the join, nothing gets displaced and the stale
    // ETHERNET row would advise the user about a consequence that cannot
    // happen. A snapshot that has not caught up yet (empty mode) answers
    // false for the same reason.
    //
    // Sampled in this order so cmd_mutex_ is never taken under
    // snapshot_mutex_ — the write path holds cmd_mutex_ and the loop thread
    // merges snapshots under snapshot_mutex_, so nesting them would invent a
    // lock order this file does not otherwise have. Neither read has to be
    // atomic with the other: a race makes the advisory one poll stale.
    if (!connection_live()) {
        return false;
    }
    std::lock_guard<std::mutex> lock(snapshot_mutex_);
    return snapshot_.mode == "ETHERNET" && snapshot_.connected_state();
}

bool WifiBackendNetd::supports_5ghz() const {
    // Derived from evidence, not asserted: the moment any scan row lands on
    // the 5 GHz band, the radio demonstrably sees it. Until a scan has been
    // seen, report the conservative 2.4 GHz-only default for this hardware.
    return seen_5ghz_network_.load();
}

WiFiError WifiBackendNetd::set_radio_enabled(bool on) {
    (void)on;
    // A connect that found nothing there means the daemon is not managing the
    // radio, so reporting a missing capability would name the wrong thing. It
    // also loads the WiFi driver, so with it down there is no interface at all
    // - the honest answer is that the service is absent, which is what the user
    // can act on. Before any connect is attempted the daemon may be perfectly
    // healthy, so this asks what a connect actually found, not whether this
    // backend happens to be started.
    if (daemon_unreachable_.load()) {
        return WiFiError(WiFiResult::SERVICE_NOT_RUNNING, "the network daemon is not running",
                         "The printer's network service is not running");
    }
    // NOT_SUPPORTED, not BACKEND_ERROR: nothing failed and nothing is broken.
    // The daemon owns the radio and its protocol has no verb for this, so the
    // capability is absent. The distinction is what the user sees — an error
    // here is suppressed outright whenever a network path is up
    // (WiFiManager::report_radio_result), which is exactly the case where
    // someone is toggling a working radio off and gets no message at all
    // while the switch snaps back on its own.
    return WiFiError(WiFiResult::NOT_SUPPORTED,
                     "set_radio_enabled not supported: the network daemon owns the radio",
                     "WiFi radio is managed by the printer's network daemon");
}

bool WifiBackendNetd::is_radio_enabled() const {
    // The daemon owns the radio; we never disable it, so report enabled.
    return true;
}

bool WifiBackendNetd::supports_wpa_supplicant_fallback() const {
    // The daemon enforces a single transport and drives the supplicant itself,
    // so wpa_supplicant may only be started when the daemon is provably absent
    // — an init failure with a live daemon must leave WiFi down rather than
    // put two clients on one radio. open_connection() supplies that proof.
    // ...and only when the daemon is absent from the SYSTEM, not merely from the
    // socket. netd is what loads the WiFi driver, so on a firmware that ships it
    // a down daemon leaves no interface for wpa_supplicant to take: swapping
    // would replace an accurate failure with a misleading one and abandon the
    // reconnect that recovers when the daemon returns.
    return daemon_unreachable_.load() && !helix::netd::binary_present();
}

bool WifiBackendNetd::supports_radio_toggle() const {
    // Paired with set_radio_enabled() above: the toggle cannot move, so
    // callers must not reconcile stored state against it (see the base
    // declaration for what WiFiManager's startup reassert would otherwise
    // silently rewrite).
    return false;
}

void WifiBackendNetd::read_mac_address_if_empty() {
    if (!mac_address_.empty())
        return;
    // The reader owns netdev resolution (sysfs probe in production, injected
    // stub in tests); empty means "no interface yet", which the CONNECTED
    // retry turns into a recoverable condition.
    const std::string mac = mac_reader_();
    if (mac.empty())
        return;
    // get_status() reads this from any thread; init and the loop-thread retry
    // are the only writers.
    std::lock_guard<std::mutex> lock(snapshot_mutex_);
    mac_address_ = mac;
    spdlog::trace("[WifiBackendNetd] Station address resolved: {}", mac_address_);
}

#endif // !__APPLE__ && !__ANDROID__
