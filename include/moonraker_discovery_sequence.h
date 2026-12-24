// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "helix_shared_callback.h"
#include "i_moonraker_client.h"
#include "webcam_selection.h"

#include <atomic>
#include <chrono>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "hv/json.hpp" // JSON_HPP_OK: json members held by value

namespace helix {

class MoonrakerClient; // Forward declaration
class PrinterDiscovery;

/**
 * @brief Owns the multi-step async printer discovery flow
 *
 * Discovery timeline:
 * 1. server.connection.identify → identified
 * 2. server.info → klippy_state gate (abort if not ready/shutdown)
 * 3. printer.objects.list → parse_objects() → on_hardware_discovered (silent)
 * 4. server.info → Moonraker version, Spoolman/webcam detection
 * 5. printer.info → hostname, software_version
 * 6. MCU queries → firmware versions
 * 7. printer.objects.subscribe → initial state dispatched
 * 8. on_discovery_complete
 */
class MoonrakerDiscoverySequence {
  public:
    explicit MoonrakerDiscoverySequence(MoonrakerClient& client);
    /// Retires any webcam probe still running, so a printer switch never shows
    /// the old printer's cameras.
    ~MoonrakerDiscoverySequence();

    // Non-copyable (has mutex, references)
    MoonrakerDiscoverySequence(const MoonrakerDiscoverySequence&) = delete;
    MoonrakerDiscoverySequence& operator=(const MoonrakerDiscoverySequence&) = delete;

    /**
     * @brief Start the discovery sequence
     *
     * Begins with server.connection.identify, then checks Klippy readiness
     * via server.info gate before chaining through
     * objects.list → server.info → printer.info → MCU queries → subscribe.
     *
     * @param on_complete Called when discovery finishes successfully
     * @param on_error Called if discovery fails (e.g., Klippy not connected)
     */
    void start(helix::SharedCallback<void()> on_complete,
               helix::SharedCallback<void(const std::string& reason)> on_error = nullptr);

    /**
     * @brief Parse Klipper object list into typed hardware vectors
     *
     * Categorizes objects into heaters, sensors, fans, LEDs, steppers,
     * filament sensors and MCUs.
     *
     * @param objects JSON array of object name strings
     */
    void parse_objects(const json& objects);

    /**
     * @brief Forward bed mesh data to registered callback
     * @param bed_mesh JSON from bed_mesh subscription
     */
    void parse_bed_mesh(const json& bed_mesh);

    /** @brief Reset identification state (call on disconnect) */
    void reset_identified() {
        identified_.store(false);
    }

    /**
     * @brief Reset the per-connection completion flag.
     *
     * Must be called on every disconnect so that the next connection's
     * notify_klippy_* handlers correctly retry discovery if the gate rejected
     * the initial attempt, and after the pending requests were failed, so a retry
     * their errors scheduled goes too. Paired with reset_identified().
     */
    void reset_completion() {
        cancel_retry();
        discovery_completed_.store(false);
        reset_subscription_state();
    }

    /// See IMoonrakerClient::set_subscription_extras_provider.
    void set_extras_provider(std::function<json()> provider);

    /// See IMoonrakerClient::refresh_subscription.
    void refresh_subscription();

    /** @brief Check if identified to Moonraker */
    [[nodiscard]] bool is_identified() const {
        return identified_.load();
    }

    /**
     * @brief Whether a discovery has successfully completed on the current connection.
     *
     * Used by the Klippy-state notification handlers to decide whether a
     * transition to ready/shutdown should trigger a retry.
     */
    [[nodiscard]] bool is_completed() const {
        return discovery_completed_.load();
    }

    /**
     * @brief Start a pass again when it has stopped moving without a result.
     *
     * Every step of a pass either sends the next request or ends the pass (complete,
     * deferred, failed, socket closed), and every request is answered or timed out
     * within the request timeout. A pass that has sent nothing for longer than
     * @p limit is therefore waiting on a reply that was dropped or a step that never
     * continued, and without a subscription the screen shows nothing live
     * (prestonbrown/helixscreen#2273). It is started again with the callbacks it was
     * started with, and the step it was waiting on is logged.
     *
     * Each restart doubles the wait before the next one. A pass still stuck after
     * kMaxStallRestarts restarts fails like any other (retry_if_due()). A pass started from outside
     * (connect, notify_klippy_*, the wizard) begins the count again.
     *
     * WebSocket thread (the health tick); safe against start() on any thread.
     *
     * @return true when it started a pass again
     */
    bool restart_if_stalled(std::chrono::steady_clock::time_point now,
                            std::chrono::milliseconds limit);

    /**
     * @brief Run discovery again once the wait after a failed pass is over.
     *
     * A pass fails when a request it cannot continue without errors or times out: the
     * Klippy gate and version server.info, printer.objects.list, printer.info, and a
     * printer.objects.subscribe nobody answered. Moonraker can do that while its socket
     * stays up, and then neither a reconnect nor notify_klippy_ready may ever come
     * (prestonbrown/helixscreen#2384).
     *
     * Only a pass started without an on_error is retried; one with it has told its
     * caller, who decides. The waits are retry_delay(), for as long as the socket is up.
     * A pass started from outside, a disconnect or a completed pass cancels the retry.
     *
     * WebSocket thread (the health tick); safe against start() on any thread.
     *
     * @return true when it started a pass
     */
    bool retry_if_due(std::chrono::steady_clock::time_point now);

    /// Forget a scheduled retry and the run of failures behind it.
    void cancel_retry();

    /// The wait before attempt @p attempt (0 = the first retry): doubles from 5 seconds,
    /// up to a minute.
    [[nodiscard]] static std::chrono::milliseconds retry_delay(int attempt);

    /// The pass has its result, or its socket closed: nothing is waited on. A close
    /// ends the pass, and the next connection runs discovery from its open.
    void end_pass();

    /** @brief Clear all cached discovery data (vectors + hardware) */
    void clear_cache();

    /**
     * @brief Extruders that are not tools, for every later parse_objects().
     *
     * Any thread. Stored under hardware_mutex_ and handed to hardware_ there, so a
     * parse on the WebSocket thread sees the whole list or none of it; clear_cache()
     * hands it to the fresh PrinterDiscovery.
     */
    void set_non_tool_extruders(std::vector<std::string> names);

    /** @brief Get a thread-safe snapshot of discovered hardware data */
    [[nodiscard]] PrinterDiscovery hardware() const;

    /** @brief Mutate hardware_ under lock (for kinematics update from BG thread, etc.) */
    template <typename Fn> void modify_hardware(Fn&& fn) {
        std::lock_guard<std::mutex> lock(hardware_mutex_);
        fn(*hardware_);
    }

    /** @brief Set callback for early hardware discovery phase (after parse_objects) */
    void set_on_hardware_discovered(std::function<void(const PrinterDiscovery&)> cb) {
        on_hardware_discovered_ = std::move(cb);
    }

    /**
     * @brief Set callback for discovery completion (after subscription)
     *
     * The callback receives the discovered hardware AND the initial status from the
     * subscription response. Callers MUST dispatch the initial status AFTER initializing
     * subsystems (e.g., init_fans) to avoid race conditions where status updates are
     * processed before fan/sensor subjects exist.
     */
    void set_on_discovery_complete(DiscoveryCompleteCallback cb) {
        on_discovery_complete_ = std::move(cb);
    }

    /** @brief Set callback for bed mesh updates */
    void set_bed_mesh_callback(helix::SharedCallback<void(const json&)> cb) {
        std::lock_guard<std::mutex> lock(callbacks_mutex_);
        bed_mesh_callback_ = std::move(cb);
    }

    // Callback invocation (for mock to trigger discovery callbacks)

    /** @brief Invoke the on_hardware_discovered callback with current hardware */
    void invoke_hardware_discovered();

    /** @brief Invoke the on_discovery_complete callback with current hardware (mock use) */
    void invoke_discovery_complete();

    // Mock-owned hardware lists (real discovery reads PrinterDiscovery)
    // Thread safety: mutable accessors must only be called before start() or
    // from the same thread as discovery callbacks. Not safe for concurrent use.

    std::vector<std::string>& heaters() {
        return heaters_;
    }
    std::vector<std::string>& sensors() {
        return sensors_;
    }
    std::vector<std::string>& fans() {
        return fans_;
    }
    std::vector<std::string>& leds() {
        return leds_;
    }
    std::vector<std::string>& filament_sensors() {
        return filament_sensors_;
    }

    const std::vector<std::string>& heaters() const {
        return heaters_;
    }
    const std::vector<std::string>& sensors() const {
        return sensors_;
    }
    const std::vector<std::string>& fans() const {
        return fans_;
    }
    const std::vector<std::string>& leds() const {
        return leds_;
    }
    const std::vector<std::string>& filament_sensors() const {
        return filament_sensors_;
    }

  private:
    /**
     * @brief Check if the current discovery sequence is stale
     *
     * Returns true if the connection has been recycled since start() was called,
     * meaning any in-flight callbacks should be silently dropped.
     */
    bool is_stale() const;

    /** @brief Check if a captured sequence number matches the current discovery */
    bool is_current_sequence(uint64_t seq) const;

    /// The identify failed because Moonraker refused the login: every later request would
    /// fail the same way, so discovery stops and the refusal is reported once. False for
    /// any other error, which discovery carries on past.
    bool stop_for_refused_login(uint64_t seq, const MoonrakerError& err);

    /// End pass @p seq and hand @p reason to its on_error, once, dropping on_complete with
    /// it. A pass started since owns the callbacks and the step marker, so a stale @p seq
    /// does nothing. For an end a retry would not help: a deferral, which the Klippy state
    /// poll reruns, and a refused login.
    void report_discovery_error(uint64_t seq, const std::string& reason);

    /// Pass @p seq cannot go on without a request that failed. The first of a run of
    /// failures is announced (DISCOVERY_FAILED); then the pass goes to its on_error, or
    /// without one waits for retry_if_due().
    void fail_pass(uint64_t seq, const std::string& reason,
                   std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now());

    /// The version server.info or printer.info request of pass @p seq failed.
    void on_step_failed(uint64_t seq, const char* method, const MoonrakerError& err);

    // The identify reply: a refused login stops discovery, anything else carries on to the
    // Klippy gate.
    void on_identified(uint64_t seq, const json& identify_response);
    void on_identify_failed(uint64_t seq, const MoonrakerError& err);

    /**
     * @brief Continue discovery after server.connection.identify
     *
     * Calls server.info to check klippy_state (gate). If Klippy is ready
     * or shutdown, proceeds to continue_discovery_objects(). Otherwise aborts.
     */
    void continue_discovery(uint64_t seq);

    // The gate's server.info reply: ready or shutdown goes on to the object list; any other
    // state runs the partial discovery and defers, and a failed request aborts.
    void on_klippy_gate(uint64_t seq, const json& server_info_response);
    void on_klippy_gate_failed(uint64_t seq, const MoonrakerError& err);

    /**
     * @brief Discover Moonraker-managed power devices (fire-and-forget)
     *
     * Queries machine.device_power.devices and populates PowerDeviceState.
     * Called both during full discovery and as partial discovery when
     * Klippy is not ready (power devices only need Moonraker, not Klipper).
     */
    void discover_power_devices();

    /**
     * @brief Discover Moonraker sensors (fire-and-forget)
     *
     * Queries server.sensors.list and populates SensorState with initial values.
     * Called alongside discover_power_devices() during both partial and full discovery.
     */
    void discover_sensors();

    /**
     * @brief Read @p app's version from update_manager (fire-and-forget)
     *
     * For a placeholder version, Moonraker's from server.info (@p app
     * "moonraker") or Klipper's from printer.info (@p app "klipper"), as a
     * checkout without tags or an install outside git reports:
     * machine.update.status may still know its tag or commit. Publishes to
     * hardware_ (for the discovery snapshot) and PrinterState (for a reply
     * landing after it).
     */
    void fetch_update_manager_version(uint64_t seq, const std::string& app);

    /// fetch_update_manager_version() for @p app when @p version is a
    /// placeholder and the server lists update_manager.
    void fetch_version_if_placeholder(uint64_t seq, const std::string& app,
                                      const std::string& version);

    /**
     * @brief Publish both software versions while Klippy is not ready
     *
     * Versions need only Moonraker: @p server_info (the gate's server.info
     * result) names Moonraker's, and printer.info answers with Klipper's even
     * while Klippy is in error or starting up. The rest of discovery waits for
     * Klippy; this keeps the Printer Manager from showing no versions meanwhile.
     */
    void publish_versions_without_klippy(uint64_t seq, const json& server_info);

    /**
     * @brief Record the hardware fields carried by a machine.system_info reply
     *
     * OS distribution name, CPU architecture, and the model string a vendor
     * firmware may publish as `system_info.machine_name`. The same reply also
     * carries the camera `service_state` detect_webcam() cross-checks, which is
     * why one query feeds both.
     */
    void parse_system_info(const json& sys_response);

    /**
     * @brief Publish the printer's identity string
     *
     * `printer.info` reports the host's own name, which on a stock vendor image
     * is the distro default and names nothing. A firmware that publishes
     * `machine_name` is naming the machine itself, so that wins whenever it is
     * present. Both replies are in flight at once and either may land first, so
     * precedence lives here rather than in whichever handler ran last.
     *
     * Caller must hold hardware_mutex_.
     */
    void publish_identity_locked();

    /**
     * @brief Detect a usable webcam and publish the answer (fire-and-forget)
     *
     * Queries server.webcams.list, cross-checks that the service serving the
     * chosen entry is actually running, probes an absolute snapshot URL for
     * reachability, and falls back to probing local camera endpoints.
     *
     * @param service_state `service_state` out of machine.system_info, or an
     *        empty object when that query failed — which reads as "assume
     *        available" (prestonbrown/helixscreen#1351).
     * @param probe_local_endpoints Fall back to probing loopback camera ports
     *        when the registry has nothing usable; see
     *        helix::board::Info::local_camera_probe_safe for where that is allowed.
     * @param refresh The list changed under a running session: cameras that
     *        worked and are listed as before stay as they are, and a failed
     *        request changes nothing.
     */
    void detect_webcam(json service_state, bool probe_local_endpoints, bool refresh = false);

    /// Whether detect_webcam() may probe loopback camera ports on this board.
    [[nodiscard]] bool should_probe_local_cameras() const;

    /// Detect the webcams again, on Moonraker's word that its list changed.
    void refresh_webcams();

    /**
     * @brief Continue discovery after Klippy readiness gate passes
     *
     * Chains: objects.list → server.info → printer.info → MCU queries → subscribe
     */
    void continue_discovery_objects(uint64_t seq);

    struct McuQueryState;

    // One step per reply of the discovery chain. Every step taking a sequence number drops
    // a reply from a superseded pass or a recycled connection before touching anything.
    void on_objects_listed(uint64_t seq, const json& response);
    void on_objects_list_failed(uint64_t seq, const MoonrakerError& err);
    void query_status_claims(uint64_t seq, const json& claim_query);
    void on_status_claims(uint64_t seq, const json& status);
    void on_server_info(uint64_t seq, const json& info_response);
    void apply_server_info(uint64_t seq, const json& result);
    void apply_server_components(uint64_t seq, const json& component_list,
                                 const std::string& moonraker_version);
    void query_spoolman_status(uint64_t seq);
    void query_timelapse_settings(uint64_t seq);
    void query_system_info(uint64_t seq);
    void query_printer_info(uint64_t seq);
    void on_printer_info(uint64_t seq, const json& printer_response);
    void publish_printer_info(const json& result);
    void query_configfile(uint64_t seq);
    /// Ask which commands exist: one a Klipper extra registers has no status object.
    void query_gcode_help(uint64_t seq);
    void on_configfile(uint64_t seq, const json& config_response);
    void apply_configfile_config(const json& cfg);

    /// Everything configfile.settings decides about hardware_, written under one
    /// hardware_mutex_ hold so a snapshot never sees half of it. The caller must not hold
    /// hardware_mutex_.
    void apply_configfile_settings(const json& settings);

    void query_mcu_info(uint64_t seq);
    void on_mcu_reply(uint64_t seq, const std::string& mcu_obj,
                      const std::shared_ptr<McuQueryState>& state, const json& mcu_response);
    void on_mcu_query_failed(uint64_t seq, const std::string& mcu_obj,
                             const std::shared_ptr<McuQueryState>& state,
                             const MoonrakerError& err);
    void settle_mcu_query(uint64_t seq, McuQueryState& state);
    void publish_mcu_results(McuQueryState& state);

    /**
     * @brief Complete discovery by subscribing to printer objects
     *
     * Builds subscription JSON from discovered objects, subscribes,
     * dispatches initial state to all registered callbacks.
     */
    void complete_discovery_subscription(uint64_t seq);

    /// Send the discovery subscribe for @p app merged with @p extras. A failure that carried
    /// extras re-sends @p app alone; only a failure of the app objects themselves is reported.
    void send_discovery_subscribe(uint64_t seq, const PrinterDiscovery& hw, const json& app,
                                  const json& extras);

    /// The discovery subscribe's response: initial state, discovery completion.
    void finish_discovery_subscription(const PrinterDiscovery& hw, size_t num_subscribed,
                                       const json& sub_response);

    /// The provider's current extras, or an empty object when there is no provider or its
    /// result is the one Moonraker last refused.
    json current_extras();

    /// Remember that Moonraker refused @p extras so they are not sent again unchanged.
    void reject_extras(const json& extras);

    void reset_subscription_state();

    /// Run a refresh that was asked for while none could be sent.
    void drain_pending_refresh();

  public:
    /**
     * @brief Pure helper: build the `printer.objects.subscribe` objects map
     *
     * Translates the discovered hardware into the JSON-RPC `objects` argument,
     * narrowing each object to just the fields HelixScreen parsers actually
     * read. Exposed publicly so unit tests can lock the field lists against
     * regression — production code calls it from
     * complete_discovery_subscription() with the discovery snapshot.
     *
     * Every object PrinterDiscovery classified is subscribed with
     * hw::status_fields(kind). Pure aside from the active print-start profile
     * lookup; no member access.
     */
    static nlohmann::json build_subscription_objects(const PrinterDiscovery& hw);

  private:
    MoonrakerClient& client_;

    // start() runs on the main thread (the wizard) and on the WebSocket thread
    // (connect, notify_klippy_*, a stall restart), and the chain consumes the callbacks
    // on the WebSocket thread, so the callbacks and the restart count are held under
    // pass_mutex_. Callbacks are invoked outside it: one may start discovery again.
    std::mutex pass_mutex_;
    helix::SharedCallback<void()> on_complete_discovery_;
    helix::SharedCallback<void(const std::string&)> on_error_discovery_;
    int consecutive_restarts_{0};
    static constexpr int kMaxStallRestarts = 3;
    /// When the failed pass runs again, while retry_pending_. Under pass_mutex_.
    std::chrono::steady_clock::time_point retry_at_{};
    bool retry_pending_{false};
    /// Passes failed in a row. Written under pass_mutex_; a pass reads it to send its
    /// requests silently when it is a retry, since the first failure was already shown.
    std::atomic<int> failed_passes_{0};
    std::atomic<uint64_t> discovery_generation_{0};
    std::atomic<uint64_t> discovery_sequence_{
        0}; // Moves on with every pass; older replies are stale

    /// Install a pass's callbacks and take its sequence number, replacing any scheduled
    /// retry. Caller holds pass_mutex_.
    uint64_t begin_pass_locked(helix::SharedCallback<void()> on_complete,
                               helix::SharedCallback<void(const std::string&)> on_error);
    /// Send the first request of pass @p seq. Caller does not hold pass_mutex_.
    void run_pass(uint64_t seq);

    /// The current pass's progress: the request it is waiting on, and when that was
    /// sent as a steady_clock tick count (0 = no pass in flight). Written by the steps,
    /// read by restart_if_stalled().
    std::atomic<std::chrono::steady_clock::rep> step_sent_at_{0};
    std::atomic<const char*> step_{""};

    /// The pass has sent @p request and waits on its reply.
    void mark_step(const char* request);
    /// Bumped by each webcam detection and by clear_cache(): an HTTP worker's probe
    /// result publishes only while it still matches the value it started under.
    /// Shared so the worker can outlive this object.
    std::shared_ptr<std::atomic<uint64_t>> webcam_generation_ =
        std::make_shared<std::atomic<uint64_t>>(0);

    /// The last published detection. Shared like webcam_generation_.
    struct LastWebcams {
        std::mutex mutex;
        helix::webcam::WebcamDetection detection;
    };
    std::shared_ptr<LastWebcams> last_webcams_ = std::make_shared<LastWebcams>();

    // Hardware vectors
    std::vector<std::string> heaters_;
    std::vector<std::string> sensors_;
    std::vector<std::string> fans_;
    std::vector<std::string> leds_;
    std::vector<std::string> filament_sensors_;

    // Allocated once by the constructor and never null or reseated: a reconnect
    // resets the object in place. The pointer keeps printer_discovery.h out of
    // this header's includers.
    const std::unique_ptr<PrinterDiscovery> hardware_;
    mutable std::mutex hardware_mutex_; // Protects hardware_ from concurrent read/write (#777)
    std::vector<std::string> non_tool_extruders_; // Guarded by hardware_mutex_
    // Identity strings as each reply reports them, kept apart from the resolved
    // hostname so a late reply cannot undo the precedence rule.
    std::string reported_hostname_;     // printer.info "hostname"
    std::string reported_machine_name_; // machine.system_info "machine_name"
    std::atomic<bool> identified_{false};
    std::atomic<bool> discovery_completed_{false};
    /// server.info listed the update_manager component this sequence.
    std::atomic<bool> update_manager_listed_{false};

    // Plugin objects merged into the union subscription. The provider is called while
    // extras_mutex_ is held, so clearing it waits out a call in progress.
    std::mutex extras_mutex_;
    std::function<json()> extras_provider_;
    std::string rejected_extras_; // dump of the extras Moonraker last refused

    // Per-connection subscription state, under subscription_mutex_.
    std::mutex subscription_mutex_;
    bool subscribed_{false};         // the discovery subscribe of this connection succeeded
    json last_app_objects_;          // build_subscription_objects() result of this connection
    json last_sent_objects_;         // objects map of the last subscribe Moonraker accepted
    uint64_t subscription_epoch_{0}; // moves on with every disconnect and discovery subscribe
    bool refresh_in_flight_{false};
    bool refresh_pending_{false};

    // Callbacks
    std::function<void(const PrinterDiscovery&)> on_hardware_discovered_;
    DiscoveryCompleteCallback on_discovery_complete_;
    helix::SharedCallback<void(const json&)> bed_mesh_callback_;
    std::mutex callbacks_mutex_;
};

/// Seconds allowed for the TCP connect phase of a snapshot reachability probe.
/// This is the budget that decides "is anything listening at this address" —
/// the stale-DHCP / wrong-subnet case the probe exists to catch.
inline constexpr int kSnapshotProbeConnectTimeoutSec = 2;

/// Seconds allowed for the whole snapshot reachability probe.
/// Deliberately longer than the connect budget: a go2rtc-style endpoint that
/// transcodes H.264 must wait for the next keyframe before it can emit a JPEG,
/// measured at up to ~2.9s on a Pi 5. Raising this does not slow the dead-address
/// case down — that one loses on the connect budget above.
inline constexpr int kSnapshotProbeTotalTimeoutSec = 6;

/// Redirects a reachability probe follows before it gives up on the URL.
inline constexpr int kProbeMaxRedirects = 3;

/**
 * @brief Probe an absolute snapshot URL to decide whether the webcam is live.
 *
 * Guards against a stale ABSOLUTE webcam URL — e.g. an install-time-detected LAN
 * IP that has since changed via DHCP, or an IOT-subnet address unreachable from
 * here. A registered-but-dead entry otherwise wins over (and suppresses) the
 * local camera probe, leaving the camera silently broken.
 *
 * Two separate budgets, because "nothing is listening" and "listening but slow"
 * are different answers. A single total timeout conflates them: libhv clamps the
 * connect phase to MIN(connect_timeout, timeout), so one short budget covers both
 * phases and a live endpoint that needs three seconds to produce a frame is
 * rejected exactly like a dead host (prestonbrown/helixscreen#1205).
 *
 * @param snapshot_url Absolute http(s) snapshot URL to probe.
 * @return true if the endpoint answered 200 within the budget.
 */
[[nodiscard]] bool probe_snapshot_reachable(const std::string& snapshot_url);

/// True when @p url answers 200 within the snapshot probe's two budgets, after
/// any redirects, and with an `image/*` Content-Type when @p require_image. Reads
/// the status line and headers and closes, so it also serves a never-ending stream.
[[nodiscard]] bool probe_status_is_ok(const std::string& url, bool require_image = false);

/// probe_status_is_ok() wanting an image: is a snapshot this app never registered
/// really a picture, and not a web page that answers every path.
[[nodiscard]] bool probe_image_reachable(const std::string& url);

/// probe_status_is_ok() of an MJPEG stream URL: is the camera's stream live.
[[nodiscard]] bool probe_stream_reachable(const std::string& stream_url);

} // namespace helix
