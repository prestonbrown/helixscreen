// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "async_lifetime_guard.h"
#include "cli_args.h"
#include "core/observer_guard.h"
#include "freeze_report.h"
#include "gcode_preview_sweep.h"
#include "gcode_response_routing.h"
#include "lvgl/lvgl.h"
#include "main_loop_handler.h"
#include "printer_session.h"
#include "splash_screen_manager.h"
#include "system/crash_reporter.h"
#include "upgrade_banner.h"
#include "wizard_step.h" // helix::wizard::StepId
#include "xml_hot_reloader.h"

#ifdef HELIX_ENABLE_REMOTE_CONTROL
#include "remote_control_server.h"
#endif

#include <chrono>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace helix {
class Config;
}
namespace helix::input {
class VolumeKeyReader;
} // namespace helix::input

#if HELIX_HAS_PLUGINS
namespace helix::plugin {
class PluginHost;
class PluginDirWatcher;
class PluginSyncDriver;
struct SyncResult;
} // namespace helix::plugin
#endif
namespace helix {
class PrinterDiscovery;
} // namespace helix
class DisplayManager;
class SubjectInitializer;
class MoonrakerManager;
namespace helix {
class PanelFactory;
}
class JobQueueState;
class PrintHistoryManager;
class TemperatureHistoryManager;

/**
 * @brief Main application orchestrator
 *
 * Application coordinates all subsystems in the correct order:
 * 1. Parse CLI args and configure runtime settings
 * 2. Initialize display (LVGL, backend, input devices)
 * 3. Register fonts and images
 * 4. Initialize reactive subjects
 * 5. Create UI from XML and wire panels
 * 6. Initialize Moonraker client/API
 * 7. Connect to printer and run main loop
 * 8. Shutdown in reverse order
 *
 * Usage:
 *   Application app;
 *   return app.run(argc, argv);
 */
class Application {
  public:
    Application();
    ~Application();

    Application(const Application&) = delete;
    Application& operator=(const Application&) = delete;
    Application(Application&&) = delete;
    Application& operator=(Application&&) = delete;

    /**
     * @brief Run the application
     * @param argc Command line argument count
     * @param argv Command line argument array
     * @return Exit code (0 = success)
     */
    int run(int argc, char** argv);

    /// Advances on every return to the foreground. On iOS an unlock is one, so
    /// display sleep reads it to wake after the OS turned the screen off.
    static int foreground_seq();

  private:
    /// Allow test-only accessor to reach protected/private members
    friend class ApplicationTestAccess;

    // Initialization phases
    bool parse_args(int argc, char** argv);
    bool init_config();
    bool init_logging();
    bool init_display();
    bool rotation_probe_wanted() const;
    void run_rotation_probe_and_layout();
    bool init_theme();
    bool init_assets();
    bool register_widgets();
    bool register_xml_components();
    bool init_translations();
    void apply_startup_cli_actions();
    /// Open the touch calibration overlay; accepting it clears force_calibration.
    /// @p close_when_idle: see TouchCalibrationOverlay::show().
    void show_touch_calibration(bool close_when_idle = false);
    /// A finger held still anywhere opens touch calibration (TouchHoldGesture).
    void install_touch_hold_recalibrate();
    bool run_wizard();

    int main_loop();
    void handle_keyboard_shortcuts();
    void process_notifications();
    void check_timeouts();

    void shutdown();

    void ensure_project_root_cwd();
#if HELIX_ENABLE_SCREENSAVER
    void show_screensaver_migration_notice_if_pending();
#endif
    void check_wifi_availability();

    // Process-scoped services, which a printer switch leaves running. Each group runs at its
    // own point in run()'s ladder, which fixes its order against the panel subjects, the
    // connection and the UI.
    void init_process_services();
    void init_sound_services();
    void init_volume_keys();
    void init_monitoring_services();

    /// True from the moment the platform says the app is entering the
    /// background until it returns. Any thread: the monitor thread reads it.
    static bool app_backgrounded();

    /// True while the platform has the app's window on screen. Android's own answer
    /// where there is one: app_backgrounded() is written by the main loop, so a loop
    /// stuck on the way back from the background leaves it set. Any thread.
    static bool host_shows_app();

    /// What the memory monitor calls once the main loop has stopped ticking for
    /// the hang threshold. Runs on the monitor thread.
    static void report_main_loop_stall(uint32_t stalled_ms);

#ifdef __ANDROID__
    /// Save a freeze report when frames stop reaching the screen while the loop runs.
    void watch_presented_frames(uint32_t now_ms);

    /// Start judging frames afresh: called on the return from the background.
    void restart_presented_frame_watch();
#endif

    // Owned managers (in initialization order)
    /// Expires the callbacks Application defers to the main thread — the
    /// hardware-role reapply, the two ActionPrompt modal hops off the WebSocket
    /// thread, and the wizard-cancel soft restart. Invalidated explicitly at the
    /// top of shutdown() rather than relying on member destruction order: the
    /// owned subsystems below are what those callbacks touch, and a guard that
    /// only expired via its own destructor would still read as live while those
    /// members were being torn down. Application is a stack local in main() with
    /// no deinit_subjects(), so shutdown()/destruction is the only teardown
    /// point (#1165).
    helix::AsyncLifetimeGuard m_async_lifetime;

    std::unique_ptr<DisplayManager> m_display;
    std::unique_ptr<helix::XmlHotReloader> m_hot_reloader;
    /// Deletes the preview copies an earlier run left, in the background.
    helix::gcode::StalePreviewSweeper m_preview_sweeper;
    /// Hardware volume keys on a framebuffer or DRM display; null elsewhere.
    std::unique_ptr<helix::input::VolumeKeyReader> m_volume_keys;

    helix::Config* m_config = nullptr; // Singleton, not owned
    helix::CliArgs m_args;

    // Screen dimensions (0 = auto-detect from display hardware)
    int m_screen_width = 0;
    int m_screen_height = 0;

    // HELIX_SCREEN_SIZE as read by parse_args(), which runs before logging is
    // up; init logs the verdict once the sinks exist.
    std::optional<std::string> m_screen_size_env;
    bool m_screen_size_env_valid = false;

    // First-boot rotation probe decision, taken in init_display() before the
    // display exists; the orientation that boot applied without asking is
    // DisplayManager::first_boot_orientation()
    bool m_rotation_probe_wanted = false;

    // Screen (not owned, managed by LVGL); the session reads it through a reference
    lv_obj_t* m_screen = nullptr;

    // Periodic timeout checking (Moonraker connection health)
    uint32_t m_last_timeout_check = 0;
    uint32_t m_timeout_check_interval = 2000;

    // Main loop timing handler (screenshot, auto-quit, benchmark)
    helix::application::MainLoopHandler m_loop_handler;

    bool acquire_instance_lock();
    void release_instance_lock();
    int m_lock_fd = -1;

    // Android lifecycle pause/resume
    void on_enter_background();
    void on_enter_foreground();
    bool m_backgrounded = false;
#ifdef __ANDROID__
    helix::freeze_report::PresentFailureWatch m_present_watch;
    uint32_t m_present_serial = 0; ///< the last frame watch_presented_frames() judged
#endif

    // Debounce for force_reconnect: on_enter_foreground and the DisplayManager
    // sleep callback can both fire for the same wake event. Without this, the
    // second call bumps the connection generation and makes the first
    // discovery's subscription stale — leaving the temp overlay dead (#1245).
    std::chrono::steady_clock::time_point m_last_force_reconnect{};

    // State
    bool m_running = false;
    bool m_wizard_active = false;
    bool m_shutdown_complete = false;

    // Process-scoped services. They outlive m_session, which reaches the banner through its
    // Host. shutdown() stops the server and the banner, so destruction finds them idle; the
    // reporter holds no resources.
    CrashReporter m_crash_reporter;
    helix::UpgradeBanner m_upgrade_banner;
#ifdef HELIX_ENABLE_REMOTE_CONTROL
    helix::RemoteControlServer m_remote_control;
#endif

    /// Everything a printer switch destroys and rebuilds: the printer connection, its panels
    /// and subjects, and the state machine that switches between printers.
    helix::PrinterSession m_session;

    // Splash screen lifecycle and framebuffer handoff
    helix::application::SplashScreenManager m_splash_manager;
};
