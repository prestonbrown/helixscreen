// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
/**
 * @file moonraker_manager.cpp
 * @brief Orchestrates MoonrakerClient lifecycle and WebSocket notification dispatch
 *
 * @pattern Manager with shared_ptr<atomic<bool>> alive flag for callback safety
 * @threading Queues notifications from WebSocket thread to main thread
 * @gotchas Destroy m_client FIRST in shutdown — it waits for in-flight callbacks
 *
 * @see moonraker_client.cpp, printer_state.cpp
 */

#include "moonraker_manager.h"

#include "ui_change_host_modal.h"
#include "ui_emergency_stop.h"
#include "ui_error_reporting.h"
#include "ui_modal.h"
#include "ui_toast_manager.h"

#include "abort_manager.h"
#include "ams_state.h"
#include "app_constants.h"
#include "app_globals.h"
#include "config.h"
#include "env_knobs.h"
#include "filament_sensor_manager.h"
#include "home_layout_sync.h"
#include "host_identity.h"
#include "http_executor.h"
#include "i_moonraker_client.h"
#include "json_utils.h"
#include "lan_sweep.h"
#include "mock_persona.h"
#include "moonraker_api.h"
#include "moonraker_client.h"
#include "moonraker_down_monitor.h"
#include "moonraker_event_routing.h"
#include "moonraker_service.h"
#include "power_device_state.h"
#include "printer_discovery_list.h"
#include "printer_retarget.h"
#include "sensor_state.h"
#include "unit_conversions.h"
#ifdef HELIX_ENABLE_MOCKS
#include "ams_backend_mock.h"
#include "moonraker_api_mock.h"
#include "moonraker_client_mock.h"
#endif
#include "print_collector_arming.h"
#include "print_completion.h"
#include "print_start_collector.h"
#include "print_start_profile.h"
#include "print_stop_reason.h"
#include "printer_detector.h"
#include "printer_state.h"
#include "runtime_config.h"
#include "simulated_clock.h"
#include "sound_manager.h"
#include "spoolman_manager.h"
#include "status_dispatch.h"
#include "system/moonraker_local_probe.h"
#include "wizard_config_paths.h"

#include <spdlog/spdlog.h>

#include <cassert>
#include <chrono>
#include <cstdlib>
#include <thread>
#include <vector>

using namespace helix;

bool helix::apply_mock_printer_identity(Config& config, const char* mock_printer_env) {
    if (!mock_printer_env || !mock_printer_env[0]) {
        return false;
    }
    const std::string type_path = config.df() + helix::wizard::PRINTER_TYPE;
    const std::string prev = config.get<std::string>(type_path, "");
    const std::string next(helix::mock::resolve_persona(mock_printer_env).saved_type);
    if (prev == next) {
        return false;
    }
    config.set<std::string>(type_path, next);
    if (next.empty()) {
        spdlog::info("[MoonrakerManager] HELIX_MOCK_PRINTER={} cleared saved printer type '{}' "
                     "so mock identity re-detects this launch",
                     mock_printer_env, prev);
    } else {
        spdlog::info("[MoonrakerManager] HELIX_MOCK_PRINTER={} saved printer type '{}' "
                     "(persona identity doesn't clear the detection bar)",
                     mock_printer_env, next);
    }
    return true;
}

MoonrakerManager::MoonrakerManager() {}

MoonrakerManager::~MoonrakerManager() {
    shutdown();
}

bool MoonrakerManager::init(const RuntimeConfig& runtime_config, Config* config) {
    if (m_initialized) {
        spdlog::warn("[MoonrakerManager] Already initialized");
        return false;
    }

    spdlog::debug("[MoonrakerManager] Initializing...");

    // Create client (mock or real)
    create_client(runtime_config);

    // HELIX_MOCK_PRINTER is authoritative over any persisted printer type:
    // PrinterDetector::auto_detect_and_save() short-circuits when a type is
    // already saved, so settle it here, before detection runs. The firmware
    // never sets the variable, and leaving the call out drops the persona table.
#if !defined(ESP_PLATFORM)
    if (config && helix::apply_mock_printer_identity(*config, std::getenv("HELIX_MOCK_PRINTER"))) {
        config->save();
    }
#endif

    // Configure timeouts from config file
    if (config) {
        configure_timeouts(config);
    }

    // The connection-failed prompt browses for the printer at a new address. A mock printer
    // has no network presence to find, and the firmware's MdnsDiscovery is a stub.
#if !defined(ESP_PLATFORM)
    if (!runtime_config.should_mock_mdns()) {
        helix::ui::set_printer_rediscovery_source(
            [] { return std::make_unique<helix::MdnsDiscovery>(); });
    }
#endif
    // The setup wizard and the host modal list printers from mDNS and the LAN sweep. A
    // mock printer has nothing on the network to find.
    if (!runtime_config.should_mock_mdns()) {
        helix::set_printer_discovery_source(helix::make_moonraker_discovery);
    }

    // Register callbacks for notifications and state changes
    register_callbacks();

    // Create API (mock or real)
    create_api(runtime_config);

    create_down_monitor(runtime_config);

    m_initialized = true;
    spdlog::debug("[MoonrakerManager] Initialized (not connected yet)");

    return true;
}

void MoonrakerManager::shutdown() {
    // Signal to async callbacks that we're being destroyed [L012]
    // Must happen FIRST before any cleanup
    m_alive->store(false);
    // Same signal for the generation-guarded event handler: any bg_cb already
    // queued for the main thread sees the bumped generation and skips instead of
    // running present_event() against a half-torn-down manager.
    lifetime_.invalidate();

    if (!m_initialized) {
        return;
    }

    spdlog::debug("[MoonrakerManager] Shutting down...");

    // Its probe reads the client's state; it goes before the client does.
    m_down_monitor.reset();

    // Stop print start collector first (before client is destroyed)
    release_print_start_collector();
    m_print_stop_reason.reset();

    // Release observer guards without calling lv_observer_remove().
    // During shutdown, subjects may already be deinitialized (which frees observers).
    // Using release() avoids double-free of already-removed observers.
    m_print_start_observer.release();
    m_print_start_phase_observer.release();
    m_print_klippy_state_observer.release();
    m_preparing_epoch_observer.release();
    m_print_start_profile_observer.release();
    m_print_bed_target_fallback_observer.release();
    m_print_ext_target_fallback_observer.release();
    m_print_homed_axes_fallback_observer.release();
    for (auto& guard : m_print_position_observers) {
        guard.release();
    }
    m_print_extruder_velocity_observer.release();
    m_print_ams_action_observer.release();
    m_print_layer_observer.release();
    m_print_duration_observer.release();

    // Destroy client FIRST: its destructor waits for in-flight libhv callbacks
    // to finish. connect() lambdas hold a raw pointer to m_api,
    // so it must outlive the client to avoid use-after-free (#628).
    // The global names the client this manager installed; clearing it also drops the
    // mock alias. A replacement installed by someone else stays.
    if (get_moonraker_client() == m_client.get()) {
        set_moonraker_client(nullptr);
    }
    m_client.reset();

    // Before the API it calls goes away; replies still queued are discarded.
    helix::HomeLayoutSync::instance().shutdown();

    // Safe now — no callbacks can fire after client destruction.
    // Note: m_api holds a MoonrakerClient& that is now dangling, but
    // ~MoonrakerAPI() only joins HTTP threads and deinits subjects.
    // As with the client, the global stops naming the API this manager installed.
    if (get_moonraker_api() == m_api.get()) {
        set_moonraker_api(nullptr);
    }
    m_api.reset();

    // Clear notification queue
    {
        std::lock_guard<std::mutex> lock(m_notification_mutex);
        while (!m_notification_queue.empty()) {
            m_notification_queue.pop();
        }
    }

    m_initialized = false;
    spdlog::info("[MoonrakerManager] Shutdown complete");
}

int MoonrakerManager::connect(const std::string& websocket_url, const std::string& http_base_url) {
    if (!m_initialized || !m_client) {
        spdlog::error("[MoonrakerManager] Cannot connect - not initialized");
        return -1;
    }

    spdlog::info("[MoonrakerManager] Connecting to {} ...", websocket_url);

    // Set HTTP base URL for API
    if (m_api) {
        std::string effective_http_base = http_base_url;
#ifdef HELIX_ENABLE_MOCKS
        // Under --test the configured host is a real printer address the mock
        // never talks to, so file downloads would hang or fail. Point them at
        // the loopback mock instead.
        if (m_mock_http && m_mock_http->running()) {
            effective_http_base = m_mock_http->base_url();
            spdlog::info("[MoonrakerManager] Mock mode — HTTP file base URL redirected to {}",
                         effective_http_base);
        }
#endif
        m_api->set_http_base_url(effective_http_base);
    }

    auto [on_connected, on_disconnected] = connection_callbacks();
    return m_client->connect(websocket_url.c_str(), std::move(on_connected),
                             std::move(on_disconnected));
}

void MoonrakerManager::reclaim_connection() {
    if (!m_initialized || !m_client) {
        return;
    }
    auto [on_connected, on_disconnected] = connection_callbacks();
    m_client->set_connection_callbacks(std::move(on_connected), std::move(on_disconnected));
    m_client->set_connection_timeout(m_connection_timeout_ms);
    m_client->set_auto_reconnect(true);
    // Auto-reconnect arms on the next close; a test connection that already
    // closed would otherwise never be dialed again.
    const ConnectionState state = m_client->get_connection_state();
    if (state == ConnectionState::DISCONNECTED || state == ConnectionState::FAILED) {
        spdlog::info("[MoonrakerManager] Reclaimed connection is down; reconnecting");
        m_client->force_reconnect();
    }
}

std::pair<helix::SharedCallback<void()>, helix::SharedCallback<void()>>
MoonrakerManager::connection_callbacks() {
    // on_connected triggers printer discovery, which subscribes to status updates.
    // Without discover_printer() there is no printer.objects.subscribe, so no
    // notify_status_update arrives (print_stats, temperatures, ...).
    IMoonrakerClient* client = m_client.get();
    MoonrakerAPI* api = m_api.get();
    // Raw pointers remain valid because shutdown() destroys client first,
    // waiting for in-flight callbacks before destroying api.
    // The alive flag provides early-out for callbacks queued during shutdown (#435, #628).
    auto alive = m_alive;
    auto tok = lifetime_.token();
    helix::SharedCallback<void()> on_connected = [client, api, alive]() {
        if (!alive->load())
            return;
        // Connection established - start printer discovery
        // This queries printer capabilities and subscribes to status updates
        spdlog::info("[MoonrakerManager] Connected, starting printer discovery...");
        client->discover_printer([api, alive]() {
            if (!alive->load())
                return;
            spdlog::info("[MoonrakerManager] Printer discovery complete");

            // Clean up any stale .helix_temp files from previous sessions
            // (These are temp files created when modifying G-code for prints)
            helix::cleanup_stale_helix_temp_files(api);

            // Safety limits + build volume now fetched in
            // PrinterSession::setup_discovery_callbacks() on_discovery_complete,
            // so all discovery paths (startup + post-wizard) share one call.
        });
    };
    helix::SharedCallback<void()> on_disconnected = [client, alive, tok]() {
        if (!alive->load())
            return;
        // Nothing reported since the drop proves the printer idle.
        get_printer_state().print_state().mark_status_unproven();
        // Disconnected - state changes are handled via notification queue.
        // A refused connect to this machine's Moonraker over loopback may mean it
        // listens only on the LAN address; the main thread checks and falls back.
        if (client->last_connect_failure() == helix::ConnectFailureKind::Refused) {
            tok.defer("MoonrakerManager::loopback_refused",
                      [] { helix::leave_loopback_if_refused(helix::LoopbackRefusal::Connect); });
        }
    };
    return {std::move(on_connected), std::move(on_disconnected)};
}

void MoonrakerManager::process_notifications() {
    std::lock_guard<std::mutex> lock(m_notification_mutex);

    while (!m_notification_queue.empty()) {
        const uint64_t klippy_epoch = m_notification_queue.front().klippy_epoch;
        json notification = std::move(m_notification_queue.front().body);
        m_notification_queue.pop();

        // Check for connection state change (queued from state_change_callback)
        if (notification.contains("_connection_state")) {
            const json* new_state_json = helix::json_util::find_member(notification, "new_state");
            if (!new_state_json || !(new_state_json->is_number() || new_state_json->is_boolean())) {
                spdlog::warn("[MoonrakerManager] Connection-state notification without a numeric "
                             "new_state");
                continue;
            }
            int new_state = new_state_json->get<int>();
            static const char* messages[] = {
                "Disconnected",     // DISCONNECTED
                "Connecting...",    // CONNECTING
                "Connected",        // CONNECTED
                "Reconnecting...",  // RECONNECTING
                "Connection Failed" // FAILED
            };
            spdlog::trace("[MoonrakerManager] Processing connection state change: {}",
                          messages[new_state]);
            get_printer_state().set_printer_connection_state(new_state, messages[new_state]);
            // Frames queued before this edge were sent by the link that just ended.
            if (new_state != static_cast<int>(ConnectionState::CONNECTED)) {
                get_printer_state().mark_status_unproven();
            }

            // Subscribe to power device events as soon as WebSocket connects.
            // Power devices are Moonraker-managed and don't need Klipper.
            // Safe to call multiple times — insert is a no-op if handler already registered.
            if (new_state == static_cast<int>(ConnectionState::CONNECTED) && m_api) {
                helix::PowerDeviceState::instance().subscribe(*m_api);
                helix::SensorState::instance().subscribe(*m_api);

                // Remote-screen verdict from the LIVE endpoint — Config's
                // moonraker_host can lag a mid-session printer switch. Published
                // on every CONNECTED edge so gated affordances re-truth after a
                // switch. HELIX_MOCK_REMOTE_PRINTER forces it for --test runs
                // (the mock's loopback endpoint always reads same-host).
                bool moonraker_remote = !helix::is_moonraker_on_same_host(
                    helix::extract_host_from_websocket_url(m_api->get_websocket_url()));
                if (get_runtime_config()->should_mock_remote_printer()) {
                    spdlog::info("[MoonrakerManager] HELIX_MOCK_REMOTE_PRINTER set — forcing "
                                 "remote-screen mode");
                    moonraker_remote = true;
                }
                get_printer_state().set_moonraker_is_remote(moonraker_remote);
                helix::HomeLayoutSync::instance().on_connected();
            } else if (new_state != static_cast<int>(ConnectionState::CONNECTED)) {
                // The verdict belonged to the connection that just ended.
                get_printer_state().clear_moonraker_locality();
                helix::HomeLayoutSync::instance().on_disconnected();
            }

            // The connection-failed prompt, in any of its forms, closes when the
            // connection is restored. (The disconnect modal is the unified recovery
            // dialog in EmergencyStopOverlay.)
            if (new_state == static_cast<int>(ConnectionState::CONNECTED)) {
                helix::ui::close_connection_failed_prompt();
            }
        } else {
            if (auto frame = helix::parse_status_notification(notification)) {
                helix::dispatch_status_frame(*frame, klippy_epoch);
            }
        }
    }
}

void MoonrakerManager::process_timeouts() {
    if (m_client) {
        m_client->process_timeouts();
        if (m_down_monitor) {
            m_down_monitor->step(m_client->get_connection_state(), lv_tick_get());
        }
    }
}

void MoonrakerManager::create_down_monitor(const RuntimeConfig& runtime_config) {
#if defined(ESP_PLATFORM)
    // The firmware is a display of a printer elsewhere, with no process table to read.
    (void)runtime_config;
#else
    using helix::moonraker_liveness::Evidence;
    helix::MoonrakerDownMonitor::ProbeFactory make_probe;
#ifdef HELIX_ENABLE_MOCKS
    const std::string mock_down = runtime_config.mock_moonraker_down();
#else
    const std::string mock_down;
#endif
    if (!mock_down.empty()) {
#ifdef HELIX_ENABLE_MOCKS
        make_probe = [] {
            return [] {
                Evidence e;
                e.same_host = true;
                e.last_failure = helix::ConnectFailureKind::Refused;
                e.moonraker_processes = 0;
                e.host_uptime_ms = 3600 * 1000;
                e.since_restart_request_ms = helix::moonraker_liveness::ms_since_restart_request();
                return e;
            };
        };
        // Nothing is ever run: the check answers from the mode, and a restart takes a
        // moment and succeeds. The mock stays down afterwards.
        helix::moonraker_service::set_runner(
            [unsupported = mock_down == "unsupported"](const std::vector<std::string>& argv, int) {
                helix::CommandResult r;
                r.started = true;
                if (argv.size() > 1 && argv[1] == "restart") {
                    std::this_thread::sleep_for(std::chrono::seconds(1));
                }
                r.exit_code = unsupported ? helix::moonraker_service::kExitUnsupported : 0;
                r.output = "HELIX_MOCK_MOONRAKER_DOWN: nothing run";
                return r;
            });
#endif
    } else if (runtime_config.should_mock_moonraker()) {
        return; // the mock printer's Moonraker never dies
    } else {
        helix::IMoonrakerClient* client = m_client.get();
        make_probe = [client]() -> helix::MoonrakerDownMonitor::Probe {
            Config* cfg = Config::get_instance();
            const std::string host =
                cfg ? cfg->get<std::string>(cfg->df() + "moonraker_host", "") : std::string();
            const int port =
                cfg ? cfg->get<int>(cfg->df() + "moonraker_port", helix::kDefaultMoonrakerPort)
                    : helix::kDefaultMoonrakerPort;
            const auto failure =
                client ? client->last_connect_failure() : helix::ConnectFailureKind::Unknown;
            return [host, port, failure] {
                return helix::diag::moonraker_liveness_evidence(host, port, failure);
            };
        };
    }
    m_down_monitor = std::make_unique<helix::MoonrakerDownMonitor>(
        std::move(make_probe),
        [](std::function<void()> job) { helix::http::HttpExecutor::slow().submit(std::move(job)); },
        [](bool show) {
            // The wizard owns the screen and collects the address itself
            // (decide_moonraker_event suppresses the client's prompt there too).
            if (show && !is_wizard_active()) {
                helix::ui::present_moonraker_down_prompt();
            } else if (!show) {
                helix::ui::close_connection_failed_prompt();
            }
        });
#endif
}

size_t MoonrakerManager::pending_notification_count() const {
    std::lock_guard<std::mutex> lock(m_notification_mutex);
    return m_notification_queue.size();
}

void MoonrakerManager::create_client(const RuntimeConfig& runtime_config) {
    spdlog::debug("[MoonrakerManager] Creating Moonraker client...");

#ifdef HELIX_ENABLE_MOCKS
    MoonrakerClientMock* mock_client = nullptr;
#endif

#if defined(ESP_PLATFORM)
    // Embedded firmware: platform-provided client over esp_websocket_client.
    // HELIX_ENABLE_MOCKS is never defined for ESP32 targets, so there is no
    // separate mock arm to consider here.
    spdlog::debug("[MoonrakerManager] Creating platform (ESP32) client");
    m_client = helix::create_platform_moonraker_client();
#else
#ifdef HELIX_ENABLE_MOCKS
    if (runtime_config.should_mock_moonraker()) {
        // Through the shared accessor so the logged figure is the one the mock
        // will actually run at, clamp included.
        double speedup = helix::sim::SimSpeed::global().factor();
        const char* type_env = std::getenv("HELIX_MOCK_PRINTER");
        bool recognised = true;
        const auto& persona = helix::mock::resolve_persona(type_env, &recognised);
        if (!recognised) {
            spdlog::warn("[MoonrakerManager] HELIX_MOCK_PRINTER='{}' not recognised — falling "
                         "back to {}. Valid: {}.",
                         type_env, persona.display_name, helix::mock::persona_ids());
        }
        spdlog::info("[MoonrakerManager] Creating MOCK client ({}, {}x speed)",
                     persona.display_name, speedup);
        auto mock = std::make_unique<MoonrakerClientMock>(persona.type, speedup);
        // Whole-Hz shaper sweep lines, so the live sweep preview has a sweep to follow.
        mock->set_shaper_sweep_realtime(true);

        // HELIX_MOCK_AUTO_PRINT=1 — boot straight into an active mock print so
        // print-gated features (e.g. adaptive bed mesh) are exercisable under
        // --test without driving the UI through a print-start flow. Sets the
        // existing mock_auto_start_print flag the mock consumes on connect().
        // Additive + env-gated: default --test behavior is unchanged.
        if (helix::env_flag("HELIX_MOCK_AUTO_PRINT")) {
            get_runtime_config()->mock_auto_start_print = true;
            if (!get_runtime_config()->gcode_test_file) {
                get_runtime_config()->gcode_test_file = RuntimeConfig::get_default_test_file_path();
            }
            spdlog::info("[MoonrakerManager] HELIX_MOCK_AUTO_PRINT set — mock will "
                         "auto-start a print on connect");
        }

        // HELIX_MOCK_REPLAY=<script.json> — replay a captured print-start
        // sequence (klippy + app log extraction) through the mock's real
        // dispatch paths so the full observer chain runs against captured
        // data. Combine with --sim-speed to fast-forward; position/gcode
        // events fire at capture timing divided by the speedup.
        const char* replay_env = std::getenv("HELIX_MOCK_REPLAY");
        if (replay_env && replay_env[0]) {
            if (mock->arm_event_replay(replay_env)) {
                spdlog::info("[MoonrakerManager] HELIX_MOCK_REPLAY armed — capture replay "
                             "starts on connect");
            }
        }

        // Disable MMU if AMS is explicitly disabled via CLI or env var
        bool ams_disabled =
            runtime_config.disable_mock_ams ||
            helix::mock::effective_mock_ams(std::getenv("HELIX_MOCK_AMS"), type_env) == "none";
        if (ams_disabled) {
            mock->set_mmu_enabled(false);
        }
        // Remember the concrete types while we still have them. This is the one
        // place that knows what m_client actually is, so recording it here beats
        // recovering it later with a dynamic_cast (the firmware builds
        // -fno-rtti, and the desktop code must not diverge).
        mock_client = mock.get();
        m_concrete_client = mock.get();
        m_client = std::move(mock);

        // Thumbnails do not travel over the WebSocket the mock client answers —
        // download_thumbnail() issues a real HTTP GET on an HttpExecutor worker.
        // Without something listening, --test never exercises the cold-fetch
        // pipeline at all (download → decode → prescale → evict). Stand up a
        // loopback server so it does. Best-effort: a failure here just leaves
        // the configured host in place, exactly as before.
        m_mock_http = std::make_unique<helix::MockHttpFileServer>();
        if (!m_mock_http->start()) {
            m_mock_http.reset();
        }
    } else {
#endif
        spdlog::debug("[MoonrakerManager] Creating REAL client");
        auto real_client = std::make_unique<MoonrakerClient>();
#ifdef HELIX_ENABLE_MOCKS
        m_concrete_client = real_client.get();
#endif
        m_client = std::move(real_client);
#ifdef HELIX_ENABLE_MOCKS
    }
#endif
#endif // defined(ESP_PLATFORM)

    // Register with app_globals
    set_moonraker_client(m_client.get());
#ifdef HELIX_ENABLE_MOCKS
    // Publish the mock under its concrete type as well, so consumers that need
    // the mock-only API (AmsBackend's simulated-tool subscription) can reach it
    // without downcasting the interface. Null on a real-client run.
    set_moonraker_client_mock(mock_client);
#endif

    // Initialize SoundManager with client for M300 audio feedback
    SoundManager::instance().set_moonraker_client(m_client.get());

#ifdef HELIX_ENABLE_MOCKS
    // Mock-to-mock wiring: if an AmsBackendMock was already created during the
    // earlier AmsState init phase (which happens before this method runs),
    // hook it up to the freshly created moonraker mock so it follows the
    // simulator's active-gcode-tool. Production AMS backends ignore this —
    // they read printer.mmu.tool / toolchanger.tool_number directly from
    // Klipper. See post-1.0 issue #958 for the architecturally-correct fix.
    if (mock_client) {
        auto* backend = AmsState::instance().get_backend();
        // as_mock() is AmsBackend's RTTI-free stand-in for a dynamic_cast: it
        // returns null on every production backend and `this` on the mock.
        if (auto* ams_mock = backend ? backend->as_mock() : nullptr) {
            mock_client->add_active_gcode_tool_observer([ams_mock](int tool, uint32_t color) {
                ams_mock->on_simulated_gcode_tool_changed(tool, color);
            });
            spdlog::info("[MoonrakerManager] Mock AMS backend subscribed to simulator's "
                         "active-gcode-tool notifications");
        }
    }
#endif
}

void MoonrakerManager::configure_timeouts(Config* config) {
    if (!m_client || !config) {
        return;
    }

    uint32_t connection_timeout = static_cast<uint32_t>(config->get<int>(
        config->df() + "moonraker_connection_timeout_ms", kDefaultConnectionTimeoutMs));
    m_connection_timeout_ms = connection_timeout;
    uint32_t request_timeout =
        static_cast<uint32_t>(config->get<int>(config->df() + "moonraker_request_timeout_ms",
                                               MoonrakerRequestTracker::kDefaultRequestTimeoutMs));
    uint32_t keepalive_interval = static_cast<uint32_t>(
        config->get<int>(config->df() + "moonraker_keepalive_interval_ms", 10000));
    uint32_t reconnect_min_delay = static_cast<uint32_t>(
        config->get<int>(config->df() + "moonraker_reconnect_min_delay_ms", 200));
    uint32_t reconnect_max_delay = static_cast<uint32_t>(
        config->get<int>(config->df() + "moonraker_reconnect_max_delay_ms", 2000));

    m_client->configure_timeouts(connection_timeout, request_timeout, keepalive_interval,
                                 reconnect_min_delay, reconnect_max_delay);

    spdlog::debug("[MoonrakerManager] Timeouts: connection={}ms, request={}ms, keepalive={}ms",
                  connection_timeout, request_timeout, keepalive_interval);
}

void MoonrakerManager::present_event(const MoonrakerEvent& evt) {
    // MAIN THREAD ONLY — reached through lifetime_.bg_cb() in register_callbacks().
    // Every lv_tr() below depends on that.
    const auto decision = helix::decide_moonraker_event(evt.type, evt.is_error, is_wizard_active(),
                                                        !ModalStack::instance().empty());
    const std::string text = evt.message_tag ? evt.render(lv_tr(evt.message_tag)) : evt.message;

    switch (decision.route) {
    case helix::MoonrakerEventRoute::Ignore:
        switch (decision.suppressed_because) {
        case helix::MoonrakerEventSuppression::DiscoveryDeferred:
            spdlog::info("[MoonrakerManager] Suppressing deferred discovery: {}", evt.message);
            break;
        case helix::MoonrakerEventSuppression::Wizard:
            spdlog::debug("[MoonrakerManager] Suppressing '{}' toast during wizard", evt.message);
            break;
        case helix::MoonrakerEventSuppression::KlippyReady:
            spdlog::debug(
                "[MoonrakerManager] Suppressing Klipper ready notification (recovery UI owns the "
                "signal)");
            break;
        case helix::MoonrakerEventSuppression::None:
            break;
        }
        return;

    case helix::MoonrakerEventRoute::RecoveryDisconnected:
        // Unified recovery dialog (same dialog as SHUTDOWN state).
        EmergencyStopOverlay::instance().show_recovery_for(RecoveryReason::DISCONNECTED);
        return;

    case helix::MoonrakerEventRoute::RecoveryShutdown:
        EmergencyStopOverlay::instance().show_recovery_for(RecoveryReason::SHUTDOWN);
        return;

    case helix::MoonrakerEventRoute::ConnectionFailedModal: {
        // Not NOTIFY_ERROR_MODAL: that builds an OK-only alert, and OK on an
        // unreachable-address error returns the user to the same dead end. This
        // prompt carries a "Change Address" action straight to the host setting.
        const char* title = lv_tr(decision.title_tag);
        spdlog::error("[CRITICAL] {}: {}", title, evt.message);
        helix::ui::show_connection_failed_modal(title, text);
        return;
    }

    case helix::MoonrakerEventRoute::ErrorToast: {
        const char* title = lv_tr(decision.title_tag);
        NOTIFY_ERROR_T(title, "{}", text);
        return;
    }

    case helix::MoonrakerEventRoute::WarningToast:
        NOTIFY_WARNING("{}", text);
        return;

    case helix::MoonrakerEventRoute::LoginRefusedPrompt:
    case helix::MoonrakerEventRoute::LoginRefusedToast: {
        // Refused over loopback: the saved address may be the one Moonraker trusts.
        if (helix::leave_loopback_if_refused(helix::LoopbackRefusal::Login)) {
            return;
        }
        const char* title = lv_tr(decision.title_tag);
        const char* message = lv_tr(
            helix::login_refused_message(!helix::active_printer_credential().api_key.empty()));
        spdlog::error("[MoonrakerManager] {}: {}", title, message);
        if (decision.route == helix::MoonrakerEventRoute::LoginRefusedToast) {
            NOTIFY_ERROR_T(title, "{}", message);
            return;
        }
        helix::ui::modal_confirm(title, message, ModalSeverity::Warning, lv_tr("Enter API Key"),
                                 [] { helix::ui::show_change_host_modal(); });
        return;
    }

    case helix::MoonrakerEventRoute::SuccessToast:
        // Not ui_notification_*: every severity there writes a history row,
        // and a restored connection is not history.
        spdlog::info("[MoonrakerManager] {}", evt.message);
        helix::ui::notifications::show_transient_success(text.c_str(), 3000);
        return;
    }
}

void MoonrakerManager::register_callbacks() {
    if (!m_client) {
        return;
    }

    // Capture alive flag for destruction detection [L012]
    auto alive = m_alive;

    // Register event handler for UI notifications.
    //
    // This fires on whatever thread raised the event: MoonrakerClient::emit_event()
    // invokes it synchronously from on_ws_close, the health-check timer, and
    // set_connection_state — i.e. the libhv event-loop thread. Everything the
    // handler goes on to do is LVGL-facing (toasts, modals), so the entire body
    // is marshalled to the main thread in ONE hop here rather than each sink
    // marshalling itself. bg_cb() defers the WHOLE call to the main thread behind
    // a generation guard. It also decays the MoonrakerEvent& into a value, so the
    // body never sees a reference that died with the raising thread's stack frame.
    m_client->register_event_handler(lifetime_.bg_cb(
        "MoonrakerManager::event", [this](const MoonrakerEvent& evt) { present_event(evt); }));

    // Set up state change callback to queue updates for main thread
    // CRITICAL: This runs on Moonraker thread, NOT main thread
    m_client->set_state_change_callback(
        [this, alive](ConnectionState old_state, ConnectionState new_state) {
            if (!alive->load())
                return;

            spdlog::trace("[MoonrakerManager] State change: {} -> {} (queueing)",
                          static_cast<int>(old_state), static_cast<int>(new_state));

            std::lock_guard<std::mutex> lock(m_notification_mutex);
            json state_change;
            state_change["_connection_state"] = true;
            state_change["old_state"] = static_cast<int>(old_state);
            state_change["new_state"] = static_cast<int>(new_state);
            m_notification_queue.push({std::move(state_change), 0});
        });

    // Register notification callback to queue updates for main thread
    m_client->register_notify_update([this, alive](const json& notification) {
        if (!alive->load())
            return;

        std::lock_guard<std::mutex> lock(m_notification_mutex);
        // Stamped on the WebSocket thread, the thread that resets the klippy
        // freshness on close, so a frame always carries the session it arrived in.
        m_notification_queue.push(
            {notification, get_printer_state().network_state().klippy_epoch()});
    });
}

void MoonrakerManager::create_api(const RuntimeConfig& runtime_config) {
    spdlog::debug("[MoonrakerManager] Creating Moonraker API...");

#ifdef HELIX_ENABLE_MOCKS
    if (runtime_config.should_use_test_files()) {
        spdlog::debug("[MoonrakerManager] Creating MOCK API (local file transfers)");
        // MoonrakerAPIMock (and its sub-mocks) predate the IMoonrakerClient
        // split and still take a concrete helix::MoonrakerClient&.
        // create_client() records the concrete pointer as it builds it, so no
        // downcast is needed to get back to it here.
        assert(m_concrete_client && "create_client() must run before create_api()");
        if (!runtime_config.should_mock_moonraker()) {
            spdlog::warn("[MoonrakerManager] Mock API on a REAL Moonraker connection: database "
                         "and Spoolman calls reach the real printer");
        }
        m_api = std::make_unique<MoonrakerAPIMock>(*m_concrete_client, get_printer_state());
    } else {
#endif
        m_api = std::make_unique<MoonrakerAPI>(*m_client, get_printer_state());
#ifdef HELIX_ENABLE_MOCKS
    }
#endif

    // Register with app_globals
    set_moonraker_api(m_api.get());

    // Set API for AmsState Spoolman integration
    AmsState::instance().set_moonraker_api(m_api.get());

    // Set API for FilamentSensorManager bypass runout arming
    FilamentSensorManager::instance().set_moonraker_api(m_api.get());

    // Set API for SpoolmanManager weight polling
    SpoolmanManager::instance().set_api(m_api.get());

    // Publish / fetch the home layout through Moonraker's database
    helix::HomeLayoutSync::instance().init(*m_api);

    // Note: EmergencyStopOverlay::init() and create() are called from Application
    // after both MoonrakerManager and SubjectInitializer are ready
}

void MoonrakerManager::release_print_start_collector() {
    if (m_print_start_collector) {
        m_print_start_collector->detach();
        m_print_start_collector.reset();
    }
}

void MoonrakerManager::init_print_stop_reason() {
    m_print_stop_reason.reset();
    if (m_client) {
        m_print_stop_reason =
            std::make_unique<helix::PrintStopReasonTracker>(*m_client, get_printer_state());
    }
}

void MoonrakerManager::init_print_start_collector() {
    if (!m_client) {
        spdlog::warn("[MoonrakerManager] Cannot init print_start_collector - no client");
        return;
    }

    // A retarget keeps the client: the previous printer's collector must not stay hooked
    // to it.
    release_print_start_collector();
    m_print_start_collector = PrintStartCollector::create(*m_client, get_printer_state());

    // Bed-mesh presence verdicts feed the collector: a mesh cleared during
    // nozzle cleaning marks the start of leveling work that Creality-class
    // firmware does not echo to gcode_response. The observer fires on the
    // WebSocket thread; the weak_ptr keeps it safe across printer switches
    // (init_print_start_collector re-runs and replaces the collector).
    // Mesh probe-area bounds ride the same updates — they anchor the
    // position classifier's zones, and reading them here runs on the same
    // thread, ordered after the update_bed_mesh() write they come from.
    if (m_api) {
        std::weak_ptr<PrintStartCollector> collector_ref = m_print_start_collector;
        MoonrakerAPI* api = m_api.get();
        m_api->set_bed_mesh_presence_observer([api, collector_ref](bool present) {
            if (auto collector = collector_ref.lock()) {
                collector->note_bed_mesh_presence(present);
                if (auto* mesh = api->advanced().get_active_bed_mesh()) {
                    if (mesh->mesh_max[0] > mesh->mesh_min[0] &&
                        mesh->mesh_max[1] > mesh->mesh_min[1]) {
                        collector->note_mesh_bounds(mesh->mesh_min[0], mesh->mesh_max[0],
                                                    mesh->mesh_min[1], mesh->mesh_max[1]);
                    }
                }
            }
        });
    }

    // Store shared_ptr in a static for the lambda captures
    // This avoids the capturing lambda issue with ObserverGuard
    static std::weak_ptr<PrintStartCollector> s_collector;
    s_collector = m_print_start_collector;

    // The profile follows the printer type, which discovery can settle after the
    // collector exists. An idle collector needs it to recognise a start the
    // printer announces (#2054); a running one takes it when the run ends.
    m_print_start_profile_observer = ObserverGuard(
        get_printer_state().profile_state().get_printer_type_subject(),
        [](lv_observer_t*, lv_subject_t*) {
            auto collector = s_collector.lock();
            if (!collector) {
                return;
            }
            const std::string printer_type = get_printer_state().profile_state().printer_type();
            if (printer_type.empty()) {
                return;
            }
            const std::string profile_name = PrinterDetector::get_print_start_profile(printer_type);
            if (profile_name.empty()) {
                spdlog::debug(
                    "[MoonrakerManager] No print start profile for printer '{}', using default",
                    printer_type);
                collector->set_profile(nullptr);
                return;
            }
            collector->set_profile(PrintStartProfile::load(profile_name));
            spdlog::debug("[MoonrakerManager] Loaded print start profile '{}' for printer '{}'",
                          profile_name, printer_type);
        },
        nullptr);

    // Track previous state to detect TRANSITIONS to PRINTING, not just current state.
    // This prevents false triggers when the app starts while a print is already running.
    // (Similar pattern to print_start_navigation.cpp)
    //
    // Thread safety: this static is safe because LVGL subject observers always
    // fire on the main thread, synchronously.
    //
    // Lifetime: this function re-runs on EVERY printer switch, so the arming
    // state must be re-established here. It previously lived in two separate
    // statics; the initial-transition flag could not be reassigned (a
    // function-local static initializes once per process), so after the first
    // print the mid-print-join suppression was permanently off and switching to
    // a printer already partway through a job drew a "Preparing..." overlay over
    // a running print.
    static helix::PrintCollectorArming s_arming;
    s_arming.reset();
    // RAW_PRINT_STATE_OK: the collector MEASURES the pre-print window, so every
    // state it reacts to must be the printer's own. On the lifecycle its
    // completion signal would be the very state it is waiting to observe.
    s_arming.note_transition(get_printer_state().print_state().get_print_job_state());
    spdlog::debug("[MoonrakerManager] PRINT_START collector observer registered (initial state={})",
                  static_cast<int>(s_arming.prev_state()));

    // Capture print progress + duration subjects for mid-print detection.
    // Progress alone is unreliable on initial-state attach because the state
    // observer fires synchronously before virtual_sdcard / display_status are
    // processed in the same tick. print_duration is the load-bearing signal —
    // 0 at normal print start, >0 when joining a print already in progress.
    static lv_subject_t* s_progress_subject = nullptr;
    static lv_subject_t* s_print_duration_subject = nullptr;
    static lv_subject_t* s_layer_current_subject = nullptr;
    s_progress_subject = get_printer_state().print_state().get_print_progress_subject();
    s_print_duration_subject = get_printer_state().print_state().get_print_duration_subject();
    s_layer_current_subject = get_printer_state().print_state().get_print_layer_current_subject();

    // Observer to start/stop collector based on print state
    m_print_start_observer = ObserverGuard(
        // RAW_PRINT_STATE_OK: collector arming - see note_transition() above.
        get_printer_state().print_state().get_print_state_enum_subject(),
        [](lv_observer_t*, lv_subject_t* subject) {
            auto collector = s_collector.lock();
            if (!collector)
                return;

            // PRINT_STATE_CAST_OK: `subject` IS print_state_enum - LVGL hands the
            // observer the subject it registered on, so the pairing cannot drift.
            auto new_state = static_cast<PrintJobState>(lv_subject_get_int(subject));
            int current_progress = s_progress_subject ? lv_subject_get_int(s_progress_subject) : 0;
            int current_print_duration =
                s_print_duration_subject ? lv_subject_get_int(s_print_duration_subject) : 0;

            // Diagnostic for the stuck "Starting Print..." overlay: a mid-print
            // restart of the collector (prev state left the PRINTING/PAUSED pair,
            // e.g. during AFC error recovery, then returned to PRINTING) re-enters
            // the pre-print phase at high progress. Logging the full transition
            // with progress + duration captures the exact sequence on the next
            // field occurrence so the persistence path can be confirmed.
            spdlog::info("[MoonrakerManager] print_state transition: {} -> {} (progress={}%, "
                         "print_duration={}s, initial={}, collector_active={})",
                         static_cast<int>(s_arming.prev_state()), static_cast<int>(new_state),
                         current_progress, current_print_duration, s_arming.is_initial_transition(),
                         collector->is_active());

            // RAW_PRINT_STATE_OK: collector timing, on the printer's own states.
            collector->note_job_paused(new_state == PrintJobState::PAUSED);

            // Use helper function for testable decision logic
            if (should_start_print_collector(s_arming.prev_state(), new_state, current_progress,
                                             s_arming.is_initial_transition(),
                                             current_print_duration)) {
                if (!collector->is_active()) {
                    collector->start();
                    spdlog::debug("[MoonrakerManager] PRINT_START collector started");
                }
                // A printer-announced start arms with fallbacks off: they finish
                // a pre-print the printer is running, and until now it held no job.
                collector->enable_fallbacks();
                s_arming.consume_initial_transition();
                // RAW_PRINT_STATE_OK: this whole dispatch - the collector
                // measures the pre-print window, so it arms and completes on the
                // PRINTER's own transitions. On the lifecycle its completion
                // signal would be the very state it is waiting to observe.
                // RAW_PRINT_STATE_OK: Moonraker confirming the print is running
                // is the collector's authoritative completion signal.
            } else if (new_state == PrintJobState::PRINTING && collector->is_active() &&
                       // RAW_PRINT_STATE_OK: a resume is the printer's own edge.
                       s_arming.prev_state() != PrintJobState::PAUSED) {
                // Authoritative signal: Moonraker confirms print is running.
                // This is the hard cutoff — if the collector is still active when
                // Klipper reports PRINTING, the pre-print phase is definitively over.
                // A resume is not that report: a PAUSE in the start macro or a
                // filament fault leaves the start still running, so the
                // collector's own signals end it.
                spdlog::info("[MoonrakerManager] Authoritative: print_stats.state=printing, "
                             "completing pre-print phase");
                collector->complete_from_external_signal("Moonraker state=printing");
            } else if (s_arming.is_initial_transition() &&
                       // RAW_PRINT_STATE_OK: mid-print detection at startup.
                       s_arming.prev_state() != PrintJobState::PRINTING &&
                       s_arming.prev_state() != PrintJobState::PAUSED &&
                       new_state == PrintJobState::PRINTING && current_progress > 0) {
                // Log when we skip due to mid-print detection (app startup only)
                spdlog::info("[MoonrakerManager] Skipping PRINT_START collector - mid-print ({}%)",
                             current_progress);
                s_arming.consume_initial_transition();
            } else if (should_stop_print_collector(
                           new_state, get_printer_state().print_state().has_preparing_job(),
                           get_printer_state().print_state().printer_side_pre_start())) {
                // No longer printing - stop collector if active. A live
                // preparing job means this is the transient hop INTO a print we
                // initiated, not the end of one.
                if (collector->is_active()) {
                    collector->stop();
                    spdlog::info("[MoonrakerManager] PRINT_START collector stopped");
                }
            }

            s_arming.note_transition(new_state);
        },
        nullptr);

    // Arm the collector when WE commit to a print, not only when the printer
    // reports one. A host-side pre-start block runs before the job is handed
    // over, so waiting for the printer edge leaves the whole window untracked:
    // the overlay shows a generic "Preparing Print..." and no phase ever
    // advances, because nothing is parsing gcode responses yet.
    m_preparing_epoch_observer = ObserverGuard(
        get_printer_state().print_state().get_preparing_epoch_subject(),
        [](lv_observer_t*, lv_subject_t* subject) {
            auto collector = s_collector.lock();
            if (!collector) {
                return;
            }
            if (lv_subject_get_int(subject) <= 0) {
                // Retirement. The print-state observer cannot cover this: it
                // only fires when print_state_enum CHANGES, and a job that dies
                // before the printer accepts it never moves the wire off
                // standby. Leaving the collector armed means the next G-code the
                // user runs by hand is parsed as a pre-print phase, re-raising
                // the "Preparing Print" overlay over whatever they are doing.
                // RAW_PRINT_STATE_OK: collector teardown mirrors its arming.
                const auto job_state = get_printer_state().print_state().get_print_job_state();
                if (collector->is_active() && should_stop_collector_on_retirement(job_state)) {
                    collector->stop();
                    spdlog::info("[MoonrakerManager] PRINT_START collector stopped (retired "
                                 "without a print)");
                }
                return;
            }
            if (collector->is_active()) {
                return; // already tracking
            }
            collector->start();
            collector->enable_fallbacks();
            spdlog::debug("[MoonrakerManager] PRINT_START collector started (commit)");
        },
        nullptr);

    // Observer for print start phase completion
    m_print_start_phase_observer = ObserverGuard(
        get_printer_state().print_state().get_print_start_phase_subject(),
        [](lv_observer_t*, lv_subject_t* subject) {
            auto collector = s_collector.lock();
            if (!collector)
                return;

            auto phase = static_cast<PrintStartPhase>(lv_subject_get_int(subject));
            if (phase == PrintStartPhase::COMPLETE) {
                if (collector->is_active()) {
                    collector->stop();
                    spdlog::debug(
                        "[MoonrakerManager] PRINT_START collector stopped (phase=COMPLETE)");
                }
            }
        },
        nullptr);

    // A Klipper shutdown or error ends the print even when print_stats keeps
    // reporting a job, so the collector cannot rely on the print-state observer.
    m_print_klippy_state_observer = ObserverGuard(
        get_printer_state().network_state().get_klippy_state_subject(),
        [](lv_observer_t*, lv_subject_t* subject) {
            auto collector = s_collector.lock();
            if (!collector || !collector->is_active())
                return;
            auto klippy = static_cast<KlippyState>(lv_subject_get_int(subject));
            if (should_stop_collector_on_klippy_state(klippy, collector->armed_by_printer())) {
                collector->stop();
                spdlog::info("[MoonrakerManager] PRINT_START collector stopped (klippy state={})",
                             static_cast<int>(klippy));
            }
        },
        nullptr);

    // Real-first-layer signal (primary): the pre-print → printing hand-off is
    // gated on print_stats.info.current_layer >= 1, NOT raw extrusion. On the
    // Snapmaker U1 (and any firmware that purges / auto-feeds during the
    // print_stats.state=printing window) print_duration goes positive while the
    // nozzle is still heating and the toolhead is still homing, so a
    // print_duration-based shortcut dropped the Preparing/Homing phase minutes
    // early. current_layer is firmware-agnostic and only reaches 1 at the
    // genuine first layer. See should_complete_preprint().
    m_print_layer_observer = ObserverGuard(
        get_printer_state().print_state().get_print_layer_current_subject(),
        [](lv_observer_t*, lv_subject_t* subject) {
            auto collector = s_collector.lock();
            if (!collector || !collector->is_active())
                return;
            int current_layer = lv_subject_get_int(subject);
            int print_duration =
                s_print_duration_subject ? lv_subject_get_int(s_print_duration_subject) : 0;
            // Discriminate on the STICKY printer capability, NOT the racy
            // per-print has_real_layer_data (cleared async by
            // reset_for_new_print() after the collector starts — see
            // should_complete_preprint()).
            bool printer_reports_layers =
                get_printer_state().print_state().printer_reports_layers();
            // Arm the layer-1 edge: latch once we observe current_layer < 1 for
            // THIS print, so a stale positive carried over from the previous
            // print (reset_for_new_print() runs async, after the collector goes
            // active) can't complete the new pre-print phase instantly.
            collector->note_current_layer(current_layer);
            if (should_complete_preprint(printer_reports_layers, current_layer, print_duration,
                                         collector->has_seen_layer_zero(),
                                         collector->has_seen_layer_advance())) {
                spdlog::info("[MoonrakerManager] Authoritative: first real layer detected "
                             "(current_layer={}, printer_reports_layers={}, seen_zero={}, "
                             "advanced={}), completing pre-print phase",
                             current_layer, printer_reports_layers,
                             collector->has_seen_layer_zero(), collector->has_seen_layer_advance());
                collector->complete_from_external_signal("first layer");
            }
        },
        nullptr);

    // Fallback for printers that have NEVER reported any layer field this
    // session (printer_reports_layers sticky-false): when print_duration goes
    // positive the current_layer subject only carries a progress-derived
    // estimate, so the layer observer above can't be trusted.
    // should_complete_preprint() routes those printers back to the original
    // first-extrusion behavior so they still leave Preparing. When
    // printer_reports_layers is true this observer is a no-op — the layer
    // observer owns completion and the print_duration fallback NEVER applies
    // (the U1 premature-completion regression was this fallback firing during a
    // layer-reporting printer's pre-print purge).
    m_print_duration_observer = ObserverGuard(
        get_printer_state().print_state().get_print_duration_subject(),
        [](lv_observer_t*, lv_subject_t* subject) {
            auto collector = s_collector.lock();
            if (!collector || !collector->is_active())
                return;
            int print_duration = lv_subject_get_int(subject);
            int current_layer =
                s_layer_current_subject ? lv_subject_get_int(s_layer_current_subject) : 0;
            bool printer_reports_layers =
                get_printer_state().print_state().printer_reports_layers();
            collector->note_current_layer(current_layer);
            if (should_complete_preprint(printer_reports_layers, current_layer, print_duration,
                                         collector->has_seen_layer_zero(),
                                         collector->has_seen_layer_advance(),
                                         collector->in_live_preprint_step())) {
                spdlog::info("[MoonrakerManager] Authoritative: pre-print complete via "
                             "print_duration fallback (print_duration={}s, "
                             "printer_reports_layers={}), completing pre-print phase",
                             print_duration, printer_reports_layers);
                collector->complete_from_external_signal("first extrusion (fallback)");
            }
        },
        nullptr);

    // Fallback observers: trigger check_fallback_completion() when temperature targets change.
    // Proactive heating phase detection fires immediately when heater targets change (without
    // these, proactive detection only runs from the 5-second ETA timer).
    auto fallback_cb = [](lv_observer_t*, lv_subject_t*) {
        auto collector = s_collector.lock();
        if (collector && collector->is_active()) {
            collector->check_fallback_completion();
        }
    };
    m_print_bed_target_fallback_observer =
        ObserverGuard(get_printer_state().temperature_state().get_bed_target_subject(
                          m_print_bed_target_fallback_lifetime),
                      fallback_cb, nullptr);
    m_print_bed_target_fallback_observer.set_alive_token(m_print_bed_target_fallback_lifetime);
    m_print_ext_target_fallback_observer =
        ObserverGuard(get_printer_state().temperature_state().get_active_extruder_target_subject(),
                      fallback_cb, nullptr);
    // A cold G28 changes no heater target, and the ETA timer can miss a homing
    // that finishes inside one 5s tick.
    m_print_homed_axes_fallback_observer = ObserverGuard(
        get_printer_state().motion_state().get_homed_axes_subject(), fallback_cb, nullptr);

    // Toolhead position feeds the collector's silent-window inference
    // ("Probing Z..." / "Checking Bed Mesh..." / sweep → bed mesh). The
    // subjects fire on the main thread (queued status updates), only while
    // the toolhead moves; the collector gates on its profile and drops
    // duplicates. One guard per axis — each callback reads the coherent
    // triple, and near-identical repeat calls are deduped downstream.
    auto position_cb = [](lv_observer_t*, lv_subject_t*) {
        auto collector = s_collector.lock();
        if (collector && collector->is_active()) {
            auto& state = get_printer_state();
            collector->note_position_sample(
                static_cast<float>(helix::units::from_centimm(
                    lv_subject_get_int(state.motion_state().get_position_x_subject()))),
                static_cast<float>(helix::units::from_centimm(
                    lv_subject_get_int(state.motion_state().get_position_y_subject()))),
                static_cast<float>(helix::units::from_centimm(
                    lv_subject_get_int(state.motion_state().get_position_z_subject()))));
        }
    };
    m_print_position_observers[0] = ObserverGuard(
        get_printer_state().motion_state().get_position_x_subject(), position_cb, nullptr);
    m_print_position_observers[1] = ObserverGuard(
        get_printer_state().motion_state().get_position_y_subject(), position_cb, nullptr);
    m_print_position_observers[2] = ObserverGuard(
        get_printer_state().motion_state().get_position_z_subject(), position_cb, nullptr);

    // A purge that holds the head still moves no position subject, so the
    // extruder velocity and the filament system's action sample it too.
    auto purge_cb = [](lv_observer_t*, lv_subject_t*) {
        auto collector = s_collector.lock();
        if (collector && collector->is_active()) {
            collector->check_purge_shape();
        }
    };
    m_print_extruder_velocity_observer = ObserverGuard(
        get_printer_state().motion_state().get_live_extruder_velocity_subject(), purge_cb, nullptr);
    m_print_ams_action_observer =
        ObserverGuard(AmsState::instance().get_ams_action_subject(), purge_cb, nullptr);

    spdlog::debug("[MoonrakerManager] Print start collector initialized");
}
