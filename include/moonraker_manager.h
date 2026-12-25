// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "async_lifetime_guard.h"
#include "core/observer_guard.h"
#include "helix_shared_callback.h"
#include "i_moonraker_client.h"
#include "json_fwd.h"
#include "mock_http_file_server.h"
#include "moonraker_events.h"
#include "runtime_config.h"
#include "status_coalescer.h"

#include <atomic>
#include <memory>
#include <queue>
#include <utility>

// Forward declarations
namespace helix {
class Config;
}
namespace helix {
class IMoonrakerClient;
class MoonrakerClient;
} // namespace helix
class MoonrakerAPI;
namespace helix {
class PrinterState;
}
class PrintStartCollector;
namespace helix {
class MoonrakerDownMonitor;
class MoonrakerManagerTestAccess;
class PrintStopReasonTracker;
} // namespace helix

// Need full enum definitions for inline helper functions
#include "klippy_state.h"
#include "print_job_state.h"

namespace helix {
/// Settle the saved printer type for a launch with HELIX_MOCK_PRINTER set.
/// A persona that declares a type (PersonaEntry::saved_type) writes it; any
/// other value, recognised or not, clears a stale saved type so detection
/// re-resolves. nullptr or "" leaves config alone. Does not save: returns true
/// when it changed config, and the caller saves.
bool apply_mock_printer_identity(Config& config, const char* mock_printer_env);
} // namespace helix

/**
 * @brief Manages Moonraker client and API lifecycle
 *
 * MoonrakerManager handles:
 * - Creating mock or real helix::MoonrakerClient based on RuntimeConfig
 * - Creating mock or real MoonrakerAPI based on RuntimeConfig
 * - Thread-safe notification queue for WebSocket → main thread handoff
 * - Connection state change handling
 * - Timeout processing
 * - API injection to panels
 *
 * Thread Safety:
 * Moonraker callbacks run on libhv's event loop thread. LVGL is single-threaded.
 * This class queues notifications for processing on the main thread.
 *
 * Usage:
 *   MoonrakerManager mgr;
 *   mgr.init(runtime_config, app_config);
 *   mgr.connect(url);
 *   // In main loop:
 *   mgr.process_notifications();
 *   mgr.process_timeouts();
 */
class MoonrakerManager {
  public:
    // Out-of-line on purpose: the class holds unique_ptr members of
    // forward-declared types (MoonrakerAPI, IMoonrakerClient), and a defaulted
    // constructor here would instantiate in every TU that constructs the
    // manager, requiring those types to be complete there.
    MoonrakerManager();
    ~MoonrakerManager();

    // Non-copyable, non-movable (owns resources, manages threads)
    MoonrakerManager(const MoonrakerManager&) = delete;
    MoonrakerManager& operator=(const MoonrakerManager&) = delete;
    MoonrakerManager(MoonrakerManager&&) = delete;
    MoonrakerManager& operator=(MoonrakerManager&&) = delete;

    /**
     * @brief A watch-only client for a printer other than the active one: the
     *        multi-printer dashboard's view of it (MoonrakerClient::set_watch_only).
     *
     * Under --test it is a mock printer instead, picked by @p mock_seed so a
     * dashboard of several printers shows several states: seed % 4 is 0 printing,
     * 1 paused mid-print, 2 idle, 3 unreachable (nullptr, as a printer that never
     * answers). Null on the ESP32 firmware, which has no dashboard.
     *
     * @param api_key The watched printer's Moonraker API key, empty for none.
     */
    static std::unique_ptr<helix::IMoonrakerClient> create_watch_client(std::string api_key,
                                                                        int mock_seed);

    /**
     * @brief Initialize Moonraker client and API
     * @param runtime_config Runtime configuration for mock modes
     * @param config Application config for timeouts
     * @return true if initialization succeeded
     */
    bool init(const RuntimeConfig& runtime_config, helix::Config* config);

    /**
     * @brief Shutdown and cleanup
     */
    void shutdown();

    /**
     * @brief Check if manager is initialized
     */
    bool is_initialized() const {
        return m_initialized;
    }

    /**
     * @brief Connect to Moonraker server
     * @param websocket_url WebSocket URL (e.g., "ws://192.168.1.100:7125/websocket")
     * @param http_base_url HTTP base URL (e.g., "http://192.168.1.100:7125")
     * @return 0 on success, non-zero on failure
     */
    int connect(const std::string& websocket_url, const std::string& http_base_url);

    /**
     * @brief Make the client's live connection this session's again
     *
     * A connection test (the setup wizard's) connects the client with its own
     * callbacks, a short dial timeout and no auto-reconnect. Without this, the next Klipper restart
     * runs the test's callback instead of discovery, and nothing re-subscribes
     * (#2320). Keeps the connection as it is.
     */
    void reclaim_connection();

    /**
     * @brief Process queued notifications on main thread
     *
     * Must be called from the main thread (LVGL thread).
     * Processes all queued Moonraker notifications and connection state changes.
     */
    void process_notifications();

    /// While on, telemetry-only status frames are held and applied every
    /// helix::kAsleepStatusIntervalMs; any other notification applies the held delta
    /// first. Turning it off applies whatever is held. Main thread only.
    void set_status_hold(bool on);

    /// Applies the held delta now. Main thread only, never inside an UpdateQueue batch.
    void apply_held_status();

    /// Drops the held delta unapplied: it belongs to a session or printer that is gone.
    void discard_held_status();

    /**
     * @brief Process client timeouts
     *
     * Should be called periodically (e.g., every 100ms) to check for
     * request timeouts and trigger reconnection if needed.
     */
    void process_timeouts();

    /**
     * @brief Get the Moonraker client
     */
    helix::IMoonrakerClient* client() const {
        return m_client.get();
    }

    /**
     * @brief Get the Moonraker API
     */
    MoonrakerAPI* api() const {
        return m_api.get();
    }

    /**
     * @brief Get number of pending notifications in queue
     */
    size_t pending_notification_count() const;

    /**
     * @brief Create the print start collector for the printer about to connect
     *
     * Sets up observers to monitor print startup phases. Call before connect(), so the
     * observers it installs on the API are in place before the WebSocket task can call
     * them. Replaces (detaches) any previous collector.
     */
    void init_print_start_collector();

    /// Detach and drop the print start collector, if there is one.
    void release_print_start_collector();

    /// Start tracking why a print ends (print_stop_reason.h), replacing any
    /// previous tracker. Call before connect(), after the subjects exist.
    void init_print_stop_reason();

    /**
     * @brief The pre-print detection collector, if one exists yet
     *
     * Exposed so the code that dispatches a host-side pre-start block can tell
     * the collector that the block is part of the measured window. Returns null
     * before init or after shutdown; callers must check.
     */
    [[nodiscard]] std::shared_ptr<PrintStartCollector> print_start_collector() const {
        return m_print_start_collector;
    }

    /**
     * @brief Determine if print start collector should be started
     *
     * Helper function for testing mid-print detection logic.
     * Returns true if collector should start based on state transition and progress.
     *
     * @param prev_state Previous print job state
     * @param new_state New print job state
     * @param current_progress Current print progress percentage (0-100)
     * @param is_initial_transition Whether this is the first state transition after app boot
     * @param current_print_duration Current Klipper print_duration in seconds (0 at start of a
     *                               normal print; >0 when joining a print already in progress)
     * @return true if collector should start, false otherwise
     */
    static inline bool should_start_print_collector(helix::PrintJobState prev_state,
                                                    helix::PrintJobState new_state,
                                                    int current_progress,
                                                    bool is_initial_transition,
                                                    int current_print_duration = 0) {
        // RAW_PRINT_STATE_OK: the collector arms on the PRINTER accepting the
        // job. On the lifecycle the transition would be Idle -> Preparing, which
        // is the window the collector exists to measure, not its end.
        // Only start on TRANSITION to PRINTING from a state holding no job.
        bool was_not_printing = !helix::printer_has_job(prev_state);
        bool is_now_printing = (new_state == helix::PrintJobState::PRINTING);

        if (!was_not_printing || !is_now_printing) {
            return false; // Not a transition to printing
        }

        // Mid-print detection: only applies on the FIRST transition after app boot.
        // If the app starts while a print is already running, skip the collector —
        // we joined mid-print. For all subsequent transitions (after
        // cancel/complete/error), the user explicitly started a new print.
        //
        // Two independent signals — either is sufficient:
        //   1. progress > 0 — slicer M73 / virtual_sdcard already past 0%
        //   2. print_duration > 0 — Klipper has been extruding for a while
        // print_duration is the more reliable signal: at a normal print start it
        // is exactly 0, but when joining mid-print it carries the real elapsed
        // print time from the initial subscription payload. Progress alone is
        // insufficient because the print_state_enum_ observer fires synchronously
        // before virtual_sdcard / display_status update progress in the same tick.
        //
        // BUT: the skip must only apply when prev_state is non-terminal, as in the
        // genuinely-ambiguous boot case (STANDBY — the printer was idle, so a high
        // progress/duration can only mean we joined an already-running print). A transition into
        // PRINTING from a TERMINAL state (COMPLETE / CANCELLED / ERROR) is
        // unambiguously a fresh, user-started reprint — even on the first
        // transition after boot. After an app restart with a just-finished print
        // still in print_stats, progress stays pinned at a stale 100% from the
        // terminal Complete state; an unconditional skip would suppress the
        // collector on the very next reprint (Complete(3) -> Printing(1),
        // progress=100%, initial=true), leaving a reprint-after-restart with no
        // pre-print phase tracking. Skipping only from a non-terminal prev_state
        // avoids that while still skipping the real boot-into-active-print case
        // (which presents as STANDBY -> PRINTING).
        bool prev_is_terminal = helix::job_has_ended(prev_state);
        if (is_initial_transition && !prev_is_terminal &&
            (current_progress > 0 || current_print_duration > 0)) {
            return false; // App joined mid-print (booted into a running print), skip collector
        }
        // Recovered mid-print error (e.g. AFC error recovery on a Voron): the print left
        // PRINTING for ERROR and returned without ever resetting. print_duration > 0 proves
        // the print was already underway, so the pre-print collector must not restart and
        // wipe phase state. A genuine reprint passes through STANDBY/COMPLETE/CANCELLED, not ERROR.
        if (prev_state == helix::PrintJobState::ERROR && current_print_duration > 0) {
            return false;
        }
        return true;
    }

    /**
     * @brief Decide whether a non-printing state should tear the collector down
     *
     * A print we initiated ourselves reaches PRINTING via a transient hop: the
     * printer leaves the previous job's terminal state, passes through STANDBY,
     * and only then reports PRINTING. The teardown must not fire on that hop, or
     * a collector armed at commit is stopped on the way into the very print it
     * was armed for.
     *
     * PRINTING and PAUSED never tear it down: PRINT_START runs inside the job,
     * so the collector has to survive the handoff and finish on its own phase
     * detection.
     *
     * A start the printer announced itself (PrinterPrintState::
     * printer_side_pre_start()) makes the same STANDBY hop when its file opens,
     * but has no job of ours to vouch for any other state: a cancel or error
     * still ends it.
     *
     * @param new_state              The state just reported
     * @param has_preparing_job      Whether a job is currently being prepared
     * @param printer_side_pre_start Whether a printer-announced start is live
     */
    static inline bool should_stop_print_collector(helix::PrintJobState new_state,
                                                   bool has_preparing_job,
                                                   bool printer_side_pre_start = false) {
        // Teardown mirrors the arming predicate above; the preparing axis is
        // carried by the separate has_preparing_job argument so the two
        // questions stay independent.
        if (helix::printer_has_job(new_state)) {
            return false;
        }
        // RAW_PRINT_STATE_OK: the STANDBY hop is a wire state; the lifecycle
        // already reads Preparing through it.
        if (printer_side_pre_start && new_state == helix::PrintJobState::STANDBY) {
            return false;
        }
        return !has_preparing_job;
    }

    /**
     * @brief Decide whether retiring a preparing job should stop the collector
     *
     * The collector is armed at COMMIT, so every way a preparing job can end has
     * to answer this. `Confirmed` is the one that must NOT stop it: the printer
     * took the job and PRINT_START runs inside it, so the collector has to
     * survive the handoff and finish on its own phase detection. Every other
     * exit - Failed, Cancelled, TimedOut, Superseded - means no print is coming.
     *
     * Reading the job state is what separates them without needing the reason:
     * only a Confirmed retirement leaves the printer PRINTING or PAUSED.
     *
     * This is not merely tidy-up. A collector left armed keeps parsing gcode
     * responses, so the next command the user runs by hand - a home from the
     * Motion panel - is read as a pre-print phase, which re-raises the
     * "Preparing Print" overlay and greys the controls they are using.
     */
    static inline bool should_stop_collector_on_retirement(helix::PrintJobState job_state) {
        return should_stop_print_collector(job_state, /*has_preparing_job=*/false);
    }

    /**
     * @brief Decide whether a Klippy state change should stop the collector
     *
     * A shutdown or error ends the print, but print_stats does not always say
     * so: some firmware (Snapmaker U1) reports PAUSED after a verify_heater
     * shutdown, which should_stop_print_collector() spares. Klippy's own state
     * is the signal that no PRINT_START is still running.
     *
     * A start the printer announced has no job to carry it through a restart:
     * a FIRMWARE_RESTART's STARTUP ends it too.
     */
    static inline bool should_stop_collector_on_klippy_state(helix::KlippyState state,
                                                             bool armed_by_printer = false) {
        if (armed_by_printer) {
            return state != helix::KlippyState::READY;
        }
        return state == helix::KlippyState::SHUTDOWN || state == helix::KlippyState::ERROR;
    }

    /**
     * @brief Decide whether the pre-print phase should end (hand off to printing)
     *
     * The pre-print → printing hand-off must be gated on the REAL first layer,
     * not raw extrusion. On firmwares whose PRINT_START purges / auto-feeds
     * during the print_stats.state=printing window (Snapmaker U1, and many
     * Klipper setups), print_duration goes positive while the nozzle is still
     * heating and the toolhead is still homing — so a "first extrusion"
     * (print_duration > 0) trigger would end the Preparing/Homing phase minutes
     * early. The firmware-agnostic real-first-layer signal is
     * print_stats.info.current_layer >= 1.
     *
     * Edge-relative, NOT absolute-level: on back-to-back prints the previous
     * print leaves current_layer at a stale positive value (e.g. 250) and
     * reset_for_new_print() — which zeroes it — is dispatched asynchronously,
     * AFTER the collector becomes active. A pure `current_layer >= 1` level
     * read would fire on that stale 250 and complete the NEW print's pre-print
     * phase instantly. `seen_layer_zero`
     * closes that window: completion requires that the collector has observed
     * current_layer == 0 since THIS print started, so only a genuine 0 -> >=1
     * transition within this print completes it. print_duration is naturally
     * edge-based (0 -> positive); seen_layer_zero gives the layer signal the
     * same property.
     *
     * Branch discriminator is the STICKY printer_reports_layers, NOT the
     * per-print has_real_layer_data. reset_for_new_print() clears
     * has_real_layer_data to false AFTER the collector starts, and a
     * layer-reporting printer that doesn't continuously re-emit
     * info.current_layer during pre-print (Snapmaker U1) leaves it false through
     * the whole purge. Discriminating on that racy per-print flag would take
     * the print_duration fallback DURING pre-print on the U1 and complete the
     * phase prematurely. printer_reports_layers latches true on the first
     * layer field ever seen this session (the U1 sends total_layer at print
     * start) and never resets, so a layer-reporting printer ALWAYS takes the
     * real-first-layer path and NEVER the print_duration fallback.
     *
     * Fallback: printers that have NEVER reported any layer field all session
     * (printer_reports_layers == false) have no trustworthy current_layer — the
     * subject only carries a progress-derived ESTIMATE that can read >= 1 during
     * pre-print. For those we complete on first
     * extrusion (print_duration > 0) so they still leave Preparing.
     *
     * @param printer_reports_layers STICKY: has the printer ever reported a real
     *        layer field (info.current_layer / info.total_layer /
     *        virtual_sdcard.layer) this session. Never reset between prints.
     * @param current_layer Current layer (real when printer_reports_layers true)
     * @param print_duration Klipper print_stats.print_duration in seconds
     * @param seen_layer_zero Whether the collector has observed current_layer==0
     *        since the current print started (arms the layer-1 edge). Ignored on
     *        the non-reporting fallback path.
     * @param in_live_preprint_step Whether the printer reports a pre-print step
     *        still under way (PrintStartCollector::in_live_preprint_step()). It
     *        holds only the first-extrusion fallback: a purge or priming line
     *        extrudes before the print, a real first layer does not.
     * @return true if the pre-print phase should be marked COMPLETE
     */
    static inline bool should_complete_preprint(bool printer_reports_layers, int current_layer,
                                                int print_duration, bool seen_layer_zero,
                                                bool layer_advanced = false,
                                                bool in_live_preprint_step = false) {
        if (printer_reports_layers) {
            // Authoritative: layer data proven to belong to THIS print, plus a
            // layer >= 1. Two ways to prove it, because either alone hangs:
            //
            //  - seen_layer_zero: a genuine 0 -> >=1 edge.
            //  - layer_advanced: the counter moved while we were collecting.
            //
            // Both reject the case the guard exists for — a stale positive
            // carried over from the previous print before reset_for_new_print()
            // zeroes the subject — because a stale value is static and is never
            // preceded by a zero. Requiring the zero edge *alone* hangs:
            // notify_status_update is coalesced, so a fast first layer or a
            // reconnect part-way in can make the first observed sample >= 1,
            // after which nothing ever completes the pre-print phase and the
            // overlay covers the whole print.
            //
            // The print_duration fallback is NEVER used for a layer-reporting
            // printer: on the U1 it completes pre-print during the purge.
            return (seen_layer_zero || layer_advanced) && current_layer >= 1;
        }
        // Printer never reported a layer field — fall back to the
        // first-extrusion signal so genuine non-reporters still complete.
        // current_layer is only a progress-derived estimate here, so
        // seen_layer_zero is irrelevant.
        return print_duration > 0 && !in_live_preprint_step;
    }

  private:
    friend class helix::MoonrakerManagerTestAccess;

    // Initialization helpers
    void create_client(const RuntimeConfig& runtime_config);
    void configure_timeouts(helix::Config* config);
    void register_callbacks();

    /// The callbacks connect() hands the client: discovery on every connect and
    /// Klipper ready, and the loopback fallback on a refused connect.
    std::pair<helix::SharedCallback<void()>, helix::SharedCallback<void()>> connection_callbacks();

    /// Build m_down_monitor: the real probe and restart script, or the
    /// HELIX_MOCK_MOONRAKER_DOWN simulation. None for any other mock printer.
    void create_down_monitor(const RuntimeConfig& runtime_config);
    void create_api(const RuntimeConfig& runtime_config);

    /// Present one Moonraker event. MAIN THREAD ONLY — the registered event
    /// handler marshals here through lifetime_.bg_cb(), because everything this
    /// touches (toasts, modals) is LVGL-facing while the handler itself
    /// runs on whatever thread raised the event (#1219).
    void present_event(const MoonrakerEvent& evt);

    // Owned resources
    std::unique_ptr<helix::IMoonrakerClient> m_client;
    std::unique_ptr<MoonrakerAPI> m_api;

    /// A notification and the klippy session it was received in (see
    /// PrinterState::klippy_epoch()).
    struct QueuedNotification {
        helix::NotificationPtr body;
        uint64_t klippy_epoch = 0;
    };

    // Thread-safe notification queue
    std::queue<QueuedNotification> m_notification_queue;
    mutable std::mutex m_notification_mutex;
    /// What process_notifications() took off the queue and has not applied yet. Main
    /// thread only, empty between passes.
    std::queue<QueuedNotification> m_notification_batch;

    // Main thread only, like everything process_notifications() dispatches.
    bool m_status_hold = false;
    helix::StatusCoalescer m_status_coalescer;

    // Print start collector (monitors PRINT_START macro progress)
    std::shared_ptr<PrintStartCollector> m_print_start_collector;
    /// What the collector's observers share: the collector, its arming state and
    /// the progress subjects. One per init_print_start_collector(), held by the
    /// observers themselves (moonraker_manager.cpp).
    struct PrintStartWiring;
    std::unique_ptr<helix::PrintStopReasonTracker> m_print_stop_reason;

    /// Decides whether an outage is Moonraker itself being down (process_timeouts()).
    std::unique_ptr<helix::MoonrakerDownMonitor> m_down_monitor;
    ObserverGuard m_preparing_epoch_observer;
    ObserverGuard m_print_start_profile_observer;
    ObserverGuard m_print_start_observer;
    ObserverGuard m_print_start_phase_observer;
    ObserverGuard m_print_klippy_state_observer;
    SubjectLifetime m_print_bed_target_fallback_lifetime;
    ObserverGuard m_print_bed_target_fallback_observer;
    ObserverGuard m_print_ext_target_fallback_observer;
    ObserverGuard m_print_homed_axes_fallback_observer;
    /// Toolhead position observers feeding the print-start collector's
    /// silent-window inference (one guard per axis subject; the callback
    /// reads all three coherently).
    ObserverGuard m_print_position_observers[3];
    /// Extruder velocity and filament-system action, sampled for a purge
    /// that holds the toolhead still.
    ObserverGuard m_print_extruder_velocity_observer;
    ObserverGuard m_print_ams_action_observer;
    // Pre-print completion observers. The hand-off to the printing phase is
    // gated on the REAL first layer (print_stats.info.current_layer >= 1) — see
    // should_complete_preprint(). The layer observer is the primary signal; the
    // print_duration observer is the fallback for printers that never report
    // real layer data, and its body defers to should_complete_preprint() too:
    // completing on print_duration > 0 unconditionally fires during the
    // pre-print purge/auto-feed on the Snapmaker U1.
    ObserverGuard m_print_layer_observer;
    ObserverGuard m_print_duration_observer;

#ifdef HELIX_ENABLE_MOCKS
    /// Loopback HTTP server backing thumbnail/gcode downloads under --test.
    /// Owned here because its lifetime must match the mock client's, and the
    /// HTTP base URL it publishes is consumed by connect().
    std::unique_ptr<helix::MockHttpFileServer> m_mock_http;

    /// Non-owning alias for m_client under its concrete type, recorded by
    /// create_client(). MoonrakerAPIMock still takes a concrete
    /// helix::MoonrakerClient&, and this is how create_api() gets one without a
    /// dynamic_cast (the firmware builds -fno-rtti). Only meaningful on non-ESP
    /// builds, which is the only place HELIX_ENABLE_MOCKS is ever defined, and
    /// there m_client is always a helix::MoonrakerClient or a subclass of one.
    helix::MoonrakerClient* m_concrete_client = nullptr;
#endif

    // Destruction flag for async callback safety [L012]
    /// moonraker_connection_timeout_ms as configure_timeouts() read it.
    uint32_t m_connection_timeout_ms = kDefaultConnectionTimeoutMs;
    static constexpr uint32_t kDefaultConnectionTimeoutMs = 10000;
    std::shared_ptr<std::atomic<bool>> m_alive = std::make_shared<std::atomic<bool>>(true);

    // Generation guard for callbacks that must run on the main thread. Used by
    // the Moonraker event handler, whose body is LVGL-facing but is raised on the
    // libhv event-loop thread (#1219). Invalidated in shutdown() alongside
    // m_alive.
    helix::AsyncLifetimeGuard lifetime_;

    bool m_initialized = false;
};
