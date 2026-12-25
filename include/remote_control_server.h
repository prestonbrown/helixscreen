// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

/**
 * @file remote_control_server.h
 * @brief Unix domain socket server for remote control of HelixScreen
 *
 * Provides a JSON-RPC 2.0 interface over a Unix domain socket for controlling
 * a running HelixScreen instance. Commands are dispatched to the LVGL main
 * thread via queue_update() + std::promise for thread-safe execution.
 *
 * Usage:
 *   RemoteControlServer server;
 *   server.start(config);
 *   // ... app runs ...
 *   server.stop();
 */

#include "json_fwd.h"
#include "remote_transport.h"

#include <atomic>
#include <cstddef>
#include <functional>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

struct _lv_timer_t;

namespace helix {

/**
 * @brief Configuration for the remote-control server's wire transport.
 *
 * The default is a local Unix domain socket. HTTP/TCP is opt-in (LAN control +
 * the base for the post-1.0 web config UI) and binds loopback unless a bind
 * host is given.
 */
struct RemoteConfig {
    enum class Transport { UnixSocket, Http };

    Transport transport = Transport::UnixSocket;
    std::string socket_path;             // UnixSocket: resolved socket path.
    std::string http_bind = "127.0.0.1"; // Http: bind address.
    int http_port = 7130;                // Http: TCP port.
    std::string http_token;              // Http: bearer token gating off-box binds.
};

/**
 * @brief Why an HTTP listener may or may not bind a given address
 *
 * The HTTP endpoint exposes the whole ctl command set, which can drive any
 * widget in the UI, so an address reachable from off-box only comes up behind
 * a bearer token. Loopback needs none: reaching it already requires local
 * access, which the Unix socket transport grants anyway.
 */
enum class HttpBindDecision {
    Allow,
    InvalidHost,   ///< Not a numeric IPv4 address, which is all inet_pton accepts.
    TokenRequired, ///< Off-box address with no token configured.
    TokenTooWeak,  ///< Off-box address with a token below the length floor.
};

/// Shortest token accepted for an off-box bind, in bytes.
inline constexpr size_t kMinHttpTokenLength = 16;

/**
 * @brief Decide whether @p bind_host may be bound with @p token configured
 *
 * Pure, so the policy is exercised without opening a socket.
 */
HttpBindDecision decide_http_bind(const std::string& bind_host, const std::string& token);

/**
 * @brief Check an Authorization header value against the configured token
 *
 * Expects `Bearer <token>`, scheme matched case-insensitively per RFC 7235,
 * compared in constant time. False when @p expected is empty, so an absent
 * configuration authenticates nobody.
 */
bool http_token_matches(const std::string& expected, const std::string& authorization);

/**
 * @brief JSON-RPC 2.0 remote control server over a pluggable transport
 *
 * Singleton that listens on a Unix socket for JSON-RPC requests.
 * All UI-affecting commands are dispatched to the LVGL main thread
 * via queue_update() and block on a std::promise until complete.
 *
 * Thread model:
 * - Accept loop runs in a dedicated background thread
 * - Client handling is sequential (one at a time, sufficient for CLI model)
 * - Command handlers post work to UI thread and wait for result
 */
class RemoteControlServer {
  public:
    RemoteControlServer() = default;
    ~RemoteControlServer();

    // Non-copyable
    RemoteControlServer(const RemoteControlServer&) = delete;
    RemoteControlServer& operator=(const RemoteControlServer&) = delete;

    /**
     * @brief Start the server on the configured transport
     * @param config Transport selection and parameters
     * @return true on success, false on error
     */
    bool start(const RemoteConfig& config);

    /**
     * @brief Stop the server and release the transport
     */
    void stop();

    /**
     * @brief Check if server is running
     */
    bool is_running() const {
        return running_.load();
    }

    /**
     * @brief Human-readable endpoint of the active transport (empty if stopped)
     */
    std::string endpoint() const {
        return transport_ ? transport_->endpoint() : std::string();
    }

    using CommandHandler = std::function<nlohmann::json(const nlohmann::json& params)>;

    /**
     * @brief Register a custom command handler
     * @param method JSON-RPC method name
     * @param handler Function that takes params and returns result
     * @note Must be called before start() — not thread-safe with concurrent dispatch
     */
    void register_handler(const std::string& method, CommandHandler handler);

  private:
    // Process a single JSON-RPC request and return the response string.
    // Passed to the transport as its RequestHandler.
    std::string process_request(const std::string& request_line);

    // Dispatch a JSON-RPC method call
    nlohmann::json dispatch(const std::string& method, const nlohmann::json& params,
                            const nlohmann::json& id);

    // Register built-in command handlers
    void register_builtin_handlers();

    // Navigation and state handlers
    nlohmann::json handle_ping(const nlohmann::json& params);
    nlohmann::json handle_navigate(const nlohmann::json& params);
    nlohmann::json handle_go_back(const nlohmann::json& params);
    nlohmann::json handle_list_panels(const nlohmann::json& params);
    nlohmann::json handle_list_components(const nlohmann::json& params);
    nlohmann::json handle_list_callbacks(const nlohmann::json& params);
    nlohmann::json handle_perf(const nlohmann::json& params);
    nlohmann::json handle_motion(const nlohmann::json& params);
    nlohmann::json handle_get_current(const nlohmann::json& params);
    /// Absolute locator for a target, so `cd` can record where it landed.
    nlohmann::json handle_resolve(const nlohmann::json& params);
    nlohmann::json handle_screenshot(const nlohmann::json& params);
    nlohmann::json handle_status(const nlohmann::json& params);
    nlohmann::json handle_demo(const nlohmann::json& params);
    nlohmann::json handle_open(const nlohmann::json& params);

    // Subject and unfreeze handlers
    nlohmann::json handle_get_subject(const nlohmann::json& params);
    nlohmann::json handle_set_subject(const nlohmann::json& params);
    nlohmann::json handle_list_subjects(const nlohmann::json& params);
    nlohmann::json handle_wait_for(const nlohmann::json& params);
    nlohmann::json handle_wait_idle(const nlohmann::json& params);

    // Determinism toggle: stop/resume animations + periodic timers for
    // reproducible captures. See docs/devel/HELIXCTL.md "Diagnostics & lifecycle".
    nlohmann::json handle_freeze(const nlohmann::json& params);
    nlohmann::json handle_resize(const nlohmann::json& params);
    nlohmann::json handle_unfreeze(const nlohmann::json& params);

    // Widget interaction handlers
    nlohmann::json handle_click(const nlohmann::json& params);
    nlohmann::json handle_set_widget_value(const nlohmann::json& params);
    nlohmann::json handle_scenario(const nlohmann::json& params);
    nlohmann::json handle_list_scenarios(const nlohmann::json& params);

    // Introspection: enumerate named, interactable widgets on the live screen
    nlohmann::json handle_describe_screen(const nlohmann::json& params);

    // Scroll a named widget into view, or scroll a container by a delta
    nlohmann::json handle_scroll(const nlohmann::json& params);
    nlohmann::json handle_focus(const nlohmann::json& params);

    // Read a widget's text (label/textarea/dropdown), descending into a
    // composite (e.g. a button) to find the first text-bearing descendant.
    nlohmann::json handle_text(const nlohmann::json& params);
    nlohmann::json handle_set_text(const nlohmann::json& params);

    // Read a widget's LVGL states (checked/disabled/focused/pressed) and the
    // hidden/clickable/scrollable flags. Descends a composite row to its
    // value-control the same way click/set_value do, so `state <row>` reports
    // on what those commands would act.
    nlohmann::json handle_state(const nlohmann::json& params);

    // Synthetic pointer: drives LVGL's real input pipeline so gestures
    // (long-press, drag, slide-to-select, scroll-vs-tap) are testable. Widget-level
    // `click` cannot reach any of that — see remote_pointer.h.
    nlohmann::json handle_pointer_press(const nlohmann::json& params);
    nlohmann::json handle_pointer_move(const nlohmann::json& params);
    nlohmann::json handle_pointer_release(const nlohmann::json& params);
    nlohmann::json handle_pointer_tap(const nlohmann::json& params);
    /// Press keys through a synthetic keypad, as a TV remote does: {"keys": ["down", "ok"]}.
    nlohmann::json handle_key(const nlohmann::json& params);
    nlohmann::json handle_overflow(const nlohmann::json& params);
    nlohmann::json handle_home(const nlohmann::json& params);
    /// Press, hold past the long-press threshold, and release, all without
    /// returning to the client. See the comment on the implementation for why the
    /// hold cannot live in the caller's shell.
    nlohmann::json handle_pointer_long_press(const nlohmann::json& params);

    /// Apply a synthetic pointer state on the UI thread, then block (on the calling
    /// transport thread) until LVGL has sampled the device, so callers can sequence
    /// press/move/release without racing the indev timer.
    nlohmann::json apply_pointer_state(int32_t x, int32_t y, bool pressed, const char* what);
    nlohmann::json handle_geom(const nlohmann::json& params);
    nlohmann::json handle_get_const(const nlohmann::json& params);

    // Reset the inactivity timer / dismiss the screensaver (like a real touch)
    nlohmann::json handle_wake(const nlohmann::json& params);
    nlohmann::json handle_preview_screensaver(const nlohmann::json& params);

    // Ask the app to exit its main loop (app_request_quit)
    nlohmann::json handle_shutdown(const nlohmann::json& params);

    // Return to a known screen (home, no overlays/modals) so one app instance
    // can serve a whole test session instead of paying a boot per test.
    nlohmann::json handle_reset(const nlohmann::json& params);

    // Tail the in-memory log ring buffer
    nlohmann::json handle_log(const nlohmann::json& params);

    // Execute a function on the UI thread and wait for result
    nlohmann::json execute_on_ui_thread(std::function<nlohmann::json()> fn);

    // Wake the display and wait, briefly, for it to show the active screen again.
    // A sleeping display finishes waking on the main loop after the current
    // update batch, and until then every widget on the screen is hidden.
    // Transport thread only.
    void wake_and_await_screen();

    // State
    std::atomic<bool> running_{false};
    std::unique_ptr<IRemoteTransport> transport_;

    // Command registry
    std::unordered_map<std::string, CommandHandler> handlers_;

    /// Timers `freeze` paused, so `unfreeze` resumes exactly that set and
    /// never resumes one that was already paused by its own owner.
    std::vector<_lv_timer_t*> paused_timers_;

    /// Guards against a second `freeze` re-scanning while already frozen,
    /// which would find every timer already paused, track none of them, and
    /// make `unfreeze` forget the original set — leaving it paused forever.
    bool frozen_ = false;

    /// The real animations_enabled value at the moment `freeze` was called,
    /// so `unfreeze` restores it exactly rather than assuming "on". Captured
    /// once per freeze/unfreeze cycle, not on an idempotent re-freeze.
    bool pre_freeze_animations_enabled_ = true;
};

/**
 * @brief Resolve the socket path using standard fallback logic
 *
 * Priority: override > $XDG_RUNTIME_DIR/helixscreen-control.sock > /tmp/helixscreen-control.sock
 *
 * @param override User-specified path (empty = use defaults)
 * @return Resolved socket path
 */
std::string resolve_socket_path(const std::string& override_path = "");

} // namespace helix
