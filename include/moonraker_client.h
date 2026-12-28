// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file moonraker_client.h
 * @brief MoonrakerClient - WebSocket Transport Layer
 *
 * ## Responsibilities
 *
 * - WebSocket connection lifecycle (connect, reconnect, disconnect)
 * - JSON-RPC 2.0 protocol handling (delegates to MoonrakerRequestTracker)
 * - Subscription management for status updates (notify_status_update)
 * - Printer discovery orchestration (delegates to MoonrakerDiscoverySequence)
 * - Event system and modal suppression
 *
 * ## NOT Responsible For
 *
 * - Domain-specific operations (use MoonrakerAPI instead)
 * - Input validation (done by MoonrakerAPI)
 * - HTTP file transfers (done by MoonrakerAPI)
 * - High-level printer commands like start_print, home_axes (use MoonrakerAPI)
 *
 * ## Architecture Notes
 *
 * MoonrakerClient composes:
 * - MoonrakerRequestTracker: pending request lifecycle, timeout, response routing
 * - MoonrakerDiscoverySequence: multi-step async printer discovery
 *
 * MoonrakerAPI is the domain layer that builds on top of MoonrakerClient to provide
 * high-level operations like printing, motion control, and file management.
 *
 * @see MoonrakerAPI for domain-specific operations
 * @see MoonrakerRequestTracker for request/response tracking
 * @see MoonrakerDiscoverySequence for printer discovery
 * @see PrinterDiscovery for hardware capabilities
 */

#pragma once

#include "build_volume.h"
#include "connection_state.h"
#include "helix_shared_callback.h"
#include "hv/Event.h" // TimerID
#include "hv/WebSocketClient.h"
#include "i_moonraker_client.h"
#include "json_fwd.h"
#include "moonraker_discovery_sequence.h"
#include "moonraker_error.h"
#include "moonraker_events.h"
#include "moonraker_request.h"
#include "moonraker_request_tracker.h"
#include "moonraker_types.h"
#include "spdlog/spdlog.h"
#include "status_snapshot_freshness.h"

#include <atomic>
#include <chrono>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <vector>

class HttpRequest; // NAMESPACE_OK: libhv's global type; the firmware's parse-only shim has none

namespace helix {
// SubscriptionId and kInvalidSubscriptionId are defined in i_moonraker_client.h
// RequestId and kInvalidRequestId are defined in moonraker_request_tracker.h

using ::json; // Make global json alias visible in this namespace

/**
 * @brief WebSocket client for Moonraker API communication
 *
 * Implements JSON-RPC 2.0 protocol for Klipper/Moonraker integration.
 * Handles connection lifecycle, automatic reconnection, and message routing.
 * Delegates request tracking to MoonrakerRequestTracker and discovery to
 * MoonrakerDiscoverySequence.
 */
class MoonrakerClient : public hv::WebSocketClient, public IMoonrakerClient {
  public:
    MoonrakerClient(hv::EventLoopPtr loop = nullptr);
    ~MoonrakerClient();

    // Prevent copying (WebSocket client should not be copied)
    MoonrakerClient(const MoonrakerClient&) = delete;
    MoonrakerClient& operator=(const MoonrakerClient&) = delete;

    /**
     * @brief Make this a watch-only client: one that follows a printer other than the
     *        active one, for the multi-printer dashboard.
     *
     * The app's client is the active printer's: Klippy notifications and socket
     * closes write into PrinterState, and transport errors count in telemetry. A
     * watch-only client does none of that; its owner reads the printer through its own
     * subscription. Set once, before the first connect().
     *
     * @param api_key The watched printer's Moonraker API key, empty for none. The
     *        recorded credential belongs to the active printer, so a watch-only
     *        client carries its own.
     */
    void set_watch_only(std::string api_key);

    /// The `X-Api-Key` a connection to @p url sends: a watch-only client's own key, else
    /// the recorded credential when @p url is the printer it belongs to. Empty for none.
    [[nodiscard]] std::string api_key_for_connect(std::string_view url) const;

    // GcodeStoreEntry is defined in moonraker_types.h; the alias lets callers
    // name it as MoonrakerClient::GcodeStoreEntry
    using GcodeStoreEntry = ::GcodeStoreEntry;

    // Connection Lifecycle

    /**
     * @brief Connect to Moonraker WebSocket server
     *
     * Virtual to allow mock override for testing without real network connection.
     *
     * @param url WebSocket URL (e.g., "ws://127.0.0.1:7125/websocket")
     * @param on_connected Callback invoked when connection opens
     * @param on_disconnected Callback invoked when connection closes
     * @return 0 on success, non-zero on error
     */
    int connect(const char* url, helix::SharedCallback<void()> on_connected,
                helix::SharedCallback<void()> on_disconnected) override;

    /**
     * @brief Disconnect from Moonraker WebSocket server
     *
     * Virtual to allow mock override for testing without real network connection.
     *
     * Closes the WebSocket connection and resets internal state.
     * Also clears cached discovery data (hostname, sensors, fans, etc.)
     * to prevent stale data when reconnecting to a different printer.
     * Safe to call multiple times (idempotent).
     */
    void disconnect() override;

    /**
     * @brief Clear all cached discovery data
     *
     * Resets hostname, heaters, sensors, fans, LEDs to empty/default values.
     * Called automatically by disconnect() to prevent stale data when
     * switching between printers.
     */
    void clear_discovery_cache() override {
        discovery_.clear_cache();
    }

    [[nodiscard]] bool discovery_completed() const override {
        return discovery_.is_completed();
    }

    void set_non_tool_extruders(std::vector<std::string> names) override {
        discovery_.set_non_tool_extruders(std::move(names));
    }

    /**
     * @brief Force full reconnection with complete state reset
     *
     * Unlike automatic reconnection (which preserves callbacks and pending requests),
     * force_reconnect() performs a complete teardown and rebuild:
     *   1. Disconnects cleanly (if connected)
     *   2. Clears all pending requests (callbacks not invoked)
     *   3. Resets retry counter to 0
     *   4. Reconnects to the same URL
     *   5. Runs discover_printer() to re-subscribe to Moonraker events
     *
     * Use this when:
     *   - User manually requests reconnection (e.g., settings panel "Reconnect" button)
     *   - Recovering from persistent error states
     *   - After printer firmware restart
     *
     * Thread-safe. Can be called from any thread.
     */
    void force_reconnect() override;

    /**
     * @brief Enable/disable automatic reconnection
     *
     * Disabling calls setReconnect(nullptr), stopping libhv's background
     * retry loop. Re-enabling re-installs the same reconn_setting_t that
     * connect() builds (shared via apply_reconnect_settings()) so behavior
     * matches a fresh connect() call. Transient by design: the next
     * connect() unconditionally re-installs reconnect settings regardless of
     * this flag. Used by connection-test flows (setup wizard, change-host
     * modal) to probe a candidate host without a background reconnect
     * fighting the probe.
     *
     * @param enabled false to stop automatic reconnection, true to resume it
     */
    void set_auto_reconnect(bool enabled) override;

    void set_connection_callbacks(helix::SharedCallback<void()> on_connected,
                                  helix::SharedCallback<void()> on_disconnected) override;

    ConnectFailureKind last_connect_failure() const override {
        return last_connect_failure_.load(std::memory_order_relaxed);
    }

    // Subscription Management

    /**
     * @brief Register callback for status update notifications
     *
     * Invoked when Moonraker sends "notify_status_update" messages
     * (triggered by printer.objects.subscribe subscriptions).
     *
     * @param cb Callback function receiving parsed JSON notification
     * @return Subscription ID for later unsubscription (0 = invalid/failed)
     */
    SubscriptionId register_notify_update(helix::SharedCallback<void(const json&)> cb) override;
    SubscriptionId
    register_notify_frame(helix::SharedCallback<void(const NotificationPtr&)> cb) override;

    /**
     * @brief Unsubscribe from status update notifications
     *
     * Removes a previously registered notification callback.
     * Safe to call with invalid IDs (no-op).
     *
     * @param id Subscription ID returned by register_notify_update()
     * @return true if subscription was found and removed, false otherwise
     */
    bool unsubscribe_notify_update(SubscriptionId id) override;

    /**
     * @brief Register persistent callback for specific notification methods
     *
     * Unlike one-time request callbacks, these persist across multiple messages.
     * Useful for console output, prompt notifications, etc.
     *
     * @param method Notification method name (e.g., "notify_gcode_response")
     * @param handler_name Unique identifier for this handler (for unregistration)
     * @param cb Callback function receiving parsed JSON notification
     */
    void register_method_callback(const std::string& method, const std::string& handler_name,
                                  helix::SharedCallback<void(const json&)> cb) override;

    /**
     * @brief Unregister a method callback by handler name
     *
     * Removes a previously registered method-specific callback.
     * Safe to call with non-existent method/handler combinations (no-op).
     *
     * @param method Notification method name (e.g., "notify_gcode_response")
     * @param handler_name Handler name used during registration
     * @return true if handler was found and removed, false otherwise
     */
    bool unregister_method_callback(const std::string& method,
                                    const std::string& handler_name) override;

    // JSON-RPC Protocol

    /**
     * @brief Send JSON-RPC request without parameters
     *
     * Virtual to allow mock override for testing without real network connection.
     *
     * @param method RPC method name (e.g., "printer.info")
     * @return 0 on success, non-zero on error
     */
    int send_jsonrpc(const std::string& method) override;

    /**
     * @brief Send JSON-RPC request with parameters
     *
     * Virtual to allow mock override for testing without real network connection.
     *
     * @param method RPC method name
     * @param params JSON parameters object
     * @return 0 on success, non-zero on error
     */
    int send_jsonrpc(const std::string& method, const json& params) override;

    /**
     * @brief Send JSON-RPC request with one-time response callback
     *
     * Virtual to allow mock override for testing without real network connection.
     *
     * Callback is invoked once when response arrives, then removed.
     *
     * @param method RPC method name
     * @param params JSON parameters object
     * @param cb Callback function receiving response JSON
     * @return Request ID for cancellation, or kInvalidRequestId on error
     */
    RequestId send_jsonrpc(const std::string& method, const json& params,
                           helix::SharedCallback<void(const json&)> cb) override;

    /**
     * @brief Send JSON-RPC request with success and error callbacks
     *
     * Virtual to allow mock override for testing without real network connection.
     *
     * @param method RPC method name
     * @param params JSON parameters object
     * @param success_cb Callback for successful response
     * @param error_cb Callback for errors (timeout, JSON-RPC error, etc.)
     * @param timeout_ms Optional timeout override (0 = use default)
     * @param silent If true, don't emit RPC_ERROR events (for internal probes)
     * @param intent Explicit error-reporting intent (include/rpc_error_policy.h),
     *        captured from the CALLER's own callbacks before any internal
     *        wrapping. Omit it to have the tracker infer intent from @p silent
     *        and the presence of @p error_cb.
     * @return Request ID for cancellation, or kInvalidRequestId on error
     */
    RequestId send_jsonrpc(
        const std::string& method, const json& params,
        helix::SharedCallback<void(const json&)> success_cb,
        helix::SharedCallback<void(const MoonrakerError&)> error_cb, uint32_t timeout_ms = 0,
        bool silent = false,
        std::optional<helix::rpc_error_policy::CallerIntent> intent = std::nullopt) override;

    /**
     * @brief Cancel a pending JSON-RPC request
     *
     * Removes the request from the pending queue without invoking callbacks.
     * Safe to call with invalid IDs or already-completed requests (no-op).
     * The actual WebSocket message cannot be recalled once sent; this only
     * prevents callback invocation when the response arrives.
     *
     * @param id Request ID returned by send_jsonrpc()
     * @return true if request was found and cancelled, false otherwise
     */
    bool cancel_request(RequestId id) override {
        return tracker_.cancel(id);
    }

    /**
     * @brief Send G-code script command
     *
     * Virtual to allow mock override for testing without real network connection.
     *
     * Convenience wrapper for printer.gcode.script method.
     *
     * @param gcode G-code string (e.g., "G28", "M104 S210")
     * @return 0 on success, non-zero on error
     */
    int gcode_script(const std::string& gcode) override;

    /**
     * @brief Fetch G-code command history from Moonraker
     *
     * Retrieves the most recent G-code commands and responses from
     * Moonraker's gcode_store endpoint (server.gcode_store).
     *
     * @param count Maximum number of entries to retrieve
     * @param on_success Callback with vector of GcodeStoreEntry (oldest first)
     * @param on_error Callback for errors
     */
    void get_gcode_store(int count,
                         std::function<void(const std::vector<GcodeStoreEntry>&)> on_success,
                         helix::SharedCallback<void(const MoonrakerError&)> on_error) override;

    /**
     * @brief Fetch cached temperature history from Moonraker
     *
     * Retrieves ~20 minutes of 1 Hz per-sensor temperature history from
     * Moonraker's server.temperature_store endpoint. Used to seed temperature
     * graphs immediately on connect instead of waiting for live samples.
     *
     * @param on_success Callback with the parsed per-sensor store (oldest first)
     * @param on_error Callback for errors
     */
    void
    get_temperature_store(std::function<void(const TemperatureStore&)> on_success,
                          helix::SharedCallback<void(const MoonrakerError&)> on_error) override;

    /**
     * @brief Parse a server.temperature_store JSON "result" object into a TemperatureStore
     *
     * Exposed as a static helper so the JSON→struct conversion can be unit
     * tested directly against canned payloads without a live connection.
     *
     * @param result The "result" object from the RPC response (sensor-keyed)
     * @return Parsed store; empty if @p result is not an object
     */
    static TemperatureStore parse_temperature_store(const nlohmann::json& result);

    // Discovery (delegates to MoonrakerDiscoverySequence)

    /**
     * @brief Perform printer auto-discovery sequence
     *
     * Calls printer.objects.list → server.info → printer.info → printer.objects.subscribe
     * in sequence, parsing discovered objects and populating PrinterState.
     *
     * Virtual to allow mock override for testing without real printer connection.
     *
     * @param on_complete Callback invoked when discovery completes successfully
     * @param on_error Optional callback invoked if discovery fails (e.g., Klippy not connected)
     */
    void discover_printer(
        helix::SharedCallback<void()> on_complete,
        helix::SharedCallback<void(const std::string& reason)> on_error = nullptr) override;

    /**
     * @brief Parse object list from printer.objects.list response
     *
     * Categorizes Klipper objects into typed arrays (extruders, heaters, sensors, fans).
     *
     * @param objects JSON array of object names
     */
    void parse_objects(const json& objects) override {
        discovery_.parse_objects(objects);
    }

    /**
     * @brief Parse bed mesh data from Moonraker notification
     *
     * Forwards bed_mesh JSON to registered callback (MoonrakerAPI).
     * The API layer owns bed mesh data storage; Client is just the transport.
     *
     * @param bed_mesh JSON object from bed_mesh subscription
     */
    void parse_bed_mesh(const json& bed_mesh) {
        discovery_.parse_bed_mesh(bed_mesh);
    }

    /**
     * @brief Get discovered hardware data
     * @return A snapshot of the discovered hardware, copied under the discovery lock
     */
    [[nodiscard]] helix::PrinterDiscovery hardware() const override;

    /**
     * @brief Check if client has been identified to Moonraker
     *
     * After a successful server.connection.identify call, this returns true.
     * The flag is reset on disconnect to allow re-identification on reconnect.
     *
     * @return True if already identified to Moonraker on current connection
     */
    bool is_identified() const {
        return discovery_.is_identified();
    }

    /**
     * @brief Reset identification state (for testing)
     *
     * Clears the identified flag. In production, this is done automatically
     * on disconnect. Exposed for unit tests to verify state transitions.
     */
    void reset_identified() {
        discovery_.reset_identified();
    }

    ConnectionState get_connection_state() const override {
        return connection_state_;
    }

    /**
     * @brief Get URL from last connect() call
     *
     * Returns the WebSocket URL used in the most recent connect() call.
     * Empty string if never connected.
     */
    const std::string& get_last_url() const override {
        return last_url_;
    }

    /**
     * @brief Get connection generation counter
     *
     * Increments on each connect() call. Can be used to detect stale
     * callbacks from previous connections.
     */
    uint64_t connection_generation() const override {
        return connection_generation_.load();
    }

    /**
     * @brief Set callback for connection state changes
     *
     * @param cb Callback invoked when state changes (old_state, new_state)
     */
    void
    set_state_change_callback(std::function<void(ConnectionState, ConnectionState)> cb) override {
        // Under state_callback_mutex_: set_connection_state() copies this member
        // on the libhv event loop thread, so assigning it unlocked frees the old
        // target's storage while that thread is reading it.
        std::lock_guard<std::mutex> lock(state_callback_mutex_);
        state_change_callback_ = std::move(cb);
    }

    /**
     * @brief Set callback for hardware discovery (early phase)
     *
     * Called immediately after printer.objects.list is parsed, BEFORE the main
     * subscription response arrives. This allows hardware-dependent subsystems
     * (like AMS/MMU backends) to be initialized early enough to receive the
     * initial state from the subscription.
     *
     * @param cb Callback invoked with discovered hardware (early)
     */
    void
    set_on_hardware_discovered(std::function<void(const helix::PrinterDiscovery&)> cb) override {
        discovery_.set_on_hardware_discovered(std::move(cb));
    }

    /**
     * @brief Set callback for printer discovery completion
     *
     * Called after discover_printer() successfully completes auto-discovery.
     * Provides the discovered PrinterDiscovery for reactive UI updates.
     *
     * @param cb Callback invoked with discovered hardware
     */
    void set_on_discovery_complete(helix::DiscoveryCompleteCallback cb) override {
        discovery_.set_on_discovery_complete(std::move(cb));
    }

    /**
     * @brief Set callback for bed mesh updates
     *
     * Called when bed mesh data is received from Moonraker (via notify_status_update
     * or initial subscription response). The callback receives the raw JSON bed_mesh
     * object for independent parsing by MoonrakerAPI.
     *
     * @param callback Callback receiving raw bed_mesh JSON, or nullptr to disable
     */
    void set_bed_mesh_callback(helix::SharedCallback<void(const json&)> callback) override {
        discovery_.set_bed_mesh_callback(std::move(callback));
    }

    /**
     * @brief Register an additional on-connected observer
     *
     * Observers fire alongside the primary `on_connected` callback set via
     * `connect()` — on WebSocket open, on Klippy ready, and on Klippy shutdown
     * (when discovery hasn't completed). Use this for components that initialise
     * before the WebSocket is up and need to retry their RPCs once the
     * connection is established (e.g. PerformanceState's MCU discovery).
     *
     * If the client is already in CONNECTED state when the observer is
     * registered, the callback fires immediately on the calling thread — this
     * closes the race where a component registers after the WS has already
     * connected.
     *
     * @param handler_name Unique key for replace / remove
     * @param cb           Callback fired on each connection event
     */
    void add_connected_observer(const std::string& handler_name,
                                helix::SharedCallback<void()> cb) override;

    /**
     * @brief Remove a previously-registered on-connected observer
     * @return true if a handler was removed
     */
    bool remove_connected_observer(const std::string& handler_name) override;

    // Events

    /**
     * @brief Register callback for transport events
     *
     * Only one handler can be registered at a time. Registering a new
     * handler replaces the previous one.
     *
     * @param cb Callback function, or nullptr to unregister
     */
    void register_event_handler(MoonrakerEventCallback cb) override;

    /**
     * @brief Temporarily suppress disconnect modal notifications
     *
     * Call this before intentionally triggering a Klipper restart to prevent
     * the "Printer Firmware Disconnected" error modal from appearing.
     * The suppression automatically expires after the specified duration.
     *
     * @param duration_ms How long to suppress disconnect modals (default 10000ms)
     */
    void suppress_disconnect_modal(uint32_t duration_ms = 10000) override;

    /**
     * @brief Check if disconnect modal is currently suppressed
     *
     * @return true if suppress_disconnect_modal() was called recently
     */
    [[nodiscard]] bool is_disconnect_modal_suppressed() const override;

    // Configuration

    /**
     * @brief Set connection timeout in milliseconds
     *
     * @param timeout_ms Connection timeout (default 10000ms)
     */
    /// Also the dial timeout of every later reconnect, not only of the next connect().
    void set_connection_timeout(uint32_t timeout_ms) override {
        connection_timeout_ms_ = timeout_ms;
        setConnectTimeout(static_cast<int>(timeout_ms));
    }

    /**
     * @brief Set default request timeout in milliseconds
     *
     * @param timeout_ms Request timeout
     */
    void set_default_request_timeout(uint32_t timeout_ms) override {
        tracker_.set_default_timeout(timeout_ms);
    }

    /**
     * @brief How long an initial connection may keep failing before escalating
     *
     * Applies only to a client that has NEVER opened a socket. Once a session
     * has been established, staleness is owned by the health timer's
     * kMaxReconnectStallMs check instead. Default 60000ms, matching it.
     *
     * @param timeout_ms Window measured from the connect() call
     */
    void set_initial_connect_failure_timeout(uint32_t timeout_ms) {
        initial_connect_failure_ms_ = timeout_ms;
    }

    /**
     * @brief Configure timeout and reconnection parameters
     *
     * Sets all timeout and reconnection parameters from config values.
     *
     * @param connection_timeout_ms Connection timeout in milliseconds
     * @param request_timeout_ms Default request timeout in milliseconds
     * @param keepalive_interval_ms WebSocket keepalive ping interval
     * @param reconnect_min_delay_ms Minimum reconnection delay
     * @param reconnect_max_delay_ms Maximum reconnection delay
     */
    void configure_timeouts(uint32_t connection_timeout_ms, uint32_t request_timeout_ms,
                            uint32_t keepalive_interval_ms, uint32_t reconnect_min_delay_ms,
                            uint32_t reconnect_max_delay_ms) override {
        connection_timeout_ms_ = connection_timeout_ms;
        tracker_.set_default_timeout(request_timeout_ms);
        keepalive_interval_ms_ = keepalive_interval_ms;
        reconnect_min_delay_ms_ = reconnect_min_delay_ms;
        reconnect_max_delay_ms_ = reconnect_max_delay_ms;
    }

    /**
     * @brief Process timeout checks for pending requests
     *
     * Should be called periodically (e.g., from main loop) to check for timed out requests.
     * Typically called every 1-5 seconds.
     */
    void process_timeouts() override {
        tracker_.check_timeouts([this](const MoonrakerEvent& evt) { emit_event(evt); });
    }

    // Simulation Methods (for testing)

    /**
     * @brief Toggle filament runout simulation (for testing)
     *
     * No-op in real client. Mock client overrides to simulate filament runout
     * sensor triggering, allowing F-key toggling during development.
     *
     * This abstraction allows Application to call through the base class
     * without needing to know about or cast to MoonrakerClientMock.
     */
    void toggle_filament_runout_simulation() override {
        // No-op in real client - only mock client implements
    }

    /**
     * @brief Get lifetime guard for safe destructor-aware captures
     *
     * Callers capture a weak_ptr from this. When the client is destroyed,
     * the shared_ptr is reset first, so weak_ptr::lock() returns nullptr.
     * Used by SubscriptionGuard to avoid calling into a destroyed client.
     *
     * The guard is reset in exactly one place, the destructor, so it answers
     * "the client object is gone" and never "the client dropped a connection".
     * disconnect() leaves it intact, which is what keeps a reconnect cycle from
     * reading as destruction to SubscriptionGuard.
     */
    std::weak_ptr<bool> lifetime_weak() const override {
        return destruction_guard_;
    }

    // Methods used by composed classes

    /**
     * @brief Emit event to registered handler
     *
     * Thread-safe. If no handler is registered, the event is logged and dropped.
     * Public to allow MoonrakerDiscoverySequence and MoonrakerRequestTracker access.
     *
     * @param type Event type
     * @param message Human-readable message
     * @param is_error true for error events, false for warnings
     * @param details Additional details (optional)
     */
    void emit_event(MoonrakerEventType type, const std::string& message, bool is_error = false,
                    const std::string& details = "");
    void emit_event(const MoonrakerEvent& evt);

    /**
     * @brief Poll printer.info until Klippy's state settles, starting now
     *
     * For discovery finding Klippy in startup or error: with the gate closed no
     * subscription carries webhooks.state, and Moonraker never announces a failed
     * start, so without this a printer faulted at connect reads as the SHUTDOWN
     * placeholder with no reason. The first request goes out immediately rather
     * than on the next health tick. Any thread.
     *
     * @param server_reports_error server.info already answered "error":
     *        PrinterState takes ERROR at once, with no reason until printer.info
     *        answers, and a poll that runs overdue raises no klippy_never_ready.
     */
    void poll_klippy_state_until_settled(bool server_reports_error = false);

    /**
     * @brief Dispatch printer status to all registered notify callbacks
     *
     * Wraps raw status data (e.g., from subscription response) into a
     * notify_status_update notification format and dispatches to callbacks.
     * Used for both initial subscription state and incremental updates.
     * Public to allow MoonrakerDiscoverySequence access.
     *
     * @param status Raw printer status object
     * @param from_cached_snapshot true when replaying a snapshot captured earlier
     *        (see IMoonrakerClient::dispatch_status_update)
     */
    void dispatch_status_update(const json& status, bool from_cached_snapshot = false,
                                bool whole_objects = false) override;

    void replay_status_snapshot(const json& status, uint64_t generation) override;

    /**
     * @brief The subscription snapshot the discovery sequence carries was captured now
     *
     * Called on the WebSocket thread as the subscribe response lands. Fields live
     * frames write from here on are stripped from the snapshot's replay
     * (replay_status_snapshot), so the replay cannot walk them back.
     *
     * @return The generation the replay must present.
     */
    uint64_t note_status_snapshot_taken() {
        return snapshot_freshness_.start();
    }

    void set_subscription_extras_provider(std::function<json()> provider) override {
        discovery_.set_extras_provider(std::move(provider));
    }

    void refresh_subscription() override {
        discovery_.refresh_subscription();
    }

    /**
     * @brief Invoke an on_connected-style callback with exception safety.
     *
     * Shared by the onopen path and the notify_klippy_ready / notify_klippy_shutdown
     * retry paths so they all produce consistent logging and can't propagate
     * exceptions back into libhv's event loop.
     *
     * @param cb The callback to invoke; no-op if empty.
     * @param cause Short human-readable label for log messages.
     */
    void invoke_connected_callback(const helix::SharedCallback<void()>& cb, const char* cause);

    // WebSocket callback trampolines (install-once)
    // The inherited libhv std::function callbacks (onopen/onmessage/onclose) are
    // installed exactly ONCE via install_ws_callbacks() and never reassigned per
    // connect(). Reassigning them while the libhv event-loop thread is mid-invoke
    // frees the std::function's heap storage under the running lambda → UAF.
    // The trampolines forward to these real bodies, which read per-connect
    // state from last_url_/last_on_connected_/last_on_disconnected_ instead of captures.
    void on_ws_open();
    void on_ws_message(const std::string& msg);
    void on_ws_close();
    void install_ws_callbacks(); // set onopen/onmessage/onclose ONCE

  protected:
    /**
     * @brief Act on a notify_klippy_* notification once its method callbacks have run
     *
     * Sets Klippy's state, abandons pending requests and starts the printer.info poll
     * when Klippy goes away, emits the event, and reruns @p on_connected (discovery)
     * where the notification asks for it. Any other method is ignored.
     */
    void handle_klippy_notification(const std::string& method,
                                    const helix::SharedCallback<void()>& on_connected,
                                    const helix::SharedCallback<void()>& on_disconnected);

    /// One poll step: sends printer.info when a poll is active and none is in flight.
    /// The health timer drives it; a transport without one calls it itself.
    void poll_klippy_state();

    /**
     * @brief Transition to new connection state
     *
     * @param new_state The new state to transition to
     */
    void set_connection_state(ConnectionState new_state);

    /**
     * @brief Record the URL of the current connection
     *
     * connect() does this for a real connection. A subclass that simulates
     * connecting must call it too, or get_last_url() reports no connection and
     * every consumer that asks "which host are we talking to" gets the wrong
     * answer rather than an obviously missing one.
     *
     * @param url URL passed to connect()
     */
    void set_last_url(const std::string& url);

    // Notification callbacks (protected to allow mock to trigger notifications)
    // Map of subscription ID -> callback for O(1) unsubscription
    std::map<SubscriptionId, helix::SharedCallback<void(const NotificationPtr&)>> notify_callbacks_;
    std::atomic<SubscriptionId> next_subscription_id_{1}; // Start at 1 (0 = invalid)
    std::mutex callbacks_mutex_; // Protect notify_callbacks_ and method_callbacks_

    // Persistent method-specific callbacks (protected to allow mock to dispatch)
    // method_name : { handler_name : callback }
    std::map<std::string, std::map<std::string, helix::SharedCallback<void(const json&)>>>
        method_callbacks_;

    // Discovery sequence (protected to allow mock access to hardware vectors)
    MoonrakerDiscoverySequence discovery_;

    // Fields live frames wrote since the discovery snapshot was captured.
    helix::StatusSnapshotFreshness snapshot_freshness_;

    /// Hands @p status, already ordered against the snapshot replay, to every notify
    /// callback, then to on_status_delivered().
    void deliver_status(const json& status, bool from_cached_snapshot, bool whole_objects);

    /// Runs after the notify callbacks for each status dispatch_status_update() or
    /// replay_status_snapshot() delivers, with the notification they received.
    virtual void on_status_delivered(const json& notification) {
        (void)notification;
    }

    /**
     * @brief Gate for outbound sends — true only when connection_state_ ==
     *        CONNECTED.
     *
     * libhv's WebSocketClient::send only checks `channel != NULL`, NOT the WS
     * protocol state. Sends issued during CONNECTING / WS_UPGRADING /
     * RECONNECTING write WS frame bytes onto a stream that's not in WS-frame
     * phase — Moonraker silently drops the malformed bytes and the request
     * stalls indefinitely (#909).
     *
     * Virtual as a subclass seam. MoonrakerClientMock does not override it: it
     * overrides the send_jsonrpc() overloads that consult it.
     *
     * @param method RPC method name (used for diagnostic logging only)
     * @return true if it is safe to issue a send right now
     */
    virtual bool ready_to_send(const char* method) const;

  private:
    // Request tracker (pending requests, timeouts, response routing)
    MoonrakerRequestTracker tracker_;

    /// set_watch_only(): this client writes nothing to the active printer's state.
    std::atomic_bool watch_only_{false};
    /// The watched printer's API key; read only when watch_only_ is set.
    std::string watch_api_key_;

    // Connection state tracking
    std::atomic_bool was_connected_;
    std::atomic<ConnectionState> connection_state_;
    std::atomic_bool is_destroying_{false}; // Prevent callbacks during destruction
    std::atomic<uint64_t> connection_generation_{
        0}; // Increments on each connect(), used to invalidate stale discovery callbacks
    std::function<void(ConnectionState, ConnectionState)> state_change_callback_;
    mutable std::mutex state_callback_mutex_; // Protect state_change_callback_ during destruction
    uint32_t connection_timeout_ms_;

    // The upgrade request libhv sends, handed over once before any open(). open() only
    // merges headers into it, so connect() sets or erases the API key here itself.
    std::shared_ptr<HttpRequest> upgrade_request_;

    // Connection parameters (from config)
    uint32_t keepalive_interval_ms_;
    uint32_t reconnect_min_delay_ms_;
    uint32_t reconnect_max_delay_ms_;

    // Stored connection info for force_reconnect()
    std::string last_url_;                                  // URL used in last connect()
    helix::SharedCallback<void()> last_on_connected_;       // Callback from last connect()
    helix::SharedCallback<void()> last_on_disconnected_;    // Callback from last connect()
    helix::SharedCallback<void()> last_discovery_complete_; // Callback from last discover_printer()
    mutable std::mutex reconnect_mutex_;                    // Protect stored connection info

    // Additional on-connected observers (multi-listener, fired alongside
    // last_on_connected_ inside invoke_connected_callback).
    std::map<std::string, helix::SharedCallback<void()>> connected_observers_;
    mutable std::mutex connected_observers_mutex_;

    // Event handler for transport events (decouples from UI layer)
    MoonrakerEventCallback event_handler_;
    mutable std::mutex event_handler_mutex_;

    // Serialize connect()/disconnect() calls — close/callback-setup/open is not
    // atomic and concurrent callers race on libhv internal state and callback
    // assignment.  Recursive because force_reconnect() calls both.
    mutable std::recursive_mutex connect_mutex_;

    // Disconnect modal suppression (for intentional restarts)
    std::chrono::steady_clock::time_point suppress_disconnect_modal_until_{};
    mutable std::mutex suppress_mutex_;

    // Callback synchronization mutex
    // Callbacks take a shared (read) lock; the destructor takes an exclusive (write) lock.
    // This ensures all in-flight callbacks complete before destruction proceeds.
    // disconnect() drains this from the UI thread via drain_shared_holders(), which is
    // bounded — an unbounded acquire there freezes the main loop permanently.
    mutable std::shared_mutex callback_lifecycle_mutex_;

    bool ws_callbacks_installed_ =
        false; // guarded by connect_mutex_; install-once trampolines (no per-connect
               // reassignment — prevents UAF on the libhv thread)

    // Periodic health-check timer (runs on libhv event loop thread)
    // Checks request timeouts and reconnection staleness independently of message flow.
    // Written on the loop thread (on_ws_open starts it) and read and written on the
    // caller's thread (disconnect() stops it, force_reconnect() from the main thread),
    // hence atomic.
    std::atomic<hv::TimerID> health_timer_id_{0};
    static constexpr int kHealthCheckIntervalMs = 5000;

    void start_health_timer();
    void stop_health_timer();
    /// One health-timer tick at @p now: request timeouts, the Klippy state poll, a
    /// stalled discovery pass, reconnect staleness. The timer calls it under
    /// callback_lifecycle_mutex_.
    void on_health_tick(std::chrono::steady_clock::time_point now);

    /// How long a discovery pass may wait on one request before it is started again:
    /// the request timeout, after which every request has an answer, and two ticks.
    [[nodiscard]] std::chrono::milliseconds discovery_stall_limit() const {
        return std::chrono::milliseconds(tracker_.get_default_timeout() +
                                         2 * kHealthCheckIntervalMs);
    }

    // Builds the reconn_setting_t from reconnect_min_delay_ms_/reconnect_max_delay_ms_
    // and installs it via setReconnect(). Shared by connect() and
    // set_auto_reconnect(true) so both paths install identical reconnect
    // behavior — no duplicated reconn_setting_t construction.
    void apply_reconnect_settings();

    // Both staleness anchors below are stored as raw tick counts rather than
    // time_point. time_point is trivially copyable so std::atomic<time_point>
    // is legal, but it is not guaranteed lock-free on every target we ship;
    // the underlying rep is a plain 64-bit integer everywhere.
    using SteadyTicks = std::chrono::steady_clock::rep;

    /// Tick count of steady_clock::now(), for the anchors below. 0 means unset.
    static SteadyTicks steady_ticks_now() {
        return std::chrono::steady_clock::now().time_since_epoch().count();
    }

    /// Milliseconds elapsed since an anchor captured by steady_ticks_now().
    static long long steady_ms_since(SteadyTicks anchor) {
        const std::chrono::steady_clock::duration d{steady_ticks_now() - anchor};
        return std::chrono::duration_cast<std::chrono::milliseconds>(d).count();
    }

    // Reconnection staleness detection. Read by the health timer on the libhv
    // event loop thread, written by set_connection_state(), which any thread may
    // call — force_reconnect() drives it from the main thread.
    std::atomic<SteadyTicks> reconnect_started_at_{0};
    static constexpr int kMaxReconnectStallMs = 60000;

    // Initial-connection staleness detection — the never-connected counterpart
    // of the above. The health timer cannot own this: it is started from
    // on_ws_open(), which by definition never runs here. Anchor is set by
    // connect(); the check runs on the onclose path, which libhv already drives
    // once per retry, so this needs no timer of its own.
    // Read on the libhv event loop thread; connect() sets the anchor from
    // whichever thread called it. The latch below being atomic is not enough on
    // its own — the anchor is read in the same expression and needs the same
    // treatment.
    std::atomic<SteadyTicks> connect_started_at_{0};
    std::atomic<bool> initial_failure_notified_{false};
    // Written on the libhv event loop thread when a never-opened attempt closes,
    // read by the UI thread after its on_disconnected callback.
    std::atomic<ConnectFailureKind> last_connect_failure_{ConnectFailureKind::Unknown};
    uint32_t initial_connect_failure_ms_{60000};

    /// Klippy's state is polled from printer.info after notify_klippy_disconnected
    /// (and from poll_klippy_state_until_settled() when discovery finds it down),
    /// because Moonraker announces a successful start (notify_klippy_ready) but never
    /// a failed one: without the poll a startup error reads as SHUTDOWN forever. The
    /// health timer drives it; it ends on a ready/shutdown/error answer, on
    /// notify_klippy_ready, on a socket close, or after kKlippyStatePollMaxMs, which only
    /// slows a poll that a deferred discovery waits on.
    /// Shared with the poll's response callbacks so they never capture `this`.
    struct KlippyStatePoll {
        std::atomic<SteadyTicks> started_at{0}; ///< 0 = not polling
        std::atomic<uint64_t> generation{0};    ///< Bumped on every start and stop
        std::atomic<bool> in_flight{false};
        /// Started by a discovery that deferred, rather than by Klippy going away.
        std::atomic<bool> for_discovery{false};
        /// Moonraker named Klippy's state, so an unanswered poll is not a
        /// Klipper that never came up.
        std::atomic<bool> server_reports_error{false};
        /// That discovery can run now: the next health tick past rerun_not_before
        /// reruns it.
        std::atomic<bool> rediscover{false};
        std::atomic<SteadyTicks> asked_at{0};         ///< When printer.info was last sent
        std::atomic<bool> overdue{false};             ///< Past kKlippyStatePollMaxMs
        std::atomic<int> reruns{0};                   ///< Reruns since the last stop
        std::atomic<SteadyTicks> rerun_not_before{0}; ///< 0 = the first rerun waits for nothing
    };
    std::shared_ptr<KlippyStatePoll> klippy_state_poll_ = std::make_shared<KlippyStatePoll>();
    static constexpr int kKlippyStatePollMaxMs = 120000;
    static constexpr int kKlippyStateSlowPollMs = 60000;

    void start_klippy_state_poll();
    void stop_klippy_state_poll(const char* why);
    /// Rerun a discovery that deferred on Klippy's state, once the poll has seen
    /// it settle. notify_klippy_ready cannot be relied on for this: Moonraker can
    /// send it while server.info still answers "startup", and never sends another.
    /// The first rerun is immediate; while the server keeps answering "startup"
    /// each one after it waits longer (MoonrakerDiscoverySequence::retry_delay()).
    void rediscover_after_settle(std::chrono::steady_clock::time_point now);

    // Object-destruction guard, and the only liveness guard this client has. Reset
    // ONLY in the destructor. The install-once WS trampolines capture a weak_ptr to
    // it and check it before touching `this`; lifetime_weak() exposes it to
    // SubscriptionGuard and other holders that need to detect that the
    // MoonrakerClient instance itself is gone. There is no second, disconnect-scoped
    // guard beside it: disconnect() does not stop callback dispatch, so there would
    // be nothing for one to signal.
    std::shared_ptr<bool> destruction_guard_ = std::make_shared<bool>(true);

    friend class MoonrakerClientTestAccess;
};

} // namespace helix
