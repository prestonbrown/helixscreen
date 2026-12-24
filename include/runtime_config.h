// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file runtime_config.h
 * @brief Test mode flags and mock backend selection at runtime
 *
 * @pattern Runtime conditionals instead of compile-time #ifdefs
 * @threading Set once at startup; read-only thereafter, except `sim_speedup`,
 *            which mock workers read while tests reassign the whole struct
 *
 * @see should_mock_wifi(), should_mock_moonraker() for mock selection pattern
 */

#pragma once

#include "env_knobs.h"
#include "relaxed_atomic.h"

#include <cstdio>      // For snprintf in get_default_test_file_path()
#include <cstdlib>     // For getenv in should_mock_remote_printer()
#include <string>      // For std::string in should_mock_remote_printer()
#include <sys/types.h> // For pid_t

namespace helix {
enum class AmsType; // defined in ams_types.h
}

/**
 * @brief Runtime configuration for development and testing
 *
 * Controls which components use mock implementations vs real hardware.
 * In production mode (test_mode=false), NO mocks are ever used.
 * In test mode, mocks are used by default but can be overridden with --real-* flags.
 */
struct RuntimeConfig {
    bool test_mode = false; ///< Master test mode flag (--test)

    bool skip_splash = false; ///< Skip splash screen (--skip-splash, independent of test mode)
    pid_t splash_pid = 0;     ///< External splash process PID (--splash-pid, 0 = none)

    bool use_real_wifi = false; ///< Use real WiFi backend (--real-wifi, requires --test)
    bool use_real_ethernet =
        false; ///< Use real Ethernet backend (--real-ethernet, requires --test)
    bool use_real_moonraker =
        false;                   ///< Use real Moonraker client (--real-moonraker, requires --test)
    bool use_real_files = false; ///< Use real file listing (--real-files, requires --test)
    bool use_real_ams = false;   ///< Use real AMS backend (--real-ams, requires --test)
    bool disable_mock_ams = false; ///< Don't create mock AMS (--no-ams, requires --test)
    bool use_real_sensors = false; ///< Use real sensor data (--real-sensors, requires --test)

    bool simulate_disconnect =
        false; ///< Simulate disconnected state for testing (--disconnected, requires --test)

    bool disable_sound = false; ///< Disable all sound/audio output (--no-sound or settings.json)

    /// Set for this run only when startup detects a crash loop: plugins stay
    /// unloaded and the home panel shows the default layout without touching
    /// the saved one. The next clean start runs normally.
    bool crash_loop_safe_mode = false;

    // Debug/testing options
    bool test_history_api = false; ///< Test print history API on startup (--test-history)

    // Print select panel options
    const char* select_file =
        nullptr; ///< File to auto-select in print select panel (--select-file)
    bool print_select_list_mode = false; ///< Start print-select in list view (--print-select-list)

    // Mock auto-print options (for panel testing without command-line args)
    bool mock_auto_start_print = false; ///< Auto-start a print in mock mode (set internally)
    bool mock_auto_history = false; ///< Auto-generate history data in mock mode (set internally)

    /// Test G-code directory (relative to project root or build dir)
    static constexpr const char* TEST_GCODE_DIR = "assets/test_gcodes";

    /// Default test file used when auto-starting prints or generating mock history
    static constexpr const char* kDefaultTestFile = "3DBenchy.gcode";

    /// Production config file path
    static constexpr const char* kProdConfigPath = "config/settings.json";

    /// Test mode config file path (separate from production to avoid conflicts)
    static constexpr const char* kTestConfigPath = "config/settings-test.json";

    /**
     * @brief Get full path to default test G-code file
     * @return Path like "assets/test_gcodes/3DBenchy.gcode"
     */
    static const char* get_default_test_file_path() {
        // Static buffer to hold the constructed path
        static char path_buf[256] = {};
        if (path_buf[0] == '\0') {
            snprintf(path_buf, sizeof(path_buf), "%s/%s", TEST_GCODE_DIR, kDefaultTestFile);
        }
        return path_buf;
    }

    // G-code viewer options
    const char* gcode_test_file = nullptr;   ///< G-code file to load on startup (--gcode-file)
    bool gcode_camera_azimuth_set = false;   ///< Whether azimuth was set via command line
    float gcode_camera_azimuth = 0.0f;       ///< Camera azimuth angle in degrees (--gcode-az)
    bool gcode_camera_elevation_set = false; ///< Whether elevation was set via command line
    float gcode_camera_elevation = 0.0f;     ///< Camera elevation angle in degrees (--gcode-el)
    bool gcode_camera_zoom_set = false;      ///< Whether zoom was set via command line
    float gcode_camera_zoom = 1.0f;          ///< Camera zoom level (--gcode-zoom)
    bool gcode_debug_colors = false; ///< Enable per-face debug coloring (--gcode-debug-colors)
    int gcode_render_mode =
        -1; ///< G-code render mode override (-1=use settings, 0=auto, 1=3D, 2=2D)

    // Mock simulation options
    /// Simulation speedup factor (--sim-speed, requires --test). Atomic because
    /// mock worker threads read it through `helix::sim::SimSpeed::global()`.
    helix::RelaxedAtomic<double> sim_speedup = 1.0;
    int mock_ams_gate_count = 4; ///< Number of gates for mock AMS (HELIX_AMS_GATES env var)

    // Development/debugging options
    bool show_memory_overlay = false; ///< Show memory stats overlay (--show-memory, M key toggle)
    bool mock_crash =
        false; ///< Write synthetic crash.txt on startup (--mock-crash, requires --test)

    /**
     * @brief Check if verbose subject debugging is enabled
     *
     * When enabled, subject type mismatch warnings include stack traces.
     * Can be enabled via --debug-subjects flag or HELIX_DEBUG_SUBJECTS=1 env var.
     *
     * @return true if subject debugging is enabled
     */
    static bool debug_subjects();

    /**
     * @brief Enable or disable verbose subject debugging
     * @param value true to enable stack traces on subject type mismatches
     */
    static void set_debug_subjects(bool value);

    /**
     * @brief Check if debug touch visualization is enabled
     *
     * When enabled, a ripple effect is drawn at each touch point for debugging
     * touch accuracy and hit areas. Enabled by the --debug-touches flag, by
     * HELIX_DEBUG_TOUCH or HELIX_DEBUG_TOUCHES in the environment, or by the
     * settings_debug_touches setting.
     *
     * @return true if debug touch visualization is enabled
     */
    static bool debug_touches();

    /**
     * @brief Enable or disable debug touch visualization
     * @param value true to enable touch point visualization
     */
    static void set_debug_touches(bool value);

    /**
     * @brief Check if touch-calibration press debounce is enabled
     *
     * When enabled, the calibration state machine uses capture-on-press /
     * commit-on-release with a release-immune time refractory, recording at most
     * one sample per physical contact and fixing controllers that emit a burst
     * of PRESSED events per tap (issue #943). Default ON; opt out (legacy
     * sample-on-press) only with HELIX_TOUCH_CAL_DEBOUNCE=0. Static-cached, read
     * once.
     *
     * @return true if press debounce is enabled (the default)
     */
    static bool touch_cal_debounce();

    /**
     * @brief Check if XML hot reload is enabled
     *
     * When enabled, XML files in `ui_xml/` are polled every 500ms for changes
     * and re-registered live — edit a panel XML, save, see the change without
     * restarting the app.
     *
     * Default: ON for native builds (no `HELIX_RELEASE_BUILD`), OFF for
     * cross-compiled release targets (Pi, AD5M, K1, etc.). Env var
     * `HELIX_HOT_RELOAD=0|1` overrides the default either way.
     *
     * @return true if hot reload is enabled
     */
    static bool hot_reload_enabled();

#ifdef HELIX_ENABLE_MOCKS
    /**
     * @brief Check if WiFi should use mock implementation
     * @return true if test mode is enabled and real WiFi is not requested
     */
    bool should_mock_wifi() const {
        return test_mode && !use_real_wifi;
    }

    /**
     * @brief Check if Ethernet should use mock implementation
     * @return true if test mode is enabled and real Ethernet is not requested
     */
    bool should_mock_ethernet() const {
        return test_mode && !use_real_ethernet;
    }

    /**
     * @brief Check if Moonraker should use mock implementation
     * @return true if test mode is enabled and real Moonraker is not requested
     */
    bool should_mock_moonraker() const {
        return test_mode && !use_real_moonraker;
    }

    /**
     * @brief Check if file list should use test data
     * @return true if test mode is enabled and real files are not requested
     */
    bool should_use_test_files() const {
        return test_mode && !use_real_files;
    }

    /**
     * @brief Check if AMS should use mock implementation
     * @return true if test mode is enabled, real AMS is not requested, and mock not disabled
     */
    bool should_mock_ams() const {
        return test_mode && !use_real_ams && !disable_mock_ams;
    }

    /**
     * @brief Check if remote-printer mode should be forced in mock runs
     *
     * HELIX_MOCK_REMOTE_PRINTER=1 under --test forces moonraker_is_remote=1 so
     * remote-gated affordances (print-status camera button, remote playback
     * paths) are drivable via ctl. The mock connects over loopback, which
     * otherwise always reads as same-host.
     * @return true if test mode is on and the env var is set to a non-"0" value
     */
    bool should_mock_remote_printer() const {
        if (!test_mode)
            return false;
        return helix::env_flag("HELIX_MOCK_REMOTE_PRINTER");
    }

    /**
     * @brief Whether the mock Moonraker plays dead, and how
     *
     * HELIX_MOCK_MOONRAKER_DOWN under --test: the mock never connects and reports
     * the outage escalated, the outage monitor reads "no Moonraker process, port
     * refused, booted long ago", and the restart script is simulated: nothing runs.
     * "unsupported" also answers the restart check with "no known way".
     * @return "restart", "unsupported", or "" when off (unset, "0", or not --test)
     */
    std::string mock_moonraker_down() const {
        if (!test_mode)
            return {};
        const char* v = std::getenv("HELIX_MOCK_MOONRAKER_DOWN");
        if (!v || !*v || std::string(v) == "0")
            return {};
        return std::string(v) == "unsupported" ? "unsupported" : "restart";
    }

    /**
     * @brief The printer board Settings > System pretends to run on
     *
     * HELIX_MOCK_MAKER_HOST under --test: a board key ("k1", "snapmaker-u1") whose
     * maker section shows, with settings that change nothing on this machine.
     * @return the key, or "" when off (unset, or not --test)
     */
    std::string mock_maker_host() const {
        const char* v = test_mode ? std::getenv("HELIX_MOCK_MAKER_HOST") : nullptr;
        return v ? v : "";
    }

    /**
     * @brief Whether a chamber air accessory's first-fit notice may show.
     *
     * A mock run starts from an empty config and reports the accessory fitted,
     * so every run would be its first fit and open two modals over whatever a
     * screenshot or ctl script is driving. Test mode counts the notice as shown
     * unless HELIX_MOCK_CHAMBER_AIR_NOTICE asks for it.
     */
    bool should_show_chamber_air_first_fit() const {
        return !test_mode || helix::env_flag("HELIX_MOCK_CHAMBER_AIR_NOTICE");
    }

    /**
     * @brief Check if USB should use mock implementation
     * @return true if test mode is enabled
     */
    bool should_mock_usb() const {
        return test_mode;
    }

    /**
     * @brief Check if mDNS discovery should be skipped
     * @return true if test mode is enabled (no mDNS responders in test environments)
     */
    bool should_mock_mdns() const {
        return test_mode;
    }

    /**
     * @brief Check if sensors should use mock data
     * @return true if test mode is enabled and real sensors are not requested
     */
    bool should_mock_sensors() const {
        return test_mode && !use_real_sensors;
    }
#else
    constexpr bool should_mock_wifi() const {
        return false;
    }
    constexpr bool should_mock_ethernet() const {
        return false;
    }
    constexpr bool should_mock_moonraker() const {
        return false;
    }
    constexpr bool should_use_test_files() const {
        return false;
    }
    constexpr bool should_mock_ams() const {
        return false;
    }
    constexpr bool should_mock_remote_printer() const {
        return false;
    }
    constexpr bool should_mock_usb() const {
        return false;
    }
    constexpr bool should_mock_mdns() const {
        return false;
    }
    constexpr bool should_mock_sensors() const {
        return false;
    }
    constexpr bool should_show_chamber_air_first_fit() const {
        return true;
    }
#endif

    /**
     * @brief Check if a test-mode run is talking to a real printer
     *
     * --test keeps its own config (settings-test.json) and local files, which
     * mock runs fill with mock spools. A run with --real-moonraker must carry
     * none of that onto the printer, where it would read as the printer's own.
     * @return true under --test with --real-moonraker
     */
    bool test_state_meets_real_printer() const {
        return test_mode && use_real_moonraker;
    }

    /**
     * @brief Check if we're in any form of test mode
     * @return true if test mode is enabled
     */
    bool is_test_mode() const {
        return test_mode;
    }

    /**
     * @brief Check if splash screen should be skipped based on command-line flags
     * @return true if --skip-splash flag set or test mode enabled
     *
     * Note: Callers should also check SettingsManager::get_skip_splash_once() for theme
     *       change restart flow. That flag is cleared after startup.
     */
    bool should_skip_splash() const {
        return skip_splash || test_mode;
    }

    /**
     * @brief Whether the GENERIC, sensor-driven filament runout modal may show.
     *
     * This is a policy question about which surface owns a runout, not a
     * detection question — every production caller has already established that
     * a sensor actually lost filament (FilamentSensorManager::has_real_runout())
     * before asking.
     *
     * Returns false when the active AMS raises its own runout fault (AFC, Happy
     * Hare, AD5X IFS, CFS), because that backend's modal carries better,
     * hardware-derived recovery actions and two dialogs for one runout is worse
     * than one. Returns true otherwise, including for a hub AMS that has no
     * error hook of its own (ACE, QIDI Box) — suppressing those left the user
     * with nothing (prestonbrown/helixscreen#1250). Bypass-active and tool
     * changers always show. Overridable with HELIX_FORCE_RUNOUT_MODAL=1.
     *
     * @return true if the generic runout modal should be displayed
     */
    bool should_show_runout_modal() const;

    enum class RunoutModalGate {
        Show,
        Suppress,
        /// The backend raises its own runout fault during a job; the guidance on a
        /// paused print waits for it (helix::runout_ownership).
        AwaitBackendFault,
    };

    /**
     * @brief should_show_runout_modal()'s answer, with the reason it holds the modal.
     *
     * AwaitBackendFault for a backend declaring raises_runout_fault_during_job;
     * Suppress for every other reason should_show_runout_modal() says false.
     */
    RunoutModalGate runout_modal_gate() const;
};

/**
 * @brief Get global runtime configuration
 * @return Pointer to the global runtime configuration
 */
RuntimeConfig* get_runtime_config();