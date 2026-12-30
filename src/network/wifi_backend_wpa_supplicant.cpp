// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "wifi_backend_wpa_supplicant.h"

#include "board_identity.h"
#include "core/error_reporting.h"
#include "core/log_redact.h"
#include "core/run_capture.h"
#include "core/update_queue.h"
#include "helix_thread.h"
#include "lvgl.h"
#include "spdlog/fmt/fmt.h"
#include "spdlog/spdlog.h"
#include "wifi_5ghz_detection.h"
#include "wifi_country.h"
#include "wifi_regdomain.h"
#include "wifi_saved_config.h"
#include "wifi_ui_utils.h"

#include <cctype>
#include <optional>
#include <string_view>

#if !defined(__APPLE__) && !defined(__ANDROID__)
// Linux Implementation: Full wpa_supplicant integration

#include "wifi_backend_wpa_supplicant_internal.h"
#include "wifi_wpa_ctrl_io.h"
#include "wpa_ctrl.h"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <future>
#include <optional>
#include <sstream>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>
#include <unordered_map>

namespace fs = std::filesystem;
using helix::wifi_backend_wpa_supplicant_detail::describe_conf_access;
using helix::wifi_backend_wpa_supplicant_detail::detect_wpa_conf_path_from_proc;

/// Resolve a client socket directory visible outside systemd's PrivateTmp.
///
/// wpa_ctrl_open() binds a UNIX datagram reply socket in /tmp by default.
/// Under PrivateTmp=true the real /tmp is a private mount — wpa_supplicant
/// (running outside the namespace) cannot sendto() the reply address, so
/// wpa_ctrl_fd_attach() blocks until timeout.
///
/// We prefer /run/helixscreen (created by RuntimeDirectory=helixscreen in the
/// service unit).  Falls back to /tmp for manual/non-systemd launches.
static const char* resolve_wpa_client_dir() {
    // RuntimeDirectory is the ideal location — visible to all processes
    if (fs::is_directory("/run/helixscreen"))
        return "/run/helixscreen";
    return nullptr; // nullptr → wpa_ctrl_open() uses its /tmp default
}

/// Normalise a wpa_supplicant control-interface value to a plain directory.
///
/// The `-O` / `ctrl_interface` value is either a bare directory
/// (e.g. Creality's `/etc/wifi/wpa_supplicant/sockets`) or the keyed form
/// `DIR=<path> GROUP=<grp>` (the standard systemd launch).  Return the <path>.
static std::string parse_wpa_ctrl_value(std::string v) {
    const std::string key = "DIR=";
    const auto pos = v.find(key);
    if (pos != std::string::npos)
        v.erase(0, pos + key.size());
    // Drop a trailing " GROUP=..." (or any other whitespace-separated token).
    const auto ws = v.find_first_of(" \t");
    if (ws != std::string::npos)
        v.erase(ws);
    return v;
}

/// Parse a wpa_supplicant config file's `ctrl_interface=` directive.
///
/// Vendor init scripts frequently launch `wpa_supplicant -c <conf>` with a
/// non-standard ctrl_interface set in the config file rather than passing
/// -O/-C on the command line, so scanning the cmdline alone would miss them.
/// The value uses the same bare-dir or `DIR=<path> GROUP=<grp>` form as -O.
/// Returns "" if the file is unreadable, has no ctrl_interface, or the value
/// is not an absolute directory path.
namespace helix::wifi::detail {
std::string read_ctrl_interface_from_conf(const std::string& conf_path) {
    std::ifstream conf(conf_path);
    if (!conf.is_open())
        return {};

    const std::string key = "ctrl_interface=";
    std::string line;
    while (std::getline(conf, line)) {
        const auto first = line.find_first_not_of(" \t");
        if (first == std::string::npos || line[first] == '#')
            continue; // blank line or comment
        if (line.compare(first, key.size(), key) != 0)
            continue;

        std::string val = line.substr(first + key.size());
        // Trim trailing whitespace / CR (CRLF configs).
        const auto last = val.find_last_not_of(" \t\r\n");
        if (last != std::string::npos)
            val.erase(last + 1);

        std::string dir = parse_wpa_ctrl_value(std::move(val));
        // ctrl_interface may also be a DBus-style name; only accept it when it
        // resolves to an absolute filesystem directory path.
        if (!dir.empty() && dir.front() == '/')
            return dir;
    }
    return {};
}
} // namespace helix::wifi::detail

namespace helix::wifi_backend_wpa_supplicant_detail {
/// The process table the daemon scans read. HELIX_WPA_PROC_ROOT is the test
/// seam, like HELIX_WPA_NET_SYSFS: every scan opens each live PID's cmdline,
/// and on a host with tens of thousands of processes (a container that never
/// reaps its zombies) a scan costs a second, which is enough to push init_wpa()
/// past start()'s 5 s wait.
std::string wpa_proc_root() {
    const char* root = std::getenv("HELIX_WPA_PROC_ROOT");
    return (root != nullptr && root[0] != '\0') ? std::string(root) : "/proc";
}
} // namespace helix::wifi_backend_wpa_supplicant_detail

using helix::wifi_backend_wpa_supplicant_detail::wpa_proc_root;

/// The sysfs tree interface resolution reads (rfkill switches).
/// HELIX_WPA_SYS_ROOT is the test seam, like HELIX_WPA_PROC_ROOT.
static std::string wpa_sys_root() {
    const char* root = std::getenv("HELIX_WPA_SYS_ROOT");
    return (root != nullptr && root[0] != '\0') ? std::string(root) : "/sys";
}

/// Read an rfkill node's `soft` attribute: true when soft-blocked, nullopt
/// when it cannot be read.
static std::optional<bool> read_rfkill_soft_blocked(const std::string& rfkill_node) {
    std::ifstream soft_stream(rfkill_node + "/soft");
    int soft_blocked = 0;
    if (!(soft_stream >> soft_blocked))
        return std::nullopt;
    return soft_blocked == 1;
}

namespace helix::wifi_backend_wpa_supplicant_detail {
/// Inspect running processes for a `wpa_supplicant` daemon and return the
/// control-interface directory it was launched with.
///
/// The directory is whatever wpa_supplicant was launched with; some vendor
/// firmwares relocate it off the standard paths.  Auto-detecting it from the
/// live process lets us adapt without per-device patches or manual symlinks.
/// Precedence mirrors wpa_supplicant itself: `-O <dir>` overrides the control
/// directory; otherwise the `ctrl_interface` in the `-c <conf>` config file;
/// otherwise a `-C <ctrl>` value (used only when no -c is given).
/// Returns "" when not found (no daemon, no usable arg, or /proc unavailable).
/// Return the `-c <conf>` path of the running wpa_supplicant ("" if none).
///
/// Deliberately a separate walk rather than a shared scan with
/// detect_wpa_ctrl_dir_from_proc(): that function ships on every device and
/// its per-PID precedence/fallthrough is load-bearing, so it is left alone.
std::string detect_wpa_conf_path_from_proc() {
    std::error_code ec;
    const std::string proc = wpa_proc_root();
    if (!fs::is_directory(proc, ec))
        return {};

    for (const auto& entry : fs::directory_iterator(proc, ec)) {
        if (ec)
            break;
        const std::string name = entry.path().filename().string();
        if (name.empty() ||
            !std::all_of(name.begin(), name.end(), [](unsigned char c) { return std::isdigit(c); }))
            continue;

        std::ifstream cmd(entry.path() / "cmdline", std::ios::binary);
        if (!cmd.is_open())
            continue;
        std::vector<std::string> argv;
        std::string arg;
        while (std::getline(cmd, arg, '\0'))
            argv.push_back(arg);
        if (argv.empty() || fs::path(argv[0]).filename().string() != "wpa_supplicant")
            continue;

        for (size_t i = 1; i < argv.size(); ++i) {
            const std::string& a = argv[i];
            if (a == "-c" && i + 1 < argv.size())
                return argv[i + 1];
            if (a.rfind("-c", 0) == 0 && a.size() > 2)
                return a.substr(2);
        }
    }
    return {};
}
} // namespace helix::wifi_backend_wpa_supplicant_detail

static std::string detect_wpa_ctrl_dir_from_proc() {
    std::error_code ec;
    const std::string proc = wpa_proc_root();
    if (!fs::is_directory(proc, ec))
        return {};

    for (const auto& entry : fs::directory_iterator(proc, ec)) {
        if (ec)
            break;
        // PID directories only.
        const std::string name = entry.path().filename().string();
        if (name.empty() ||
            !std::all_of(name.begin(), name.end(), [](unsigned char c) { return std::isdigit(c); }))
            continue;

        // /proc/<pid>/cmdline is NUL-separated argv.
        std::ifstream cmd(entry.path() / "cmdline", std::ios::binary);
        if (!cmd.is_open())
            continue;
        std::vector<std::string> argv;
        std::string arg;
        while (std::getline(cmd, arg, '\0'))
            argv.push_back(arg);
        if (argv.empty())
            continue;

        // argv[0] basename must be wpa_supplicant.
        if (fs::path(argv[0]).filename().string() != "wpa_supplicant")
            continue;

        // Collect the relevant flags. Each accepts a separate "-X value" or a
        // joined "-Xvalue" form. -O / -C values may be the keyed
        // "DIR=<path> GROUP=<grp>" form (parse_wpa_ctrl_value handles both).
        std::string o_dir, c_val, conf_path;
        for (size_t i = 1; i < argv.size(); ++i) {
            const std::string& a = argv[i];
            if (a == "-O" && i + 1 < argv.size())
                o_dir = parse_wpa_ctrl_value(argv[++i]);
            else if (a.rfind("-O", 0) == 0 && a.size() > 2)
                o_dir = parse_wpa_ctrl_value(a.substr(2));
            else if (a == "-C" && i + 1 < argv.size())
                c_val = argv[++i];
            else if (a.rfind("-C", 0) == 0 && a.size() > 2)
                c_val = a.substr(2);
            else if (a == "-c" && i + 1 < argv.size())
                conf_path = argv[++i];
            else if (a.rfind("-c", 0) == 0 && a.size() > 2)
                conf_path = a.substr(2);
        }

        if (!o_dir.empty())
            return o_dir;
        if (!conf_path.empty()) {
            std::string conf_dir = helix::wifi::detail::read_ctrl_interface_from_conf(conf_path);
            if (!conf_dir.empty())
                return conf_dir;
        }
        if (!c_val.empty())
            return parse_wpa_ctrl_value(std::move(c_val));
    }
    return {};
}

/// Ordered list of directories that may hold wpa_supplicant control sockets.
///
/// Standard distros use /run/wpa_supplicant (with the legacy /var/run alias).
/// Vendor firmwares sometimes relocate the control interface — Creality's K2
/// Plus launches `wpa_supplicant ... -O /etc/wifi/wpa_supplicant/sockets`, which
/// left network discovery broken until users hand-symlinked the sockets into
/// /var/run.  We therefore (1) honour an explicit override, (2) auto-detect the
/// live -O path from the running daemon, then (3) fall back to the known-good
/// locations (including the Creality path).
static std::vector<std::string> wpa_socket_dirs() {
    std::vector<std::string> dirs;
    auto add = [&dirs](std::string d) {
        // Trim trailing slashes so de-duplication is stable.
        while (d.size() > 1 && d.back() == '/')
            d.pop_back();
        if (!d.empty() && std::find(dirs.begin(), dirs.end(), d) == dirs.end())
            dirs.push_back(std::move(d));
    };

    if (const char* env = std::getenv("HELIX_WPA_SOCKET_DIR"))
        add(env);
    add(detect_wpa_ctrl_dir_from_proc());
    add("/run/wpa_supplicant");
    add("/var/run/wpa_supplicant");
    add("/etc/wifi/wpa_supplicant/sockets"); // Creality K2 Plus / Creality OS

    return dirs;
}

/// Return the wpa_supplicant control-socket directory actually in use — the
/// first entry of wpa_socket_dirs() that exists and contains at least one
/// non-p2p control socket. Mirrors init_wpa()'s own socket search exactly (same
/// order, same is_socket + "p2p" filter) so resolve_and_store_interface()
/// probes candidates from the same directory init_wpa() just connected into.
/// A per-interface control socket: a socket that is not a p2p-dev endpoint.
static bool is_interface_ctrl_socket(const fs::path& path) {
    std::error_code ec;
    return fs::is_socket(path, ec) && path.filename().string().find("p2p") == std::string::npos;
}

std::string WifiBackendWpaSupplicant::control_directory() {
    for (const auto& base_path : wpa_socket_dirs()) {
        std::error_code ec;
        if (!fs::is_directory(base_path, ec) || ec)
            continue;

        for (const auto& entry : fs::directory_iterator(base_path, ec)) {
            if (ec)
                break;
            if (is_interface_ctrl_socket(entry.path()))
                return base_path;
        }
    }
    return {};
}

std::string WifiBackendWpaSupplicant::proc_root() {
    return wpa_proc_root();
}

bool WifiBackendWpaSupplicant::supplicant_accepting() {
    if (helix::wifi::detail::list_wpa_daemons(wpa_proc_root()).empty())
        return false;
    const std::string dir = control_directory();
    if (dir.empty())
        return false;
    std::error_code ec;
    for (const auto& entry : fs::directory_iterator(dir, ec)) {
        if (ec)
            break;
        if (is_interface_ctrl_socket(entry.path()) &&
            check_socket_permissions(entry.path().string()).success())
            return true;
    }
    return false;
}

WifiBackendWpaSupplicant::WifiBackendWpaSupplicant(int scan_watchdog_ms, int join_watchdog_ms,
                                                   int auth_fail_resolve_ms, int monitor_check_ms)
    : hv::EventLoopThread(nullptr), conn(nullptr),
      mon_conn(nullptr), // Initialize monitor connection
      scan_watchdog_ms_(scan_watchdog_ms), join_watchdog_ms_(join_watchdog_ms),
      auth_fail_resolve_ms_(auth_fail_resolve_ms), monitor_check_ms_(monitor_check_ms),
      dhcp_(std::make_unique<helix::wifi::DhcpClientKeeper>(
          helix::board::current_info().app_starts_wifi_dhcp, helix::wifi::system_dhcp_probes())) {
    spdlog::debug("[WifiBackend] Initialized (wpa_supplicant mode)");
}

WifiBackendWpaSupplicant::~WifiBackendWpaSupplicant() {
    spdlog::trace("[WifiBackend] Destructor called");

    // Signal the init thread to abort (it checks this flag between operations)
    shutdown_requested_ = true;

    // Join the async init worker (if any) so it can't call start() into us
    // while we're tearing down.
    if (async_init_thread_.joinable()) {
        async_init_thread_.join();
    }

    // Stop the event loop and join the thread BEFORE freeing resources.
    // This prevents the use-after-free race (GitHub issue #8) where
    // cleanup_wpa() frees conn/mon_conn while init_wpa() is still using them.
    hv::EventLoopThread::stop();
    hv::EventLoopThread::join();

    // The loop freed its hio_t handles, and closed their fds, on its way out;
    // mon_io_ points into that freed loop.
    mon_io_ = nullptr;

    // Thread is now fully stopped - safe to free resources
    cleanup_wpa();
}

WiFiError WifiBackendWpaSupplicant::start() {
    std::lock_guard<std::mutex> start_lock(start_mutex_);
    spdlog::debug("[WifiBackend] Starting wpa_supplicant backend...");
    shutdown_requested_ = false;

    WiFiError preflight_result = check_system_prerequisites();
    if (!preflight_result.success()) {
        // User-facing critical error - wpa_supplicant not running or no permissions
        // In silent mode (e.g., HomePanel signal probe), only log - don't show modals
        if (is_silent()) {
            spdlog::debug("[WifiBackend] Pre-flight failed (silent mode): {}",
                          preflight_result.technical_msg);
        } else if (preflight_result.result == WiFiResult::SERVICE_NOT_RUNNING) {
            // start() runs on the async init worker; the modal is main-thread only.
            helix::ui::queue_update("WifiBackend::service_not_running", []() {
                NOTIFY_ERROR_MODAL(
                    lv_tr("WiFi Service Not Running"), "{}",
                    lv_tr("wpa_supplicant is not running. WiFi features unavailable."));
            });
        } else if (preflight_result.result == WiFiResult::PERMISSION_DENIED) {
            helix::ui::queue_update(
                "WifiBackend::permission_denied",
                [detail = preflight_result.user_msg.empty() ? preflight_result.technical_msg
                                                            : preflight_result.user_msg]() {
                    NOTIFY_ERROR_MODAL(lv_tr("WiFi Permission Denied"), "{}", detail);
                });
        } else {
            LOG_ERROR_INTERNAL("Pre-flight check failed: {}", preflight_result.technical_msg);
        }
        return preflight_result;
    }

    if (event_loop_active()) {
        // Thread already running AND a prior init actually connected — nothing to do.
        // We gate on init_succeeded_ (not init_complete_): a *failed* prior init
        // also sets init_complete_, and keying off it here would early-return
        // success and silently skip the retry, leaving the backend permanently
        // dead after a transient first-boot failure (helixscreen#1036).
        if (init_complete_.load() && init_succeeded_.load()) {
            spdlog::debug("[WifiBackend] Already running and initialized");
            return WiFiErrorHelper::success();
        }
        // Thread running but not connected (after stop(), or a prior init failed)
        // — re-initialize the wpa connections.
        spdlog::info("[WifiBackend] (Re)initializing WiFi on existing event loop");
        init_complete_ = false;
        loop()->runInLoop(std::bind(&WifiBackendWpaSupplicant::init_wpa, this));
    } else {
        spdlog::debug("[WifiBackend] Starting event loop thread");
        init_complete_ = false;
        try {
            hv::EventLoopThread::start(true, [this]() -> int {
                helix::install_thread_altstack();
                WifiBackendWpaSupplicant::init_wpa();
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
            spdlog::error("[WifiBackend] Initialization timed out after 5 seconds");
            return WiFiError(WiFiResult::TIMEOUT, "Backend initialization timed out",
                             "WiFi system took too long to start");
        }
    }

    // init_complete_ fired, but that only means the attempt finished. If
    // init_wpa() bailed (socket not found, connect/attach failed) it dispatched
    // INIT_FAILED and left init_succeeded_ false. Report that honestly so
    // set_enabled() surfaces the failure and start_async() fires INIT_FAILED
    // (not READY) — and so the next start() retries instead of short-circuiting.
    if (!init_succeeded_.load()) {
        return WiFiErrorHelper::connection_failed(
            "wpa_supplicant init did not complete (no live control connection)");
    }

    spdlog::info("[WifiBackend] Backend initialized successfully");
    {
        const auto iface = resolved_interface();
        const std::string conf_path = (iface && !iface->conf_path.empty())
                                          ? iface->conf_path
                                          : detect_wpa_conf_path_from_proc();
        helix::wifi::remember_persistent_target(conf_path);
    }
    return WiFiErrorHelper::success();
}

void WifiBackendWpaSupplicant::start_async() {
    // Non-blocking variant: run start() on a worker thread. Fire READY on
    // success or INIT_FAILED on failure so callers can react without
    // blocking on socket discovery / event-loop startup.
    bool expected = false;
    if (!async_init_in_progress_.compare_exchange_strong(expected, true)) {
        spdlog::debug("[WifiBackend] wpa: start_async already in progress");
        return;
    }
    // Already connected — replay READY for late subscribers. A *failed* prior
    // init also sets init_complete_, so we additionally require init_succeeded_;
    // otherwise we'd falsely report READY and never retry (helixscreen#1036).
    if (init_complete_.load() && init_succeeded_.load()) {
        async_init_in_progress_ = false;
        dispatch_event("READY", "");
        return;
    }

    if (async_init_thread_.joinable()) {
        async_init_thread_.join();
    }

    // Wrap — EAGAIN under thread exhaustion throws std::system_error ([L083]).
    try {
        async_init_thread_ = helix::make_thread([this]() {
            WiFiError result = start();
            bool ran_init = init_complete_.load();
            async_init_in_progress_ = false;
            if (result.success()) {
                dispatch_event("READY", "");
            } else if (!ran_init) {
                // start() failed before init_wpa() ran (preflight / thread spawn),
                // so no INIT_FAILED was dispatched there — emit it here. When
                // init_wpa() did run and fail it already dispatched INIT_FAILED;
                // re-dispatching would double-notify the manager.
                dispatch_event("INIT_FAILED", result.technical_msg);
            }
        });
    } catch (const std::system_error& e) {
        spdlog::error("[WifiBackend wpa] Failed to spawn init thread: {}", e.what());
        async_init_in_progress_ = false;
        dispatch_event("INIT_FAILED", "system busy");
    }
}

void WifiBackendWpaSupplicant::stop() {
    // Join any outstanding async init worker before teardown so it can't
    // race with cleanup_wpa() running on the event loop thread.
    if (async_init_thread_.joinable()) {
        async_init_thread_.join();
    }

    // NOTE: We intentionally do NOT stop the EventLoopThread here.
    // libhv's EventLoopThread doesn't support restart after stop(), so we keep
    // the thread running and just cleanup wpa connections. This allows set_enabled()
    // toggle to work reliably.

    if (!init_complete_.load()) {
        spdlog::trace("[WifiBackend] Already stopped (init not complete)");
        return;
    }

    spdlog::info("[WifiBackend] Disabling WiFi backend (keeping event loop alive)");
    end_join_by_user();

    // Reset init state so is_running() returns false and start() can re-init.
    // Clear init_succeeded_ too — the control connections are about to be torn
    // down, so the backend is no longer "up".
    init_succeeded_ = false;
    init_complete_ = false;

    // THREAD SAFETY: cleanup_wpa() manipulates libhv I/O handles (hio_read_stop,
    // hio_close) which MUST run on the event loop thread. Schedule via runInLoop()
    // with synchronization to ensure cleanup completes before stop() returns.
    //
    // The promise is held in a shared_ptr captured BY VALUE into the lambda. This
    // closes a use-after-free race where stop()'s
    // 2s wait_for times out — typically because the event loop is still inside a
    // prior init_wpa() blocked on the ATTACH request for 5+ seconds — and the local
    // promise is destroyed before the queued cleanup lambda runs. The lambda would
    // then call set_value() on freed memory and crash in
    // std::__future_base::_State_baseV2::_M_do_set with PC=0. The shared_ptr keeps
    // the promise alive until the lambda releases its copy, regardless of whether
    // stop() has already returned.
    if (event_loop_active() && loop()) {
        auto cleanup_done = std::make_shared<std::promise<void>>();
        std::future<void> cleanup_future = cleanup_done->get_future();

        loop()->runInLoop([this, cleanup_done]() {
            cleanup_wpa();
            cleanup_done->set_value();
        });

        // Wait for cleanup to complete (with timeout to prevent deadlock). On
        // timeout the promise stays valid — the captured shared_ptr keeps it
        // alive until the deferred cleanup_wpa() eventually runs.
        if (cleanup_future.wait_for(std::chrono::seconds(2)) == std::future_status::timeout) {
            spdlog::warn("[WifiBackend] Cleanup timed out after 2 seconds");
        }
    } else {
        // Event loop not running - cleanup directly (safe since no I/O callbacks can fire)
        cleanup_wpa();
    }

    spdlog::debug("[WifiBackend] WiFi backend disabled");
}

// System Validation and Permission Checking

WiFiError WifiBackendWpaSupplicant::check_system_prerequisites() {
    spdlog::debug("[WifiBackend] Performing system prerequisites check");

    WiFiError hw_result = check_wifi_hardware();
    if (!hw_result.success()) {
        return hw_result;
    }

    std::vector<std::string> socket_paths = wpa_socket_dirs();
    bool socket_found = false;
    std::string accessible_socket;
    std::string unreadable_dir;

    for (const auto& base_path : socket_paths) {
        if (fs::exists(base_path) && fs::is_directory(base_path)) {
            spdlog::debug("[WifiBackend] Found wpa_supplicant directory: {}", base_path);

            // Look for interface sockets (use error_code overload to handle permission denied)
            std::error_code ec;
            for (const auto& entry : fs::directory_iterator(base_path, ec)) {
                if (ec) {
                    spdlog::debug("[WifiBackend] Cannot iterate {}: {}", base_path, ec.message());
                    break;
                }
                if (fs::is_socket(entry.path())) {
                    std::string socket_path = entry.path().string();

                    if (is_interface_ctrl_socket(entry.path())) {
                        socket_found = true;
                        spdlog::debug("[WifiBackend] Found wpa_supplicant socket: {}", socket_path);

                        WiFiError perm_result = check_socket_permissions(socket_path);
                        if (perm_result.success()) {
                            accessible_socket = socket_path;
                            break;
                        } else {
                            LOG_WARN_INTERNAL("Socket {} permission check failed: {}", socket_path,
                                              perm_result.technical_msg);
                        }
                    }
                }
            }
            if (ec && !socket_found) {
                spdlog::debug("[WifiBackend] Cannot list {}: {}", base_path, ec.message());
                if (ec == std::errc::permission_denied && unreadable_dir.empty())
                    unreadable_dir = base_path;
            }
            if (!accessible_socket.empty())
                break;
        }
    }

    if (!socket_found && !unreadable_dir.empty()) {
        return WiFiErrorHelper::permission_denied("Cannot list wpa_supplicant control directory " +
                                                  unreadable_dir +
                                                  " - check user permissions (netdev group)");
    }

    if (!socket_found) {
        return WiFiErrorHelper::service_not_running("wpa_supplicant (no control sockets found)");
    }

    if (accessible_socket.empty()) {
        return WiFiErrorHelper::permission_denied("Found wpa_supplicant sockets but cannot access "
                                                  "them - check user permissions (netdev group)");
    }

    spdlog::debug("[WifiBackend] System prerequisites check passed - accessible socket: {}",
                  accessible_socket);
    return WiFiErrorHelper::success();
}

WiFiError WifiBackendWpaSupplicant::check_socket_permissions(const std::string& socket_path) {
    spdlog::trace("[WifiBackend] Checking permissions for socket: {}", socket_path);

    // Try to open a test connection (use wpa_ctrl_open2 to avoid PrivateTmp issues)
    const char* cli_dir = resolve_wpa_client_dir();
    struct wpa_ctrl* test_ctrl = wpa_ctrl_open2(socket_path.c_str(), cli_dir);
    if (!test_ctrl) {
        int err = errno;
        std::string error_detail = "wpa_ctrl_open failed: " + std::string(strerror(err));

        if (err == EACCES || err == EPERM) {
            return WiFiErrorHelper::permission_denied(error_detail +
                                                      " (try adding user to netdev group)");
        } else if (err == ENOENT) {
            return WiFiErrorHelper::service_not_running("wpa_supplicant socket not found");
        } else if (err == ECONNREFUSED) {
            return WiFiErrorHelper::service_not_running("wpa_supplicant daemon not responding");
        } else {
            return WiFiErrorHelper::connection_failed(error_detail);
        }
    }

    // Test connection successful - close it immediately
    wpa_ctrl_close(test_ctrl);
    spdlog::debug("[WifiBackend] Socket permission check passed: {}", socket_path);
    return WiFiErrorHelper::success();
}

WiFiError WifiBackendWpaSupplicant::check_wifi_hardware() {
    spdlog::trace("[WifiBackend] Checking WiFi hardware availability");

    // Check for common WiFi interface patterns in /sys/class/net
    //
    // Collect them all rather than breaking on the first hit. directory_iterator
    // order is filesystem order, so on a two-adapter device logging only the
    // first hit names whichever adapter the kernel hands back first (wlan1 on
    // an AD5X that manages wlan0), which reads as a mismatch that is not one. The managed
    // interface is resolve_and_store_interface()'s call; this check only decides
    // whether any wireless hardware exists at all.
    std::vector<std::string> wifi_ifaces;

    try {
        // Test seam mirroring HELIX_WPA_SOCKET_DIR: the fake-supplicant tests
        // pin this to a hermetic tree, because CI runners have no wlan-named
        // interface in the real /sys/class/net.
        const char* net_sysfs = std::getenv("HELIX_WPA_NET_SYSFS");
        const std::string net_path = (net_sysfs != nullptr && net_sysfs[0] != '\0')
                                         ? std::string(net_sysfs)
                                         : "/sys/class/net";
        if (fs::exists(net_path)) {
            for (const auto& entry : fs::directory_iterator(net_path)) {
                std::string iface = entry.path().filename().string();

                if (iface.find("wlan") == 0 || iface.find("wlp") == 0 || iface.find("wlx") == 0 ||
                    iface.find("wifi") == 0) {
                    // Verify it's a wireless interface by checking for wireless directory
                    std::string wireless_path = entry.path().string() + "/wireless";
                    if (fs::exists(wireless_path))
                        wifi_ifaces.push_back(iface);
                }
            }
        }
    } catch (const fs::filesystem_error& e) {
        LOG_WARN_INTERNAL("Error checking WiFi interfaces: {}", e.what());
        // Don't fail entirely - this might be a permission issue or unusual system
    }

    if (wifi_ifaces.empty()) {
        return WiFiErrorHelper::hardware_not_available();
    }

    std::sort(wifi_ifaces.begin(), wifi_ifaces.end());
    const std::string interface_name = wifi_ifaces.front();
    // Manual join — fmt::join needs fmt/ranges.h, which spdlog's bundled copy
    // does not put on the include path here (see gcode_parser.cpp:777).
    std::string iface_list;
    for (const auto& n : wifi_ifaces)
        iface_list += (iface_list.empty() ? "" : ", ") + n;
    spdlog::debug("[WifiBackend] WiFi-capable interface(s) present: {}", iface_list);

    try {
        const std::string rfkill_path = "/sys/class/rfkill";
        if (fs::exists(rfkill_path)) {
            for (const auto& entry : fs::directory_iterator(rfkill_path)) {
                std::string type_file = entry.path().string() + "/type";
                if (fs::exists(type_file)) {
                    std::ifstream type_stream(type_file);
                    std::string type;
                    if (type_stream >> type && type == "wlan") {
                        // A HARD block is a physical switch — we genuinely
                        // cannot clear it from software, so it stays fatal.
                        std::string hard_file = entry.path().string() + "/hard";
                        if (fs::exists(hard_file)) {
                            std::ifstream hard_stream(hard_file);
                            int hard_blocked;
                            if (hard_stream >> hard_blocked && hard_blocked == 1) {
                                return WiFiErrorHelper::rf_kill_blocked();
                            }
                        }

                        // A SOFT block is state OUR OWN application can set
                        // (set_radio_enabled(false)) — treating it as a fatal
                        // preflight failure means init_wpa() never runs, READY
                        // never fires, and set_radio_enabled(true) is never
                        // reachable to clear it: a permanent self-inflicted
                        // lockout that even survives a reboot, since
                        // systemd-rfkill.service persists and restores the
                        // soft block. Demote to a warning and let startup
                        // proceed so the normal unblock paths can run.
                        std::string soft_file = entry.path().string() + "/soft";
                        if (fs::exists(soft_file)) {
                            std::ifstream soft_stream(soft_file);
                            int soft_blocked;
                            if (soft_stream >> soft_blocked && soft_blocked == 1) {
                                spdlog::warn(
                                    "[WifiBackend] WiFi radio is soft rfkill-blocked ({}) — "
                                    "starting anyway so it can be cleared via set_radio_enabled",
                                    soft_file);
                            }
                        }
                        break;
                    }
                }
            }
        }
    } catch (const fs::filesystem_error& e) {
        LOG_WARN_INTERNAL("Error checking RF-kill status: {}", e.what());
        // Continue - RF-kill check is nice-to-have
    }

    spdlog::debug("[WifiBackend] WiFi hardware check passed - interface: {}", interface_name);
    return WiFiErrorHelper::success();
}

// wpa_supplicant Communication

void WifiBackendWpaSupplicant::init_wpa() {
    spdlog::trace("[WifiBackend] init_wpa() called in event loop thread");

    // Clear the success flag up front; only the fully-connected tail below sets
    // it true. Every early-return failure path therefore leaves it false.
    init_succeeded_ = false;

    // Socket discovery: Try common paths
    std::string wpa_socket;
    bool socket_found = false;

    // Try common wpa_supplicant socket paths (plus override / auto-detected / vendor)
    // Use error_code overload to handle permission denied gracefully (non-root users)
    std::vector<std::string> socket_dirs = wpa_socket_dirs();
    for (const auto& base_path : socket_dirs) {
        if (socket_found)
            break;
        if (!fs::exists(base_path) || !fs::is_directory(base_path))
            continue;

        spdlog::debug("[WifiBackend] Searching for wpa_supplicant socket in {}", base_path);

        std::error_code ec;
        for (const auto& entry : fs::directory_iterator(base_path, ec)) {
            if (ec) {
                spdlog::debug("[WifiBackend] Cannot iterate {}: {}", base_path, ec.message());
                break;
            }
            if (fs::is_socket(entry.path())) {
                std::string socket_path = entry.path().string();

                // Filter out P2P sockets (e.g., p2p-dev-wlan0)
                if (is_interface_ctrl_socket(entry.path())) {
                    wpa_socket = socket_path;
                    socket_found = true;
                    spdlog::debug("[WifiBackend] Found wpa_supplicant socket: {}", wpa_socket);
                    break;
                }
            }
        }
    }

    auto signal_init_complete = [this]() {
        init_complete_ = true;
        init_cv_.notify_all();
    };

    if (!socket_found) {
        LOG_ERROR_INTERNAL(
            "Could not find wpa_supplicant socket in any known location "
            "(/run, /var/run, /etc/wifi/wpa_supplicant/sockets, $HELIX_WPA_SOCKET_DIR)");
        LOG_ERROR_INTERNAL("Is wpa_supplicant daemon running? Override its control dir "
                           "with HELIX_WPA_SOCKET_DIR if it uses a non-standard path.");
        dispatch_event("INIT_FAILED", "wpa_supplicant socket not found");
        signal_init_complete();
        return;
    }

    // Check for shutdown before opening connections
    if (shutdown_requested_.load()) {
        spdlog::debug("[WifiBackend] Shutdown requested during init, aborting");
        signal_init_complete();
        return;
    }

    // Use wpa_ctrl_open2() so the client reply socket is created outside
    // systemd's PrivateTmp namespace (wpa_supplicant must be able to sendto()
    // the reply address).  Falls back to default /tmp for non-systemd runs.
    const char* cli_dir = resolve_wpa_client_dir();
    if (cli_dir) {
        spdlog::debug("[WifiBackend] Using client socket dir: {}", cli_dir);
    }

    bool ctrl_open = false;
    {
        std::lock_guard<std::mutex> lock(cmd_mutex_);
        if (conn == nullptr) {
            conn = wpa_ctrl_open2(wpa_socket.c_str(), cli_dir);
            if (conn != nullptr) {
                spdlog::debug("[WifiBackend] Opened control connection");
                ctrl_identity_ = socket_identity(wpa_socket);
            }
        }
        ctrl_open = conn != nullptr;
        ctrl_socket_path_ = wpa_socket;
        ctrl_client_dir_ = cli_dir ? cli_dir : "";
    }
    if (!ctrl_open) {
        LOG_ERROR_INTERNAL("Failed to open control connection to {}", wpa_socket);
        dispatch_event("INIT_FAILED", "Failed to connect to wpa_supplicant");
        signal_init_complete();
        return;
    }

    // Check for shutdown before opening monitor connection
    if (shutdown_requested_.load()) {
        spdlog::debug("[WifiBackend] Shutdown requested during init, aborting");
        signal_init_complete();
        return;
    }

    std::string attach_failure;
    switch (
        attach_monitor(wpa_socket, cli_dir, helix::wifi::kWpaCtrlReplyTimeoutMs, attach_failure)) {
    case MonitorAttach::Attached:
        break;
    case MonitorAttach::Aborted:
        spdlog::debug("[WifiBackend] Shutdown requested before attach, aborting");
        signal_init_complete();
        return;
    case MonitorAttach::Failed:
        LOG_ERROR_INTERNAL("{} ({})", attach_failure, wpa_socket);
        dispatch_event("INIT_FAILED", attach_failure);
        signal_init_complete();
        return;
    }

    monitor_lost_ = false;
    note_monitor_epoch();
    if (monitor_timer_ != kNoTimer)
        loop()->killTimer(monitor_timer_);
    monitor_timer_ =
        loop()->setInterval(monitor_check_ms_, [this](hv::TimerID) { check_monitor(); });

    sync_with_daemon();

    // Reached only with live control + monitor connections registered — the
    // backend is genuinely up. This is the one place init_succeeded_ goes true.
    init_succeeded_ = true;

    spdlog::debug("[WifiBackend] wpa_supplicant backend initialized successfully");
    signal_init_complete();
}

void WifiBackendWpaSupplicant::sync_with_daemon() {
    resolve_and_store_interface();
    resolve_5ghz_support();
    reconcile_saved_networks();
}

WifiBackendWpaSupplicant::MonitorAttach
WifiBackendWpaSupplicant::attach_monitor(const std::string& socket_path, const char* cli_dir,
                                         int attach_timeout_ms, std::string& why) {
    mon_conn = wpa_ctrl_open2(socket_path.c_str(), cli_dir);
    if (mon_conn == nullptr) {
        why = "Failed to connect to wpa_supplicant monitor";
        return MonitorAttach::Failed;
    }

    // Check for shutdown before the potentially blocking ATTACH request.
    // The ATTACH request can block for seconds when wpa_supplicant is
    // unresponsive, and the destructor may be waiting.
    if (shutdown_requested_.load()) {
        wpa_ctrl_close(mon_conn);
        mon_conn = nullptr;
        return MonitorAttach::Aborted;
    }

    if (helix::wifi::wpa_ctrl_fd_attach(wpa_ctrl_get_fd(mon_conn), true, attach_timeout_ms) != 0) {
        why = "Failed to attach to wpa_supplicant events";
        wpa_ctrl_close(mon_conn);
        mon_conn = nullptr; // Clear member to avoid double-close
        return MonitorAttach::Failed;
    }
    spdlog::debug("[WifiBackend] Attached to wpa_supplicant event stream");

    int monfd = wpa_ctrl_get_fd(mon_conn);
    if (monfd < 0) {
        why = "Failed to initialize wpa_supplicant communication";
        wpa_ctrl_close(mon_conn);
        mon_conn = nullptr; // Clear member to avoid double-close
        return MonitorAttach::Failed;
    }
    spdlog::trace("[WifiBackend] Monitor socket fd: {}", monfd);

    // Register a duplicate of the monitor socket with libhv. Both sides close
    // the fd they hold - libhv in hio_close() and in hloop_free() when the loop
    // ends, wpa_ctrl in wpa_ctrl_close() - so one shared fd would be closed
    // twice, and the second close can land on a descriptor another thread has
    // just been handed. dup() rather than fcntl(F_DUPFD) because the sanitizers
    // intercept it, so their fd tables stay accurate.
    mon_io_ = nullptr;
    int io_fd = ::dup(monfd);
    if (io_fd >= 0) {
        ::fcntl(io_fd, F_SETFD, FD_CLOEXEC);
        mon_io_ = hio_get(loop()->loop(), io_fd);
    }
    if (mon_io_ == nullptr) {
        why = "Failed to initialize WiFi event handling";
        if (io_fd >= 0) {
            ::close(io_fd);
        }
        wpa_ctrl_close(mon_conn);
        mon_conn = nullptr;
        return MonitorAttach::Failed;
    }

    hio_set_context(mon_io_, this); // Store 'this' pointer for static callback
    hio_setcb_read(mon_io_, WifiBackendWpaSupplicant::_handle_wpa_events); // Static trampoline
    hio_read_start(mon_io_); // Start monitoring socket for events
    return MonitorAttach::Attached;
}

void WifiBackendWpaSupplicant::close_monitor(bool detach) {
    // Stop libhv I/O monitoring first, so no read callback fires during the
    // teardown below. This closes libhv's duplicate of the monitor socket; the
    // monitor connection's own fd stays open for the DETACH.
    if (mon_io_) {
        spdlog::trace("[WifiBackend] Stopping libhv I/O monitoring");
        hio_read_stop(mon_io_);
        hio_close(mon_io_);
        mon_io_ = nullptr;
    }

    if (mon_conn) {
        if (detach) {
            spdlog::trace("[WifiBackend] Detaching from wpa_supplicant events");
            helix::wifi::wpa_ctrl_fd_attach(wpa_ctrl_get_fd(mon_conn), false);
        }
        wpa_ctrl_close(mon_conn);
        mon_conn = nullptr;
    }
}

/// How long a reattach waits for the daemon's ATTACH reply. It blocks the loop
/// thread, and a daemon that just came back answers at once.
static constexpr int kMonitorReattachTimeoutMs = 2000;

void WifiBackendWpaSupplicant::request_monitor_check() {
    if (!init_succeeded_.load() || shutdown_requested_.load() || !event_loop_active() || !loop())
        return;
    if (monitor_check_queued_.exchange(true))
        return;
    // Queued, never run inline: callers hold cmd_mutex_ or sit inside the
    // monitor's own read callback.
    loop()->queueInLoop([this]() { check_monitor(); });
}

void WifiBackendWpaSupplicant::note_monitor_epoch() {
    std::lock_guard<std::mutex> lock(cmd_mutex_);
    monitor_epoch_ = ctrl_epoch_;
}

void WifiBackendWpaSupplicant::on_supplicant_lost(const char* why) {
    if (!monitor_lost_) {
        LOG_WARN_INTERNAL("wpa_supplicant {}; reattaching to its events when it is back", why);
    }
    monitor_lost_ = true;

    // The join's network ids belong to the daemon that is gone, and a new one
    // numbers its networks afresh: finishing the join would edit whichever
    // entries now carry those ids. Fail it, and leave the entries to
    // reconcile_saved_networks() once a daemon is back. A join started through
    // a control connection that already reached the new daemon is that
    // daemon's, and goes on.
    std::optional<PendingJoin> join;
    {
        std::lock_guard<std::mutex> lock(join_mutex_);
        if (pending_join_ && pending_join_->epoch <= monitor_epoch_) {
            join = std::move(pending_join_);
            pending_join_.reset();
        }
    }
    if (join) {
        if (join_watchdog_timer_ != kNoTimer) {
            loop()->killTimer(join_watchdog_timer_);
            join_watchdog_timer_ = kNoTimer;
        }
        spdlog::info("[WifiBackend] The join in flight ended with wpa_supplicant");
        // Keys of earlier joins that proved themselves and left their save to
        // this one. No daemon is left to SAVE_CONFIG them: HelixScreen's store
        // keeps them, and reconcile_saved_networks() hands them to the next.
        for (const auto& cred : join->carried) {
            helix::wifi::store::save({cred.ssid, cred.password});
        }
        dispatch_event("CONNECT_FAILED",
                       helix::wifi::wifi_connect_failed_event_data(WiFiResult::CONNECTION_FAILED,
                                                                   "WiFi service stopped"));
    }
}

void WifiBackendWpaSupplicant::check_monitor() {
    monitor_check_queued_ = false;
    if (!init_succeeded_.load() || shutdown_requested_.load())
        return;

    if (!monitor_lost_) {
        // The PONG comes back as an ordinary datagram on the monitor and is
        // ignored there. Only the send matters: a socket whose daemon exited
        // refuses it at once.
        if (mon_conn && (::send(wpa_ctrl_get_fd(mon_conn), "PING", 4, MSG_DONTWAIT) >= 0 ||
                         !helix::wifi::detail::ctrl_peer_gone(errno)))
            return;
        on_supplicant_lost("is gone");
    }
    // A lost monitor is closed here, never where it was found lost: that can
    // be its own read callback.
    close_monitor(/*detach=*/false);

    std::string socket_path;
    std::string cli_dir;
    {
        std::lock_guard<std::mutex> lock(cmd_mutex_);
        socket_path = ctrl_socket_path_;
        cli_dir = ctrl_client_dir_;
    }
    std::string why;
    if (socket_path.empty() ||
        attach_monitor(socket_path, cli_dir.empty() ? nullptr : cli_dir.c_str(),
                       kMonitorReattachTimeoutMs, why) != MonitorAttach::Attached) {
        spdlog::debug("[WifiBackend] wpa_supplicant not back yet: {}", why);
        return;
    }
    // stop() or the destructor arrived during the ATTACH. Their cleanup runs
    // after this on the loop and closes what was just opened.
    if (!init_succeeded_.load() || shutdown_requested_.load())
        return;
    monitor_lost_ = false;
    spdlog::info("[WifiBackend] Reattached to wpa_supplicant events");

    // Everything the daemon announced while we were away is lost, and it is a
    // fresh process: catch up the way a start does, then report the link as
    // it stands now.
    sync_with_daemon();
    // sync's commands have taken the control connection to this daemon.
    note_monitor_epoch();
    const std::string status = send_command("STATUS");
    if (status.empty())
        return;
    if (helix::wifi::detail::status_joined_ssid(status).empty()) {
        std::string event = "<3>CTRL-EVENT-DISCONNECTED";
        handle_wpa_events(event.data(), static_cast<int>(event.size()));
        return;
    }
    report_connected();
    // Being on some network proves nothing about the join in flight: the
    // daemon may have rejoined a saved one. Only the joined network's own id
    // finishes the join; without one, the join waits for its own event.
    const std::string joined_id = helix::wifi::detail::status_joined_network_id(status);
    if (!joined_id.empty()) {
        on_connected_event("[id=" + joined_id + "]");
    }
}

namespace helix::wifi_backend_wpa_supplicant_detail {
// Why we can or cannot see the wpa config, in one log-safe line: ownership and
// mode versus our own ids, which is what separates "vendor path is root-only and
// we dropped privileges" from "the path does not resolve in our mount namespace"
// from "the file is genuinely absent". A SAVE_CONFIG that replies OK while our
// re-read finds nothing is indistinguishable between those three, and the
// distinction decides the fix. No SSIDs or PSKs — only metadata.
std::string describe_conf_access(const std::string& path) {
    if (path.empty())
        return "path=<unresolved>";

    struct stat st {};
    if (::stat(path.c_str(), &st) != 0) {
        return fmt::format("stat failed: {} (euid={})", std::strerror(errno), ::geteuid());
    }
    const bool can_read = ::access(path.c_str(), R_OK) == 0;
    const bool can_write = ::access(path.c_str(), W_OK) == 0;
    return fmt::format("size={} mode={:04o} uid={} gid={} euid={} egid={} r={} w={}",
                       static_cast<long long>(st.st_size), st.st_mode & 07777, st.st_uid, st.st_gid,
                       ::geteuid(), ::getegid(), can_read, can_write);
}
} // namespace helix::wifi_backend_wpa_supplicant_detail

void WifiBackendWpaSupplicant::resolve_and_store_interface() {
    helix::wifi::Roots roots;
    roots.sys = wpa_sys_root();
    roots.proc = wpa_proc_root();
    roots.ctrl = control_directory();

    if (roots.ctrl.empty()) {
        spdlog::warn(
            "[WifiBackend] Interface resolution: no wpa_supplicant control directory found");
        std::lock_guard<std::mutex> lock(iface_mutex_);
        iface_.reset();
        return;
    }

    // Each candidate gets its OWN short-lived wpa_ctrl handle, opened, probed
    // with STATUS and closed here. This deliberately does NOT touch `conn` —
    // conn stays attached to whichever socket init_wpa() already picked, and
    // resolution needs to probe the OTHER candidates too. Reusing conn would
    // make every candidate report conn's own status and silently defeat the
    // resolver.
    const char* cli_dir = resolve_wpa_client_dir();
    helix::wifi::StatusProbe probe = [cli_dir](const std::string& socket_path) -> std::string {
        struct wpa_ctrl* probe_conn = wpa_ctrl_open2(socket_path.c_str(), cli_dir);
        if (probe_conn == nullptr)
            return {};

        char resp[4096];
        size_t len = sizeof(resp) - 1;
        const std::string cmd = "STATUS";
        int result = helix::wifi::wpa_ctrl_fd_request(wpa_ctrl_get_fd(probe_conn), cmd.c_str(),
                                                      cmd.length(), resp, &len);
        wpa_ctrl_close(probe_conn);

        if (result != 0 || len >= sizeof(resp))
            return {};
        resp[len] = '\0';
        return std::string(resp, len);
    };

    auto resolved = helix::wifi::resolve_interface(roots, probe);

    {
        std::lock_guard<std::mutex> lock(iface_mutex_);
        iface_ = resolved;
    }

    // Seed radio_enabled_ from the actual hardware state. The atomic
    // defaults to true, so without a real rfkill read a radio already
    // soft-blocked at process start (the block survives a reboot; see
    // check_wifi_hardware()) would show the UI toggle ON over a radio that
    // cannot associate. No rfkill node at all means there is nothing to
    // query; default to enabled rather than reporting a false "off".
    {
        bool hw_radio_enabled = true;
        if (resolved && !resolved->rfkill_node.empty()) {
            hw_radio_enabled = !read_rfkill_soft_blocked(resolved->rfkill_node).value_or(false);
        }
        radio_enabled_ = hw_radio_enabled;
        spdlog::debug("[WifiBackend] radio_enabled_ seeded from hardware: {}", hw_radio_enabled);
    }

    // Debug bundles carry no process list, so log enough for a bundle to show
    // whether a second wpa_supplicant was the reason SAVE_CONFIG "failed".
    // Interface names and paths are not secrets; SSIDs and PSKs never appear.
    for (const auto& d : helix::wifi::detail::list_wpa_daemons(roots.proc)) {
        spdlog::debug("[WifiBackend] wpa_supplicant pid={} -i='{}' -c='{}'", d.pid, d.iface,
                      d.conf_path);
    }
    if (resolved) {
        // describe_conf_access() supersedes the bare writable= flag: on the
        // reporter's AD5X that flag was false while SAVE_CONFIG replied OK, and
        // "not writable by us" and "wpa cannot write it either" are different
        // claims that the flag alone cannot separate.
        spdlog::info("[WifiBackend] Managing {} via {} (conf='{}' [{}], rfkill='{}')",
                     resolved->netdev, resolved->ctrl_socket, resolved->conf_path,
                     describe_conf_access(resolved->conf_path),
                     resolved->rfkill_node.empty() ? "none" : resolved->rfkill_node);
    } else {
        spdlog::warn("[WifiBackend] Interface resolution inconclusive — using legacy detection");
    }
}

std::optional<helix::wifi::WifiInterface> WifiBackendWpaSupplicant::resolved_interface() const {
    std::lock_guard<std::mutex> lock(iface_mutex_);
    return iface_;
}

void WifiBackendWpaSupplicant::cleanup_wpa() {
    // A scan outstanding at teardown dies with the connections: clear the
    // obligation's internal state (so a start() reuse begins clean) but
    // dispatch nothing — the manager resolves its scheduler when IT stops the
    // backend (WifiBackend::trigger_scan's contract, prestonbrown/helixscreen
    // #1405). This runs on the loop thread from stop()'s scheduled cleanup,
    // or after the loop's death from the destructor (resolve_scan guards the
    // killTimer for that path).
    resolve_scan();
    // A join in flight dies with the connections too: its unproven entry goes
    // while the control connection still stands, and the next start()
    // re-enables what it left disabled (reconcile_saved_networks()).
    if (const auto join = take_pending_join(); join && conn) {
        IdScope ids(*this, join->epoch);
        if (join->added) {
            send_command("REMOVE_NETWORK " + join->id);
        }
        // Left disabled, the others would read as radio-off at the next
        // start, and nothing would re-enable them.
        if (radio_enabled_.load()) {
            send_command("ENABLE_NETWORK all");
        }
        persist_carried(*join);
    }
    for (hv::TimerID* timer : {&join_watchdog_timer_, &monitor_timer_}) {
        if (*timer != kNoTimer) {
            if (event_loop_active() && loop()) {
                loop()->killTimer(*timer);
            }
            *timer = kNoTimer;
        }
    }
    monitor_lost_ = false;

    spdlog::trace("[WifiBackend] Cleaning up wpa_supplicant connections");
    close_monitor(/*detach=*/true);

    // Close control connection (under lock to avoid closing while send_command is using it)
    {
        std::lock_guard<std::mutex> lock(cmd_mutex_);
        if (conn) {
            spdlog::trace("[WifiBackend] Closing wpa_supplicant control connection");
            wpa_ctrl_close(conn);
            conn = nullptr;
        }
    }

    spdlog::debug("[WifiBackend] wpa_supplicant connections cleaned up");
}

std::string WifiBackendWpaSupplicant::map_event_to_callback(const std::string& event) {
    // Map wpa_supplicant events to registered callback names
    // Only actionable events are mapped; informational events return empty string

    if (event.find("CTRL-EVENT-SCAN-RESULTS") != std::string::npos) {
        return "SCAN_COMPLETE";
    }
    if (event.find("CTRL-EVENT-CONNECTED") != std::string::npos) {
        return "CONNECTED";
    }
    if (event.find("CTRL-EVENT-DISCONNECTED") != std::string::npos) {
        return "DISCONNECTED";
    }
    if (event.find("CTRL-EVENT-REGDOM-CHANGE") != std::string::npos) {
        return "REGDOM_CHANGE";
    }
    // Auth failures can come in multiple forms
    if (event.find("CTRL-EVENT-SSID-TEMP-DISABLED") != std::string::npos &&
        event.find("WRONG_KEY") != std::string::npos) {
        return "AUTH_FAILED";
    }
    if (event.find("CTRL-EVENT-AUTH-REJECT") != std::string::npos) {
        return "AUTH_FAILED";
    }

    // Informational events - no callback needed
    // SCAN-STARTED, BSS-ADDED, BSS-REMOVED, REGDOM-BEACON-HINT, SIGNAL-CHANGE, etc.
    return "";
}

void WifiBackendWpaSupplicant::handle_wpa_events(void* data, int len) {
    if (data == nullptr || len <= 0) {
        LOG_WARN_INTERNAL("Received empty event");
        return;
    }

    std::string event = std::string(static_cast<char*>(data), len);

    spdlog::trace("[WifiBackend] Event received: {}", helix::redact::names_in_text(event));

    if (event.find("CTRL-EVENT-TERMINATING") != std::string::npos) {
        // The daemon is exiting; its socket goes with it. Handled here, on
        // the monitor that read it: nothing is queued that could later land
        // on a monitor attached after this one.
        if (init_succeeded_.load() && !monitor_lost_)
            on_supplicant_lost("is exiting");
        return;
    }

    // Determine which callback (if any) should receive this event
    std::string callback_name = map_event_to_callback(event);

    if (callback_name.empty()) {
        // Informational event - no callback needed
        spdlog::trace("[WifiBackend] Ignoring informational event (no matching callback)");
        return;
    }

    if (callback_name == "DISCONNECTED") {
        link_joined_ = false;
        dhcp_->on_link_lost();
    }

    if (callback_name == "SCAN_COMPLETE") {
        // The scan obligation's normal resolution: the real event arrived, so
        // the watchdog is no longer owed (#1407). This runs on the loop
        // thread (the monitor connection's read callback), the watchdog's
        // home turf.
        resolve_scan();
    }

    if (callback_name == "CONNECTED") {
        report_connected();
        on_connected_event(event);
        return;
    }

    dispatch_event(callback_name, event);

    if (callback_name == "AUTH_FAILED") {
        on_auth_failed_event(event);
    }
}

void WifiBackendWpaSupplicant::report_connected() {
    link_joined_ = true;
    check_dhcp_after_join();
    // The manager matches a join to the network that answered it.
    const std::string ssid = helix::wifi::detail::status_joined_ssid(send_command("STATUS"));
    dispatch_event("CONNECTED",
                   ssid.empty() ? std::string() : helix::wifi::wifi_connected_event_data(ssid));
}

void WifiBackendWpaSupplicant::_handle_wpa_events(hio_t* io, void* data, int readbyte) {
    // Static trampoline: Extract instance pointer and forward to member function
    WifiBackendWpaSupplicant* instance = static_cast<WifiBackendWpaSupplicant*>(hio_context(io));
    if (instance) {
        instance->handle_wpa_events(data, readbyte);
    } else {
        LOG_ERROR_INTERNAL("Static callback invoked with NULL context");
    }
}

/// Upper bound on stale datagrams discarded before one request. wpa_supplicant
/// owes at most one reply per timed-out request, so a handful covers any real
/// backlog; the bound keeps a misbehaving peer from holding the command lock.
static constexpr int kMaxStaleReplies = 16;

// Helper function to sanitize commands for logging (remove passwords)
static std::string sanitize_command_for_log(const std::string& cmd) {
    if (cmd.find(" psk ") != std::string::npos) {
        size_t psk_pos = cmd.find(" psk ");
        return cmd.substr(0, psk_pos + 5) + "\"[REDACTED]\"";
    }
    // SET_NETWORK <id> ssid "<name>" carries the network name.
    return helix::redact::names_in_text(cmd);
}

thread_local WifiBackendWpaSupplicant::IdScope* WifiBackendWpaSupplicant::t_id_scope_ = nullptr;

WifiBackendWpaSupplicant::IdScope::IdScope(WifiBackendWpaSupplicant& owner,
                                           std::optional<uint64_t> ids_epoch)
    : backend(owner), epoch(ids_epoch), outer(t_id_scope_) {
    t_id_scope_ = this;
}

WifiBackendWpaSupplicant::IdScope::~IdScope() {
    t_id_scope_ = outer;
}

WifiBackendWpaSupplicant::IdScope* WifiBackendWpaSupplicant::id_scope() {
    return t_id_scope_ != nullptr && &t_id_scope_->backend == this ? t_id_scope_ : nullptr;
}

std::optional<WifiBackendWpaSupplicant::SocketIdentity>
WifiBackendWpaSupplicant::socket_identity(const std::string& path) {
    struct stat st {};
    if (::stat(path.c_str(), &st) != 0)
        return std::nullopt;
    SocketIdentity id;
    id.dev = static_cast<uint64_t>(st.st_dev);
    id.ino = static_cast<uint64_t>(st.st_ino);
    id.ctime_sec = static_cast<int64_t>(st.st_ctim.tv_sec);
    id.ctime_nsec = static_cast<int64_t>(st.st_ctim.tv_nsec);
    return id;
}

bool WifiBackendWpaSupplicant::reopen_ctrl_locked(bool* new_daemon) {
    if (ctrl_socket_path_.empty())
        return false;
    const char* cli_dir = ctrl_client_dir_.empty() ? nullptr : ctrl_client_dir_.c_str();
    struct wpa_ctrl* fresh = wpa_ctrl_open2(ctrl_socket_path_.c_str(), cli_dir);
    if (fresh == nullptr)
        return false;
    if (conn)
        wpa_ctrl_close(conn);
    conn = fresh;
    // Read after the connect, so a file replaced in between reads as new. An
    // unreadable file counts as new too: its ids then fail, never cross over.
    const auto identity = socket_identity(ctrl_socket_path_);
    if (new_daemon != nullptr)
        *new_daemon = !identity || !ctrl_identity_ || !(*identity == *ctrl_identity_);
    ctrl_identity_ = identity;
    return true;
}

std::string WifiBackendWpaSupplicant::send_command(const std::string& cmd) {
    // wpa_ctrl is not thread-safe: the manager's worker pool (get_status, user
    // operations) and the event loop thread (CONNECTED's STATUS) share this
    // connection.
    std::lock_guard<std::mutex> lock(cmd_mutex_);

    if (conn == nullptr) {
        // Normal during the brief window between start_async() dispatch and
        // init_wpa() opening the control connection — UI callers (e.g. the
        // home-panel network widget) race the worker thread on boot. Keep at
        // debug so it's available when troubleshooting but doesn't surface as
        // a user-visible warning in the shipping build.
        spdlog::debug("[WifiBackend] send_command called but not connected to wpa_supplicant");
        return "";
    }

    char resp[4096];
    size_t len = sizeof(resp) - 1;

    // SECURITY: Don't log passwords
    std::string safe_cmd = sanitize_command_for_log(cmd);
    spdlog::trace("[WifiBackend] Sending command: {}", safe_cmd);

    // Anything already queued on this connection was sent before this request,
    // so it cannot be its reply: a late answer to an earlier request, or a
    // stray datagram. Left in place, wpa_ctrl_fd_request() would return it.
    for (int dropped = 0;
         dropped < kMaxStaleReplies && helix::wifi::wpa_ctrl_fd_pending(wpa_ctrl_get_fd(conn)) > 0;
         ++dropped) {
        size_t stale_len = sizeof(resp) - 1;
        if (wpa_ctrl_recv(conn, resp, &stale_len) != 0)
            break;
        spdlog::debug("[WifiBackend] Discarded a stale control reply ({} bytes) before {}",
                      stale_len, safe_cmd);
    }

    // Ids held by the calling sequence name networks of the daemon that gave
    // them out. A daemon that has replaced it may hold other networks under
    // them, and SAVE_CONFIG would write the mix to disk.
    IdScope* const scope = id_scope();
    const bool binds_to_daemon =
        helix::wifi::detail::ctrl_command_names_network(cmd) || cmd == "SAVE_CONFIG";
    auto ids_are_stale = [&]() {
        return scope != nullptr && scope->epoch && *scope->epoch != ctrl_epoch_ && binds_to_daemon;
    };
    if (ids_are_stale()) {
        spdlog::debug("[WifiBackend] Not sending {}: wpa_supplicant restarted since its sequence "
                      "began",
                      safe_cmd);
        return "";
    }

    using helix::wifi::detail::CtrlRequestOutcome;
    auto request = [&]() {
        len = sizeof(resp) - 1;
        const int rc =
            helix::wifi::wpa_ctrl_fd_request(wpa_ctrl_get_fd(conn), cmd.c_str(), cmd.length(), resp,
                                             &len, ctrl_reply_timeout_ms_.load());
        return helix::wifi::detail::classify_ctrl_request(rc, rc == 0 ? 0 : errno);
    };
    auto outcome = request();

    if (outcome == CtrlRequestOutcome::PeerGone) {
        // wpa_supplicant exited or restarted. The request never reached a
        // daemon, so a fresh connection can carry it once, unless it names a
        // network: the id was the old daemon's and may be another network now.
        // While the daemon stays down every command lands here: one warning,
        // then debug.
        const bool reopened = reopen_ctrl_locked();
        if (reopened)
            ++ctrl_epoch_;
        if (!ctrl_lost_logged_) {
            LOG_WARN_INTERNAL("wpa_supplicant refused {} on {}; {}", safe_cmd, ctrl_socket_path_,
                              reopened ? "reconnected" : "it is not accepting connections");
            ctrl_lost_logged_ = true;
        } else {
            spdlog::debug("[WifiBackend] wpa_supplicant still refusing {}", safe_cmd);
        }
        if (reopened && !helix::wifi::detail::ctrl_command_names_network(cmd) && !ids_are_stale())
            outcome = request();
        request_monitor_check();
    }

    if (outcome != CtrlRequestOutcome::Reply) {
        if (outcome != CtrlRequestOutcome::PeerGone)
            LOG_ERROR_INTERNAL("Command failed: {}", safe_cmd);
        if (outcome == CtrlRequestOutcome::TimedOut) {
            // A daemon that exits with this request queued never answers it,
            // and a restart can be done before the timeout: the reopen may
            // reach a new daemon, which needs a new epoch. A slow daemon is
            // still the one that gave out the ids, and keeps the epoch.
            bool new_daemon = false;
            if (reopen_ctrl_locked(&new_daemon)) {
                if (new_daemon)
                    ++ctrl_epoch_;
                spdlog::info("[WifiBackend] Reopened the wpa_supplicant control connection after "
                             "a timed-out request{}",
                             new_daemon ? ", to a restarted daemon" : "");
            } else {
                LOG_WARN_INTERNAL("Could not reopen the control connection to {} after a "
                                  "timeout: {}",
                                  ctrl_socket_path_, strerror(errno));
            }
        }
        return "";
    }
    if (ctrl_lost_logged_) {
        spdlog::info("[WifiBackend] wpa_supplicant is answering commands again");
        ctrl_lost_logged_ = false;
    }
    if (scope != nullptr && !scope->epoch)
        scope->epoch = ctrl_epoch_;

    // SECURITY: Validate len before using as array index
    if (len >= sizeof(resp)) {
        LOG_ERROR_INTERNAL("Response too large: {} bytes", len);
        return "";
    }

    resp[len] = '\0';

    // SECURITY: Don't log password responses
    if (cmd.find(" psk ") == std::string::npos) {
        spdlog::trace("[WifiBackend] Command response ({} bytes): {}", len, std::string(resp, len));
    } else {
        spdlog::trace("[WifiBackend] Command response ({} bytes): [REDACTED]", len);
    }

    return std::string(resp, len);
}

// WifiBackend Interface Implementation

bool WifiBackendWpaSupplicant::is_running() const {
    // "Running" means we have live wpa_supplicant connections, not merely that
    // an init attempt finished. Keying off init_succeeded_ (not init_complete_)
    // means a failed init reports as not-running, so trigger_scan()/is_enabled()
    // surface "not ready" honestly instead of a contradictory "up but every
    // command fails" state (helixscreen#1036). The event-loop thread may still
    // be alive after stop(); that's fine — init_succeeded_ is false then too.
    return init_succeeded_.load();
}

WiFiError WifiBackendWpaSupplicant::trigger_scan() {
    if (!is_running()) {
        return WiFiError(WiFiResult::NOT_INITIALIZED, "Backend not started",
                         "WiFi system not ready");
    }

    const std::string result = send_command("SCAN");
    const auto trigger = helix::wifi::detail::classify_scan_reply(result);
    if (trigger == helix::wifi::detail::ScanTrigger::Started ||
        trigger == helix::wifi::detail::ScanTrigger::AlreadyBusy) {
        if (trigger == helix::wifi::detail::ScanTrigger::Started) {
            spdlog::debug("[WifiBackend] Scan triggered successfully");
        } else {
            spdlog::debug("[WifiBackend] SCAN already in progress (reply '{}') — results will "
                          "arrive on the in-flight scan",
                          result);
        }
        // Both replies create the completion obligation: a started scan
        // delivers CTRL-EVENT-SCAN-RESULTS, and a busy refusal rides the
        // in-flight scan's event. Either way nothing else in this backend can
        // release the manager's scheduler latch if the event never comes, so
        // arm the watchdog that bounds the promise (#1407). The timer itself
        // is armed on the loop thread — timer ids are loop-thread state.
        scan_pending_.store(true);
        if (event_loop_active() && loop()) {
            loop()->runInLoop([this]() { arm_scan_watchdog(); });
        }
        return WiFiErrorHelper::success();
    }
    if (trigger == helix::wifi::detail::ScanTrigger::NoReply) {
        return WiFiErrorHelper::connection_failed("No response from wpa_supplicant SCAN command");
    }
    return WiFiError(WiFiResult::BACKEND_ERROR, "wpa_supplicant SCAN command failed: " + result,
                     "Failed to start network scan", "Check WiFi interface status");
}

void WifiBackendWpaSupplicant::arm_scan_watchdog() {
    // LOOP THREAD. The scan obligation: trigger_scan() returning SUCCESS
    // obligates an eventual SCAN_COMPLETE, or WiFiManager's scan scheduler
    // latches for the rest of the session. Normally the monitor connection's
    // CTRL-EVENT-SCAN-RESULTS resolves it; the watchdog covers every path
    // where that event can no longer arrive (socket death mid-scan, a busy
    // reply whose in-flight scan never finished).
    if (!scan_pending_.load() || scan_watchdog_timer_ != kNoTimer) {
        return;
    }
    scan_watchdog_timer_ = loop()->setTimeout(scan_watchdog_ms_, [this](hv::TimerID) {
        scan_watchdog_timer_ = kNoTimer;
        if (!scan_pending_.exchange(false)) {
            return;
        }
        spdlog::warn("[WifiBackend] Scan watchdog fired after {} ms with no CTRL-EVENT-SCAN-"
                     "RESULTS — resolving the completion obligation from the daemon's last "
                     "results",
                     scan_watchdog_ms_);
        dispatch_event("SCAN_COMPLETE", "");
    });
}

void WifiBackendWpaSupplicant::resolve_scan() {
    // LOOP THREAD (monitor event path, cleanup). Disarm + clear only; the
    // event path dispatches through the same generic mechanism that delivered
    // the real event, and teardown dispatches nothing — the manager owns the
    // latch at the stop boundary (WifiBackend::trigger_scan's contract).
    if (scan_watchdog_timer_ != kNoTimer) {
        if (event_loop_active() && loop()) {
            loop()->killTimer(scan_watchdog_timer_);
        }
        // A dead loop's timers died with it; the id just stops meaning anything.
        scan_watchdog_timer_ = kNoTimer;
    }
    scan_pending_.store(false);
}

// Count SSIDs that were observed on more than one band. Logged (as a count, never
// as names) so a band problem leaves a breadcrumb in the log.
static size_t count_multi_band(const std::vector<WiFiNetwork>& networks) {
    size_t n = 0;
    for (const auto& net : networks) {
        if (net.band_mask != 0 && (net.band_mask & (net.band_mask - 1)) != 0) {
            ++n;
        }
    }
    return n;
}

WiFiError WifiBackendWpaSupplicant::get_scan_results(std::vector<WiFiNetwork>& networks) {
    if (!is_running()) {
        return WiFiError(WiFiResult::NOT_INITIALIZED, "Backend not started",
                         "WiFi system not ready");
    }

    std::string raw = send_command("SCAN_RESULTS");
    if (raw.empty()) {
        return WiFiErrorHelper::connection_failed(
            "No response from wpa_supplicant SCAN_RESULTS command");
    }

    if (raw.find("FAIL") != std::string::npos) {
        return WiFiError(WiFiResult::BACKEND_ERROR, "wpa_supplicant SCAN_RESULTS failed: " + raw,
                         "Failed to retrieve scan results");
    }

    try {
        std::vector<WiFiNetwork> parsed = parse_scan_results(raw);
        // A 5 GHz network in the scan proves the radio receives the band,
        // whatever its frequency list claimed at init.
        if (!supports_5ghz_cached_ &&
            std::any_of(parsed.begin(), parsed.end(), [](const WiFiNetwork& net) {
                return (net.band_mask & WIFI_BAND_5GHZ) != 0;
            })) {
            supports_5ghz_cached_ = true;
            spdlog::debug("[WifiBackend] 5GHz support detected from scan results");
        }
        networks = wifi_merge_networks_by_ssid(parsed);
        const std::string saved_list = send_command("LIST_NETWORKS");
        for (auto& net : networks) {
            net.saved = !helix::wifi::detail::find_network_id(saved_list, net.ssid).empty();
        }
        if (networks.size() < parsed.size()) {
            spdlog::debug("[WifiBackend] Deduplicated {} networks to {} unique SSIDs",
                          parsed.size(), networks.size());
        }
        spdlog::debug("[WifiBackend] Retrieved {} unique networks ({} on multiple bands)",
                      networks.size(), count_multi_band(networks));
        return WiFiErrorHelper::success();
    } catch (const std::exception& e) {
        return WiFiError(WiFiResult::BACKEND_ERROR,
                         "Failed to parse scan results: " + std::string(e.what()),
                         "Error processing network scan data");
    }
}

WiFiError WifiBackendWpaSupplicant::disconnect_network() {
    if (!is_running()) {
        return WiFiError(WiFiResult::NOT_INITIALIZED, "Backend not started",
                         "WiFi system not ready");
    }

    std::string result = send_command("DISCONNECT");
    if (result == "OK\n") {
        end_join_by_user();
        // An abandoned join must not leave the other networks disabled. After
        // DISCONNECT the supplicant stays off the air until asked to
        // reconnect, so re-enabling them joins nothing now.
        if (const auto join = take_pending_join()) {
            finish_join(*join, /*joined=*/false);
        }
        spdlog::debug("[WifiBackend] Disconnect successful");
        return WiFiErrorHelper::success();
    } else if (result.empty()) {
        return WiFiErrorHelper::connection_failed(
            "No response from wpa_supplicant DISCONNECT command");
    } else {
        return WiFiError(WiFiResult::BACKEND_ERROR, "wpa_supplicant DISCONNECT failed: " + result,
                         "Failed to disconnect from network");
    }
}

WiFiError WifiBackendWpaSupplicant::set_radio_enabled(bool on) {
    IdScope ids(*this);
    if (!is_running())
        return WiFiError(WiFiResult::NOT_INITIALIZED, "Backend not started",
                         "WiFi system not ready");

    if (on) {
        // Unblock first: ENABLE_NETWORK on a soft-blocked radio associates with
        // nothing and the user sees a toggle that flips back. A node that
        // still reads blocked after a failed unblock write must NOT report
        // success, or the UI claims "on" over a radio that cannot associate.
        // A node this user cannot write but that is not blocked (a root-owned
        // sysfs file) is the same association-only on/off as no node at all,
        // which is also all the off path could do on it.
        const auto iface = resolved_interface();
        const bool has_rfkill_node = iface && !iface->rfkill_node.empty();
        if (has_rfkill_node && !set_rfkill_soft_block(false) &&
            read_rfkill_soft_blocked(iface->rfkill_node).value_or(false)) {
            LOG_WARN_INTERNAL("Failed to clear rfkill soft-block on {}", iface->rfkill_node);
            return WiFiError(WiFiResult::RF_KILL_BLOCKED,
                             "Failed to clear rfkill soft-block on " + iface->rfkill_node,
                             "Could not turn WiFi radio on");
        }
        const std::string enabled = send_command("ENABLE_NETWORK all");
        if (enabled.compare(0, 2, "OK") != 0)
            LOG_WARN_INTERNAL("ENABLE_NETWORK all returned: {}", enabled);
        send_command("RECONNECT");
        spdlog::info("[WifiBackend] Radio enabled");
    } else {
        // Order matters: stop association while we can still talk to the
        // daemon, then block the radio. Reversed, the DISCONNECT may never
        // reach a blocked interface.
        send_command("DISCONNECT");
        // Radio off disables every network on purpose (radio on re-enables
        // them); only a join's unproven entry is dropped. Proven credentials
        // it carried are saved first, with the others enabled, so the config
        // never records the join's SELECT state.
        if (const auto join = take_pending_join()) {
            if (join->added) {
                send_command("REMOVE_NETWORK " + join->id);
            }
            if (!join->carried.empty()) {
                send_command("ENABLE_NETWORK all");
                persist_carried(*join);
            }
        }
        const std::string disabled = send_command("DISABLE_NETWORK all");
        if (disabled.compare(0, 2, "OK") != 0)
            LOG_WARN_INTERNAL("DISABLE_NETWORK all returned: {}", disabled);
        if (!set_rfkill_soft_block(true)) {
            spdlog::info("[WifiBackend] No rfkill switch — radio off is association-only");
        }
        end_join_by_user();
        spdlog::info("[WifiBackend] Radio disabled");
    }

    radio_enabled_ = on;
    return WiFiErrorHelper::success();
}

bool WifiBackendWpaSupplicant::is_radio_enabled() const {
    return radio_enabled_.load();
}

bool WifiBackendWpaSupplicant::set_rfkill_soft_block(bool blocked) {
    const auto iface = resolved_interface();
    if (!iface || iface->rfkill_node.empty())
        return false;

    const std::string path = iface->rfkill_node + "/soft";
    std::ofstream f(path);
    if (!f.is_open()) {
        spdlog::debug("[WifiBackend] Cannot open {} — no rfkill control", path);
        return false;
    }
    f << (blocked ? "1" : "0");
    // operator<< only formats into the stream's userspace buffer — it does
    // not by itself trigger the write(2) into the sysfs node. Force that now
    // and check the state AFTER the flush, or a real write failure (denied
    // permission, driver quirk) reads as success because formatting always
    // succeeds.
    f.flush();
    if (!f.good()) {
        spdlog::debug("[WifiBackend] Write to {} failed", path);
        return false;
    }
    return true;
}

std::string WifiBackendWpaSupplicant::lookup_ipv4(const std::string& netdev) const {
    return ipv4_lookup_ ? ipv4_lookup_(netdev) : helix::ui::wifi::iface_global_ipv4(netdev);
}

void WifiBackendWpaSupplicant::end_join_by_user() {
    link_joined_ = false;
    const auto iface = resolved_interface();
    dhcp_->release(iface ? iface->netdev : std::string());
}

void WifiBackendWpaSupplicant::check_dhcp_after_join() {
    if (!link_joined_ || !dhcp_->join_pending()) {
        return;
    }
    const auto iface = resolved_interface();
    if (!iface || iface->netdev.empty()) {
        return;
    }
    const bool has_ipv4 = !lookup_ipv4(iface->netdev).empty();
    const auto outcome =
        dhcp_->on_joined(iface->netdev, has_ipv4, std::chrono::steady_clock::now());
    if (outcome == helix::wifi::DhcpClientKeeper::Outcome::Waiting && event_loop_active() &&
        loop()) {
        // Ask again once the grace is over; a later read or event may decide it first.
        loop()->setTimeout(static_cast<int>(helix::wifi::DhcpClientKeeper::kStartGrace.count()) +
                               250,
                           [this](hv::TimerID) { check_dhcp_after_join(); });
    }
    if (dhcp_->client_pid() > 0) {
        watch_other_carriers();
    }
}

void WifiBackendWpaSupplicant::watch_other_carriers() {
    if (carrier_timer_ != kNoTimer || !event_loop_active() || !loop()) {
        return;
    }
    const auto own_iface = [this]() {
        const auto iface = resolved_interface();
        return iface ? iface->netdev : std::string();
    };
    // The first reading is the baseline a later change is measured against.
    dhcp_->on_other_carriers(helix::wifi::detail::other_carriers(wpa_sys_root(), own_iface()),
                             std::chrono::steady_clock::now());
    carrier_timer_ = loop()->setInterval(kCarrierPollMs, [this, own_iface](hv::TimerID) {
        if (dhcp_->client_pid() <= 0) {
            loop()->killTimer(carrier_timer_);
            carrier_timer_ = kNoTimer;
            return;
        }
        dhcp_->on_other_carriers(helix::wifi::detail::other_carriers(wpa_sys_root(), own_iface()),
                                 std::chrono::steady_clock::now());
    });
}

WifiBackend::ConnectionStatus WifiBackendWpaSupplicant::get_status() {
    ConnectionStatus status = {};
    status.connected = false;
    bool state_known = false;

    std::string raw_status = send_command("STATUS");
    if (raw_status.empty()) {
        // send_command already logs (at debug) when conn is null during the
        // startup race; post-init empty responses propagate upward as
        // status.connected=false which is the correct observable behavior.
        spdlog::debug("[WifiBackend] Empty STATUS response");
        return status;
    }

    std::istringstream stream(raw_status);
    std::string line;

    while (std::getline(stream, line)) {
        if (line.empty())
            continue;

        size_t eq_pos = line.find('=');
        if (eq_pos == std::string::npos)
            continue;

        std::string key = line.substr(0, eq_pos);
        std::string value = line.substr(eq_pos + 1);

        if (key == "wpa_state") {
            state_known = true;
            status.connected = (value == "COMPLETED");
        } else if (key == "ssid") {
            status.ssid = helix::wifi::detail::wpa_ssid_from_text(value);
        } else if (key == "bssid") {
            status.bssid = value;
        } else if (key == "address") {
            status.mac_address = value;
        } else if (key == "ip_address") {
            status.ip_address = value;
        } else if (key == "freq") {
            try {
                status.frequency_mhz = std::stoi(value);
            } catch (const std::exception&) {
                // Ignore parse errors
            }
        }
    }

    // If connected, get additional signal info via SIGNAL_POLL
    if (status.connected) {
        std::string signal_raw = send_command("SIGNAL_POLL");
        if (!signal_raw.empty()) {
            std::istringstream signal_stream(signal_raw);
            std::string signal_line;

            while (std::getline(signal_stream, signal_line)) {
                size_t eq_pos = signal_line.find('=');
                if (eq_pos == std::string::npos)
                    continue;

                std::string key = signal_line.substr(0, eq_pos);
                std::string value = signal_line.substr(eq_pos + 1);

                if (key == "RSSI") {
                    try {
                        int rssi_dbm = std::stoi(value);
                        status.signal_strength = dbm_to_percentage(rssi_dbm);
                    } catch (const std::exception& e) {
                        spdlog::trace("[WifiBackend] Invalid RSSI value '{}': {}", value, e.what());
                    }
                    break; // Found what we need
                }
            }
        }
    }

    // STATUS prints the interface's address in every state, so a link that
    // dropped still carries the address it had until DHCP gives it up.
    if (!status.connected) {
        status.ip_address.clear();
    }
    // STATUS leaves out ip_address on some builds while the kernel holds one.
    if (status.connected && status.ip_address.empty()) {
        if (const auto iface = resolved_interface(); iface && !iface->netdev.empty()) {
            status.ip_address = lookup_ipv4(iface->netdev);
        }
    }
    status.awaiting_ipv4 = status.connected && status.ip_address.empty();

    // A join made before this backend started brings no CONNECTED event.
    if (status.connected) {
        link_joined_ = true;
        if (dhcp_->join_pending() && event_loop_active() && loop()) {
            loop()->runInLoop([this]() { check_dhcp_after_join(); });
        }
    } else if (state_known && link_joined_.exchange(false)) {
        dhcp_->on_link_lost();
    }

    // Only log when status actually changes (reduces log noise)
    bool status_changed =
        (status.connected != last_logged_status_.connected ||
         status.ssid != last_logged_status_.ssid ||
         status.ip_address != last_logged_status_.ip_address ||
         std::abs(status.signal_strength - last_logged_status_.signal_strength) > 5);

    if (status_changed) {
        spdlog::trace("[WifiBackend] Status: connected={} ssid='{}' ip='{}' signal={}%",
                      status.connected, helix::redact::ssid(status.ssid), status.ip_address,
                      status.signal_strength);
        last_logged_status_ = status;
    }

    return status;
}

WiFiError WifiBackendWpaSupplicant::get_country(std::string& code) {
    code.clear();
    if (!is_running()) {
        return WiFiError(WiFiResult::NOT_INITIALIZED, "Backend not started");
    }
    // The kernel's domain is what the radio runs under. wpa_supplicant's
    // GET country reads only its own config, which is unset wherever the
    // domain came from somewhere else (cfg80211's ieee80211_regdom, crda).
    if (const auto kernel = helix::wifi::regdomain::read_country()) {
        code = *kernel;
        return WiFiErrorHelper::success();
    }
    const std::string reply = send_command("GET country");
    if (reply.empty()) {
        return WiFiErrorHelper::connection_failed("No response from wpa_supplicant GET country");
    }
    // "FAIL" is how wpa_supplicant says no country is configured.
    code = helix::wifi::country::parse_wpa_get_country(reply);
    return WiFiErrorHelper::success();
}

WiFiError WifiBackendWpaSupplicant::set_country(const std::string& code) {
    IdScope ids(*this);
    const std::string clean = helix::wifi::country::normalize(code);
    if (clean.empty()) {
        return WiFiError(WiFiResult::INVALID_PARAMETERS, "Not an ISO 3166-1 alpha-2 country");
    }
    if (!is_running()) {
        return WiFiError(WiFiResult::NOT_INITIALIZED, "Backend not started");
    }
    const std::string reply = send_command("SET country " + clean);
    if (reply.rfind("OK", 0) != 0) {
        return WiFiError(WiFiResult::BACKEND_ERROR,
                         "wpa_supplicant SET country " + clean + " failed: " + reply);
    }
    // The setting is reapplied at every start, so a SAVE_CONFIG that does not
    // persist costs only the window before HelixScreen starts.
    const std::string save = send_command("SAVE_CONFIG");
    spdlog::info("[WifiBackend] Country set to {} (SAVE_CONFIG: {})", clean,
                 save.rfind("OK", 0) == 0 ? "ok" : "not saved");
    return WiFiErrorHelper::success();
}

bool WifiBackendWpaSupplicant::supports_5ghz() const {
    return supports_5ghz_cached_;
}

void WifiBackendWpaSupplicant::resolve_5ghz_support() {
    try {
        if (supports_5ghz_resolved_)
            return;

        // Try wpa_supplicant GET_CAPABILITY freq
        std::string freq_resp = send_command("GET_CAPABILITY freq");
        if (wifi_parse_freq_list_has_5ghz(freq_resp)) {
            supports_5ghz_cached_ = true;
            supports_5ghz_resolved_ = true;
            spdlog::debug("[WifiBackend] 5GHz support detected via GET_CAPABILITY freq");
            return;
        }

        // Fallback: try iw phy info
        // Find phy name from /sys/class/net/wlan0/phy80211/name (or similar)
        int iw_exit = -1;
        const std::string iw_output = helix::run_capture("iw phy phy0 info 2>/dev/null", iw_exit);
        if (wifi_parse_iw_phy_has_5ghz(iw_output)) {
            supports_5ghz_cached_ = true;
            supports_5ghz_resolved_ = true;
            spdlog::debug("[WifiBackend] 5GHz support detected via iw phy info");
            return;
        }

        supports_5ghz_resolved_ = true;
        spdlog::debug("[WifiBackend] No 5GHz support detected (2.4GHz only)");
    } catch (const std::exception& e) {
        spdlog::warn("[WifiBackend] Error detecting 5GHz support: {}", e.what());
        supports_5ghz_resolved_ = true;
        // Keep cached = false (safe default)
    }
}

#else
// macOS Stub Implementation: No-op for simulator

// Empty file - all methods are inline in header

#endif // !__APPLE__ && !__ANDROID__
