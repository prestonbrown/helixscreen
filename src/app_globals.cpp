// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file app_globals.cpp
 * @brief Global application state and accessors
 *
 * Provides centralized access to global singleton instances like MoonrakerClient,
 * PrinterState, and reactive subjects. This module exists to:
 * 1. Keep main.cpp cleaner and more focused
 * 2. Provide a single point of truth for global state
 * 3. Make it easier to add new global subjects/singletons
 */

#include "app_globals.h"

#ifdef __ANDROID__
#include <SDL.h>
#endif

#include "ui_modal.h"

#include "board_identity.h"
#include "config.h"
#include "core/data_root_resolver.h"
#include "core/file_io.h"
#include "i_moonraker_api.h"
#include "i_moonraker_client.h"
#ifdef HELIX_ENABLE_MOCKS
// Complete type needed for the derived->base pointer comparison in
// set_moonraker_client().
#include "moonraker_client_mock.h"
#endif
#include "core/static_subject_registry.h"
#include "core/subject.h"
#include "env_knobs.h"
#include "helix_features.h"
#include "panel_widget_manager.h"
#include "platform_capabilities.h"
#include "platform_info.h"
#include "printer_state.h"
#include "system/child_process.h"
#include "system/helix_paths.h"
#include "temperature_controller.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <climits>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>
#include <vector>

// Platform-specific includes for process restart and the sudo capability probe
#if defined(__unix__) || defined(__APPLE__)
#include <sys/wait.h> // waitpid, WNOHANG
#include <unistd.h>   // fork, execv, usleep
using namespace helix;

#endif

// Global singleton instances (extern declarations in header, definitions here)
// These are set by main.cpp during initialization
static IMoonrakerClient* g_moonraker_client = nullptr;
#ifdef HELIX_ENABLE_MOCKS
// Alias for g_moonraker_client under the concrete mock type; see
// get_moonraker_client_mock(). Kept in lockstep with the pointer above.
static MoonrakerClientMock* g_moonraker_client_mock = nullptr;
#endif
static IMoonrakerAPI* g_moonraker_api = nullptr;
static MoonrakerManager* g_moonraker_manager = nullptr;
static JobQueueState* g_job_queue_state = nullptr;
static PrintHistoryManager* g_print_history_manager = nullptr;
static TemperatureHistoryManager* g_temp_history_manager = nullptr;

// Global reactive subjects with RAII cleanup
static SubjectManager g_subjects;
static helix::Subject g_notification_subject;
static helix::Subject g_show_beta_features_subject;
static helix::Subject g_home_edit_mode_subject;
static helix::Subject g_home_edit_page_deletable_subject;
static helix::Subject g_platform_extras_subject;
static helix::Subject g_screen_power_supported_subject;
static helix::Subject g_camera_supported_subject;
static helix::Subject g_console_supported_subject;
static helix::Subject g_host_terminal_supported_subject;
static helix::Subject g_timelapse_viewer_supported_subject;
static helix::Subject g_update_channels_supported_subject;
static helix::Subject g_platform_tier_subject;
static helix::Subject g_print_camera_subject;
static helix::Subject g_wizard_active_subject;

// Application quit flag. Set from signal handlers and from worker threads
// (remote control, update checks) and read by the main loop, so it must be a
// lock-free atomic: only those are async-signal-safe.
static std::atomic<bool> g_quit_requested{false};
static_assert(std::atomic<bool>::is_always_lock_free, "quit flag must be async-signal-safe");

// When set, main() will execv() the stored argv after normal cleanup runs.
// Used to implement in-place restart without forking a second instance that
// would race the parent's cleanup and collide on the .helix-screen.lock file.
static std::atomic<bool> g_restart_after_quit{false};

// Wizard active flag
static bool g_wizard_active = false;
static std::function<void()> g_wizard_completion_cb;
static std::function<void()> g_wizard_cancel_cb;

// Stored command-line arguments for restart capability
static std::vector<char*> g_stored_argv;
static std::string g_executable_path;
static std::string g_invoked_path;

IMoonrakerClient* get_moonraker_client() {
    return g_moonraker_client;
}

void set_moonraker_client(IMoonrakerClient* client) {
    g_moonraker_client = client;
#ifdef HELIX_ENABLE_MOCKS
    // The mock alias only stays valid while it names the same object. Anyone
    // replacing or clearing the client invalidates it; the caller that installs
    // a mock re-publishes it right after this call.
    if (static_cast<IMoonrakerClient*>(g_moonraker_client_mock) != client) {
        g_moonraker_client_mock = nullptr;
    }
#endif
}

#ifdef HELIX_ENABLE_MOCKS
MoonrakerClientMock* get_moonraker_client_mock() {
    return g_moonraker_client_mock;
}

void set_moonraker_client_mock(MoonrakerClientMock* client) {
    g_moonraker_client_mock = client;
}
#endif

IMoonrakerAPI* get_moonraker_api() {
    return g_moonraker_api;
}

void set_moonraker_api(IMoonrakerAPI* api) {
    g_moonraker_api = api;
}

TemperatureController* get_temperature_controller() {
    return PanelWidgetManager::instance().shared_resource<TemperatureController>();
}

MoonrakerManager* get_moonraker_manager() {
    return g_moonraker_manager;
}

void set_moonraker_manager(MoonrakerManager* manager) {
    g_moonraker_manager = manager;
}

JobQueueState* get_job_queue_state() {
    return g_job_queue_state;
}

void set_job_queue_state(JobQueueState* state) {
    g_job_queue_state = state;
}

PrintHistoryManager* get_print_history_manager() {
    return g_print_history_manager;
}

void set_print_history_manager(PrintHistoryManager* manager) {
    g_print_history_manager = manager;
}

TemperatureHistoryManager* get_temperature_history_manager() {
    return g_temp_history_manager;
}

void set_temperature_history_manager(TemperatureHistoryManager* manager) {
    g_temp_history_manager = manager;
}

PrinterState& get_printer_state() {
    // Singleton instance - created once, lives for lifetime of program
    static PrinterState instance;
    return instance;
}

// The subjects above are constructed before lv_init(), so their nodes exist only from
// app_globals_init_subjects() on; these getters are valid from then.
helix::Subject& get_notification_subject() {
    return g_notification_subject;
}

helix::Subject& get_home_edit_mode_subject() {
    return g_home_edit_mode_subject;
}

// NAMESPACE_OK: definition of a file-scope declaration in app_globals.h
helix::Subject& get_home_edit_page_deletable_subject() {
    return g_home_edit_page_deletable_subject;
}

// NAMESPACE_OK: definition of a file-scope declaration in app_globals.h
SubjectLifetime get_app_globals_subjects_lifetime() {
    return g_subjects.get_subjects_lifetime();
}

helix::Subject& get_wizard_active_subject() {
    return g_wizard_active_subject;
}

// Track if subjects are initialized
static bool g_subjects_initialized = false;

void app_globals_init_subjects() {
    if (g_subjects_initialized) {
        spdlog::debug("[App Globals] Subjects already initialized, skipping");
        return;
    }

    // Initialize notification subject (stores NotificationData pointer)
    // Note: Not using UI_MANAGED_SUBJECT_POINTER because this subject is accessed
    // programmatically via get_notification_subject(), not through XML bindings
    g_notification_subject.init_pointer(nullptr);
    g_subjects.register_subject(&g_notification_subject);

    // Initialize beta features visibility subject (config-driven, used by multiple panels)
    Config* config = Config::get_instance();
    bool beta_enabled = config->is_beta_features_enabled();
    g_show_beta_features_subject.init_int(beta_enabled ? 1 : 0);
    g_subjects.publish("show_beta_features", &g_show_beta_features_subject);

    // Initialize home edit mode subject (controls navbar done button visibility)
    g_home_edit_mode_subject.init_int(0);
    g_subjects.publish("home_edit_mode", &g_home_edit_mode_subject);
    g_home_edit_page_deletable_subject.init_int(0);
    g_subjects.publish("home_edit_page_deletable", &g_home_edit_page_deletable_subject);

    // Platform-availability gate for excluded v1 (ESP32 / K-Touch) hardware
    // features whose affordances are XML-declarative and cannot be hidden from a
    // compiled TU (their owning overlay is excluded from the app_srcs manifest).
    // 1 = affordances render exactly as today (every non-ESP32 build); 0 = hidden.
    // The default of 1 keeps all desktop/embedded builds behaviorally identical —
    // only the ESP32 v1 cut flips it to 0. XML rows bind via:
    //   <bind_flag_if_eq subject="platform_extras_available" flag="hidden" ref_value="0"/>
    // Cleanup is co-located: register_subject() below hands it to g_subjects, which
    // app_globals_deinit_subjects() (registered with StaticSubjectRegistry above)
    // deinits before lv_deinit().
#if defined(HELIX_PLATFORM_ESP32)
    g_platform_extras_subject.init_int(0);
#else
    g_platform_extras_subject.init_int(1);
#endif
    g_subjects.publish("platform_extras_available", &g_platform_extras_subject);

    // Whether this screen can power its own host; see
    // helix::platform_screen_power_supported(), the single home of the rule.
    // Seeded at init (platform identity does not change mid-run). The Safety
    // overlay hides its shutdown/reboot target row on 0.
    g_screen_power_supported_subject.init_int(helix::platform_screen_power_supported() ? 1 : 0);
    g_subjects.publish("platform_screen_power_supported", &g_screen_power_supported_subject);

    // Whether this build can show a camera at all. HELIX_HAS_CAMERA (lv_conf.h)
    // compiles the camera view out of the low-RAM printer-embedded builds, where
    // a webcam Moonraker reports must still not offer a camera entry point. XML
    // gates via:
    //   <bind_flag_if_eq subject="platform_camera_supported" flag="hidden" ref_value="0"/>
    g_camera_supported_subject.init_int(HELIX_HAS_CAMERA ? 1 : 0);
    g_subjects.publish("platform_camera_supported", &g_camera_supported_subject);

    // Whether this build has the G-code console (HELIX_HAS_CONSOLE, off in the K-Touch
    // feature profile). XML gates via:
    //   <bind_flag_if_eq subject="platform_console_supported" flag="hidden" ref_value="0"/>
    g_console_supported_subject.init_int(HELIX_HAS_CONSOLE ? 1 : 0);
    g_subjects.publish("platform_console_supported", &g_console_supported_subject);

    // Whether this build can list and play timelapse videos (HELIX_HAS_TIMELAPSE_VIEWER; off
    // on the K-Touch and in the iOS app). The Advanced panel's Timelapse Videos row binds
    // hidden on 0, whatever the printer reports.
    g_timelapse_viewer_supported_subject.init_int(HELIX_HAS_TIMELAPSE_VIEWER ? 1 : 0);
    g_subjects.publish("platform_timelapse_viewer_supported",
                       &g_timelapse_viewer_supported_subject);

    // Whether this build may follow Beta and Dev (helix::platform_update_channels_supported()).
    // The update channel picker hides on 0.
    g_update_channels_supported_subject.init_int(helix::platform_update_channels_supported() ? 1
                                                                                             : 0);
    g_subjects.publish("platform_update_channels_supported", &g_update_channels_supported_subject);

    // Whether the Host Terminal can run here (helix::platform_host_terminal_supported()).
    // Its Advanced rows bind hidden on 0, whatever the opt-in setting says.
    g_host_terminal_supported_subject.init_int(helix::platform_host_terminal_supported() ? 1 : 0);
    g_subjects.publish("platform_host_terminal_supported", &g_host_terminal_supported_subject);

    // Hardware tier (helix::PlatformTier as an int: 0 EMBEDDED, 1 BASIC,
    // 2 STANDARD), the same classification that turns animations off. XML
    // trades appearance for render cost on the limited tiers via:
    //   <bind_style_if_lt name="..." subject="platform_tier" ref_value="2"/>
    static_assert(static_cast<int>(PlatformTier::STANDARD) == 2,
                  "XML binds platform_tier < 2 as the limited tiers");
    const PlatformTier tier = PlatformCapabilities::detect().tier;
    g_platform_tier_subject.init_int(static_cast<int>(tier));
    g_subjects.publish("platform_tier", &g_platform_tier_subject);

    // Whether the print screen may show the camera while this host also runs the
    // printer; a screen on another machine always may.
    const std::string dt_model =
        helix::text_io::read_first_line("/proc/device-tree/model").value_or("");
    g_print_camera_subject.init_int(
        helix::board::print_camera_allowed(helix::board::current(), dt_model, tier) ? 1 : 0);
    g_subjects.publish("platform_print_camera", &g_print_camera_subject);

    // Initialize wizard-active subject (observable mirror of is_wizard_active()).
    // Seed from the current flag so it is correct even when set_wizard_active()
    // ran before this init. Not XML-bound — observed programmatically only.
    g_wizard_active_subject.init_int(g_wizard_active ? 1 : 0);
    g_subjects.register_subject(&g_wizard_active_subject);

    // Initialize modal dialog subjects (for modal_dialog.xml binding)
    helix::ui::modal_init_subjects();

    g_subjects_initialized = true;

    // Self-register cleanup — ensures deinit runs before lv_deinit()
    StaticSubjectRegistry::instance().register_deinit("AppGlobals", app_globals_deinit_subjects);

    spdlog::trace("[App Globals] Global subjects initialized");
}

void helix::reset_quit_request_for_test() {
    g_quit_requested.store(false, std::memory_order_release);
    g_restart_after_quit.store(false, std::memory_order_release);
}

void helix::reset_app_globals_subject_values_for_test() {
    if (!g_subjects_initialized) {
        app_globals_init_subjects();
        return;
    }
    // Startup values of the subjects a session mutates; the platform gates are
    // constants of the build and never move.
    // The wizard callbacks capture their owners; one left set would call into a
    // dead object from a later case's cancel or completion.
    g_wizard_completion_cb = nullptr;
    g_wizard_cancel_cb = nullptr;
    g_wizard_active = false;
    lv_subject_set_int(&g_wizard_active_subject, 0);
    lv_subject_set_int(&g_home_edit_mode_subject, 0);
    lv_subject_set_int(&g_home_edit_page_deletable_subject, 0);
    lv_subject_set_int(&g_show_beta_features_subject,
                       Config::get_instance()->is_beta_features_enabled() ? 1 : 0);
    lv_subject_set_pointer(&g_notification_subject, nullptr);
}

void app_globals_deinit_subjects() {
    if (!g_subjects_initialized) {
        return;
    }
    g_subjects.deinit_all();
    g_subjects_initialized = false;
    spdlog::debug("[App Globals] Global subjects deinitialized");
}

void app_store_argv(int argc, char** argv) {
    // Store a copy of argv for restart capability
    g_stored_argv.clear();

    if (argc > 0 && argv && argv[0]) {
        // Store executable path, resolved to absolute for safe restart via execv()
        g_executable_path = argv[0];

        // Runs before Application changes directory, so a relative argv[0] still
        // resolves against the directory it was typed in.
        char cwd[PATH_MAX];
        g_invoked_path =
            helix::invoked_exe_path(argv[0], getcwd(cwd, sizeof(cwd)) ? cwd : std::string());

        // Resolve to absolute path to prevent symlink/CWD attacks on restart
#ifdef __linux__
        {
            char buf[PATH_MAX];
            ssize_t len = readlink("/proc/self/exe", buf, sizeof(buf) - 1);
            if (len > 0) {
                buf[len] = '\0';
                g_executable_path = buf;
            }
        }
#else
        {
            char* resolved = realpath(argv[0], nullptr);
            if (resolved) {
                g_executable_path = resolved;
                free(resolved);
            }
        }
#endif

        // Copy all arguments
        for (int i = 0; i < argc; ++i) {
            if (argv[i]) {
                g_stored_argv.push_back(strdup(argv[i]));
            }
        }
        // execv requires NULL-terminated array
        g_stored_argv.push_back(nullptr);

        spdlog::debug("[App Globals] Stored {} command-line arguments for restart capability",
                      argc);
    }
}

void app_request_quit() {
    spdlog::info("[App Globals] Application quit requested");
    g_quit_requested.store(true, std::memory_order_release);
}

void app_request_quit_signal_safe() {
    g_quit_requested.store(true, std::memory_order_release);
}

void app_request_restart() {
    spdlog::info("[App Globals] Application restart requested");

    if (g_stored_argv.empty() || g_executable_path.empty()) {
        spdlog::error(
            "[App Globals] Cannot restart: argv not stored. Call app_store_argv() at startup.");
        g_quit_requested.store(true, std::memory_order_release); // Fall back to quit
        return;
    }

    // In-place restart: set a flag, request quit, and let main() execv() the
    // stored argv after normal cleanup runs.  The old fork+exec pattern raced
    // parent cleanup against child startup — the child execv'd 100 ms later
    // while the parent still held the .helix-screen.lock file, so the child
    // aborted ("Another instance is already running") and lingered as a
    // zombie while the parent's own cleanup sometimes hung.  A single-process
    // restart avoids the lock collision entirely.
    g_restart_after_quit.store(true, std::memory_order_release);
    g_quit_requested.store(true, std::memory_order_release);
}

void app_request_restart_service() {
    // Under any supervisor, just exit cleanly: the supervisor restarts us, and
    // re-exec'ing ourselves as well would leave two instances running. The choice
    // itself lives in app_restart_strategy_for_env() so it can be tested without
    // mutating the environment.
    switch (app_restart_strategy_for_env(getenv("INVOCATION_ID"), getenv("HELIX_SUPERVISED"))) {
    case AppRestartStrategy::Systemd:
        spdlog::info("[App Globals] Running under systemd - quitting for service restart");
        app_request_quit();
        break;
    case AppRestartStrategy::Watchdog:
        spdlog::info("[App Globals] Running under watchdog - quitting for supervised restart");
        app_request_quit();
        break;
    case AppRestartStrategy::ReExecInPlace:
        app_request_restart();
        break;
    }
}

char** app_get_stored_argv() {
    if (g_stored_argv.empty())
        return nullptr;
    return g_stored_argv.data();
}

const char* app_get_executable_path() {
    return g_executable_path.empty() ? nullptr : g_executable_path.c_str();
}

const std::string& helix::app_invoked_path() {
    return g_invoked_path;
}

bool app_restart_after_quit_requested() {
    return g_restart_after_quit.load(std::memory_order_acquire);
}

bool app_quit_requested() {
    return g_quit_requested.load(std::memory_order_acquire);
}

bool is_wizard_active() {
    return g_wizard_active;
}

void set_wizard_active(bool active) {
    bool was_active = g_wizard_active;
    g_wizard_active = active;
    spdlog::debug("[App Globals] Wizard active state set to: {}", active);

    // Mirror into the observable subject so observers (e.g. the PLR offer
    // controller) see the edge. Guard on init: set_wizard_active() can run
    // before app_globals_init_subjects(), and init seeds the subject from the
    // current flag, so skipping here loses nothing. Called on the main thread.
    if (g_subjects_initialized) {
        lv_subject_set_int(&g_wizard_active_subject, active ? 1 : 0);
    }

    // Fire completion callback when wizard transitions from active to inactive
    if (was_active && !active && g_wizard_completion_cb) {
        g_wizard_completion_cb();
    }
}

void set_wizard_completion_callback(std::function<void()> cb) {
    g_wizard_completion_cb = std::move(cb);
}

void set_wizard_cancel_callback(std::function<void()> cb) {
    g_wizard_cancel_cb = std::move(cb);
}

std::function<void()> get_wizard_cancel_callback() {
    return g_wizard_cancel_cb;
}

// CACHE DIRECTORY HELPER
//
// The resolution cascade itself lives in src/settings/helix_cache_dir.cpp;
// its declarations are in app_globals.h.

std::string app_get_install_root() {
    static const std::string cached = []() {
        std::string root = helix::board::resolve_install_root(g_executable_path);
        if (root.empty() && !g_invoked_path.empty()) {
            root = helix::board::resolve_install_root(g_invoked_path);
        }
        return root;
    }();
    return cached;
}

std::string helix::writable_install_root(const std::string& install_root) {
    return platform_defaults_to_external_updates() ? std::string() : install_root;
}

// NAMESPACE_OK: app_get_* path accessor, alongside its siblings
std::string app_get_writable_install_root() {
    return helix::writable_install_root(app_get_install_root());
}

std::string app_get_cache_dir() {
    static const std::string cached = []() {
        std::string p = get_helix_cache_dir(""); // base, no subdir
        while (p.size() > 1 && p.back() == '/')
            p.pop_back();
        return p;
    }();
    return cached;
}

std::string app_get_runtime_dir() {
    // Writable base dir for SHORT-LIVED runtime files (nmcli stderr capture,
    // screenshots, timelapse temp downloads). Prefers fast tmpfs (/tmp) so
    // existing file paths and scripts/screenshot.sh keep working on normal
    // devices; falls back to the persistent cache dir when /tmp is read-only
    // (ProtectSystem=strict sandbox on Sonic Pad / OrangePi Zero3). Returns a
    // base dir with NO trailing slash; callers append "/<name>".
    std::vector<std::string> candidates;
    if (const char* e = std::getenv("HELIX_TMP_DIR"); e && e[0] != '\0')
        candidates.emplace_back(e);
    // /tmp first (after the explicit override) so behavior is unchanged on normal
    // devices — scripts/screenshot.sh and other tooling read the usual /tmp paths,
    // and a desktop's writable XDG_RUNTIME_DIR must NOT pull writes off /tmp.
    candidates.emplace_back("/tmp");
    candidates.emplace_back("/var/tmp");
    if (const char* x = std::getenv("XDG_RUNTIME_DIR"); x && x[0] != '\0')
        candidates.emplace_back(x);
    std::string dir = helix::paths::first_writable_dir(candidates);
    if (!dir.empty())
        return helix::paths::strip_trailing_slash(dir);
    // /tmp-family read-only (sandbox) — use the persistent cache dir, which
    // resolves under ~/.cache / install root (writable under ReadWritePaths).
    const std::string cache = app_get_cache_dir();
    if (!cache.empty()) {
        std::string p = cache + "/runtime";
        // Unlike the cache cascade, this is the terminal rung and creating it
        // IS the intent — but check viability first anyway so a non-writable
        // cache root is rejected without a half-made directory left under it.
        if (helix::paths::can_create_dir(p) && helix::paths::ensure_dir(p) &&
            helix::paths::probe_writable(p))
            return p;
    }
    spdlog::warn("[App Globals] No writable runtime dir found; using /tmp (writes may fail)");
    return "/tmp";
}

std::string app_get_config_dir() {
    static const std::string cached = []() {
        std::string cfg = helix::get_user_config_dir(); // "config" or $HELIX_CONFIG_DIR
        while (cfg.size() > 1 && cfg.back() == '/')
            cfg.pop_back();
        if (!cfg.empty() && cfg.front() == '/') {
            return cfg; // absolute already
        }
        const std::string root = app_get_install_root();
        if (!root.empty()) {
            return root + "/" + cfg;
        }
        return cfg; // best-effort relative fallback
    }();
    return cached;
}

bool updates_externally_managed() {
    static const bool cached = compute_updates_externally_managed(
        std::getenv("HELIX_DISABLE_AUTO_UPDATES"), helix::platform_defaults_to_external_updates());
    return cached;
}

// Run `sudo -n true` and report whether it exited 0. `-n` is non-interactive:
// with NOPASSWD sudoers it succeeds immediately, otherwise it fails immediately
// rather than prompting, which matches how install.sh runs (forked with no tty).
//
// Bounded: sudoers can be backed by LDAP/SSSD, where a lookup against an
// unreachable directory blocks for the resolver's own timeout. This is called
// from the main thread during startup, so poll for the child instead of a
// blocking waitpid() and treat "still running at the deadline" as no.
static bool probe_passwordless_sudo() {
    constexpr auto kTimeout = std::chrono::milliseconds(2000);
    constexpr auto kPollInterval = std::chrono::milliseconds(20);
    constexpr auto kTermGrace = std::chrono::milliseconds(100);

    // Built before the fork, on the main thread: the child of this threaded
    // process may not allocate or call setenv(). systemd services can start
    // with PATH unset, which would misreport a sudo-capable box as not.
    auto env = ChildEnvironment::snapshot();
    env.ensure_path();
    const std::string sudo = env.find_program("sudo");
    if (sudo.empty()) {
        return false; // no sudo binary
    }
    const char* argv[] = {"sudo", "-n", "true", nullptr};
    // Only the exit status matters: sudo's output goes to /dev/null.
    const pid_t pid = spawn_child(sudo.c_str(), argv, env.envp(), ChildIo{});
    if (pid < 0) {
        spdlog::warn("[Updates] spawning the sudo probe failed: {}", strerror(errno));
        return false;
    }

    const ChildWaitResult wait = terminate_and_reap(
        pid, std::chrono::steady_clock::now() + kTimeout, kTermGrace, kPollInterval);
    if (wait.outcome == ChildWaitOutcome::TimedOut) {
        spdlog::warn("[Updates] sudo probe did not finish in {}ms — assuming no escalation",
                     kTimeout.count());
    }
    return wait.outcome == ChildWaitOutcome::Exited && wait.exit_code() == 0;
}

static bool (*g_escalation_probe)() = probe_passwordless_sudo;

// NAMESPACE_OK: definition of a file-scope declaration in app_globals.h
void set_root_escalation_probe(bool (*probe)()) {
    g_escalation_probe = probe ? probe : probe_passwordless_sudo;
}

bool root_escalation_available() {
    static const bool cached = []() {
        if (geteuid() == 0) {
            return true; // already root — every embedded platform runs this way
        }
        const bool ok = g_escalation_probe();
        spdlog::info("[Updates] Passwordless sudo {}", ok ? "available" : "unavailable");
        return ok;
    }();
    return cached;
}

bool self_update_supported() {
    static const bool cached = []() {
        const std::string root = app_get_install_root();
        // Ask without escalation first so a writable install tree never pays for
        // the sudo probe. That matters beyond speed: the shipped systemd unit sets
        // NoNewPrivileges=true, which makes sudo fail regardless of sudoers, so
        // escalation is a dead end for exactly the services that need it most.
        if (compute_self_update_supported(root, /*can_escalate=*/false)) {
            return true;
        }
        const bool escalate = root_escalation_available();
        if (!escalate) {
            spdlog::info("[Updates] Self-update unsupported: neither {} nor its parent is "
                         "writable and root is not obtainable",
                         root);
        }
        return compute_self_update_supported(root, escalate);
    }();
    return cached;
}

bool update_install_suppressed() {
    return compute_update_install_suppressed(updates_externally_managed(), self_update_supported());
}

bool update_checks_suppressed() {
    // Deliberately NOT the install gate. Checking is a manifest fetch over the
    // network — it needs nothing from the filesystem, so a tree we cannot write
    // is no reason to refuse to LOOK. The two questions shared one predicate
    // until now, which made every false negative in self_update_supported() a
    // permanent lockout: the rows vanished, so the user could not see that an
    // update existed, and the fix could only ship inside the update they were
    // being kept from. Only a firmware opt-out silences the check.
    return updates_externally_managed();
}
