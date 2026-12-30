// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "app_constants.h"
#include "app_globals.h"
#include "config.h"
#include "core/log_redact.h"
#include "core/update_queue.h"
#include "helix_install_roots.h"
#include "helix_version.h"
#include "install_provenance.h"
#include "lvgl.h"
#include "platform_info.h"
#include "platform_table.h"
#include "print_lifecycle_state.h"
#include "printer_network_state.h"
#include "printer_print_state.h"
#include "printer_state.h"
#include "runtime_config.h"
#include "spdlog/spdlog.h"
#include "system/child_process.h"
#include "system/helix_paths.h"
#include "system/log_path_probe.h"
#include "system/telemetry_manager.h"
#include "system/update_checker.h"
#include "system/update_rollback.h"
#include "system_power.h"
#include "update_checker_internal.h"

#include <chrono>
#include <climits>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <future>
#include <memory>
#include <sys/stat.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>

using namespace helix;
using namespace helix::update_checker_detail;

namespace {

/// The version an install plan carries when no release is cached.
constexpr const char* kUncachedVersion = "unknown";

/// Pre-update backup paths (fallback tier, defined in app_constants.h)
using app_constants::update::config_backup_fallback;
using app_constants::update::env_backup_fallback;

} // namespace

/**
 * Clean up a stale .old backup directory left by a previous update.
 *
 * When the in-app updater runs install.sh under systemd's NoNewPrivileges
 * constraint, the cleanup_old_install step can fail silently (sudo is blocked).
 * This leaves a helixscreen.old directory that wastes disk space. A .old kept
 * for the launcher's rollback guard is not stale: it stays while the guard is
 * armed, and the guard removes it once the new version is healthy.
 */
void UpdateChecker::cleanup_stale_old_install(const std::string& install_root) {
    if (install_root.empty()) {
        return;
    }

    std::string old_dir = install_root + ".old";
    struct stat st {};
    if (stat(old_dir.c_str(), &st) != 0 || !S_ISDIR(st.st_mode)) {
        return; // no .old directory
    }
    if (helix::update::rollback_guard_armed()) {
        spdlog::info("[UpdateChecker] Keeping {}: the rollback guard is armed", old_dir);
        return;
    }

    spdlog::info("[UpdateChecker] Found stale backup from previous update: {}", old_dir);

    const std::string rm_bin = resolve_tool("rm");
    const ChildEnvironment env = ChildEnvironment::snapshot();
    int ret = UpdateChecker::safe_exec({rm_bin, "-rf", old_dir}, env);
    if (ret == 0) {
        spdlog::info("[UpdateChecker] Cleaned up stale backup: {}", old_dir);
    } else {
        spdlog::warn("[UpdateChecker] Could not remove stale backup {} (exit {})", old_dir, ret);
    }

    // Rolling backups in /var/lib/ and $HOME/.helixscreen/ are maintained by Config::save()
    // and Config::init() — do NOT delete them here. They protect against Moonraker
    // wiping the install directory during updates.
}

namespace {

/// Log-and-flush macros for install diagnostics. Ensures every message reaches
/// journalctl immediately — spdlog buffers by default and a systemd cgroup kill
/// during self-update can lose all buffered output.
// NOLINTBEGIN(cppcoreguidelines-macro-usage)
#define FLOG(level, ...)                                                                           \
    do {                                                                                           \
        spdlog::level(__VA_ARGS__);                                                                \
        spdlog::default_logger()->flush();                                                         \
    } while (false)
#define flog_info(...) FLOG(info, __VA_ARGS__)
#define flog_warn(...) FLOG(warn, __VA_ARGS__)
#define flog_error(...) FLOG(error, __VA_ARGS__)
#define flog_debug(...) FLOG(debug, __VA_ARGS__)
// NOLINTEND(cppcoreguidelines-macro-usage)

/// Strip ANSI escape sequences (\033[...m) for display in the UI
std::string strip_ansi_codes(const std::string& s) {
    std::string clean;
    clean.reserve(s.size());
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '\033' && i + 1 < s.size() && s[i + 1] == '[') {
            i += 2;
            while (i < s.size() && s[i] != 'm')
                ++i;
        } else {
            clean += s[i];
        }
    }
    return clean;
}

} // namespace

namespace {

/// The device's host name and the login it runs under, for scrubbing text bound
/// for telemetry. From the environment, not getpwuid(): a static glibc build
/// cannot load NSS.
static std::vector<std::string> device_identifiers(const ChildEnvironment& env) {
    std::vector<std::string> ids;
    char host[256] = {};
    if (gethostname(host, sizeof(host) - 1) == 0 && host[0])
        ids.emplace_back(host);
    for (const char* var : {"USER", "LOGNAME", "SUDO_USER"}) {
        const char* v = env.get(var);
        if (v && *v && std::string(v) != "root")
            ids.emplace_back(v);
    }
    if (const char* home = env.get("HOME"); home && *home) {
        std::string h(home);
        const std::string leaf = h.substr(h.find_last_of('/') + 1);
        if (!leaf.empty() && leaf != "root")
            ids.push_back(leaf);
    }
    return ids;
}

} // namespace

std::string UpdateChecker::install_failure_detail(const std::vector<std::string>& lines) {
    std::string bracket_error, error, warning;
    for (const auto& raw : lines) {
        const std::string line = strip_ansi_codes(raw);
        // A step that completed outlived whatever it logged: errors from
        // best-effort steps before it are not why the install stopped.
        if (line.find(" ... ok") != std::string::npos) {
            bracket_error.clear();
            error.clear();
            warning.clear();
            continue;
        }
        // run_logged's "<command> failed (exit N):" carries no [ERROR] tag.
        if (line.find("[ERROR]") != std::string::npos ||
            line.find(" failed (exit ") != std::string::npos) {
            // A refusal block is cause-first, advice-after; the first
            // substantive line is the cause, and a bare "[ERROR]" separator
            // names nothing.
            const auto tag = line.find("[ERROR]");
            const bool substantive = line.find(" failed (exit ") != std::string::npos ||
                                     (tag != std::string::npos &&
                                      line.find_first_not_of(" \t", tag + 7) != std::string::npos);
            if (substantive && bracket_error.empty()) {
                bracket_error = line;
            }
        }
        if (line.find("ERROR") != std::string::npos || line.find("FAILED") != std::string::npos) {
            error = line;
        } else if (line.find("WARNING") != std::string::npos) {
            warning = line;
        }
    }
    std::string detail =
        !bracket_error.empty() ? bracket_error : (!error.empty() ? error : warning);
    detail.erase(0, detail.find_first_not_of(" \t"));
    return detail;
}

std::string
UpdateChecker::install_failure_telemetry_detail(const std::vector<std::string>& lines,
                                                const std::vector<std::string>& identifiers) {
    constexpr size_t kMaxTelemetryDetail = 120;
    return helix::redact::telemetry_text(install_failure_detail(lines), identifiers,
                                         kMaxTelemetryDetail);
}

std::string UpdateChecker::service_dest_probe_error(const std::string& init_dir) {
    if (init_dir.empty()) {
        return "";
    }
    // A NEW file per attempt: an in-place overwrite of an existing file needs
    // no fresh blocks and succeeds on a full filesystem, which would read as
    // "has room". The pid in the name keeps a crashed probe's leftover from
    // being the file a later attempt truncates.
    const std::string probe = init_dir + "/.helixscreen-space-probe." + std::to_string(getpid());
    FILE* f = std::fopen(probe.c_str(), "wb");
    if (f == nullptr) {
        spdlog::warn("[UpdateChecker] Service destination probe could not create {}: {}", probe,
                     strerror(errno));
        return fmt::format(lv_tr("Error: cannot write the service file in {}"), init_dir);
    }
    std::fputs("probe\n", f);
    const bool clean = std::ferror(f) == 0;
    const bool closed = std::fclose(f) == 0;
    std::remove(probe.c_str());
    if (clean && closed) {
        return "";
    }
    spdlog::warn("[UpdateChecker] Service destination probe failed to write {}", probe);
    return fmt::format(lv_tr("Error: cannot write the service file in {}"), init_dir);
}

bool UpdateChecker::service_definition_installed(const std::string& init_dir) {
    if (init_dir.empty()) {
        return false;
    }
    std::error_code ec;
    for (std::filesystem::directory_iterator it(init_dir, ec), end; !ec && it != end;
         it.increment(ec)) {
        if (helix::install_provenance::is_service_definition_name(it->path().filename().string())) {
            return true;
        }
    }
    return false;
}

bool UpdateChecker::update_writes_service_dest(bool is_root, bool systemd_init) {
    return is_root && !systemd_init;
}

std::string UpdateChecker::init_service_dest_dir() {
    // Same resolution order as install.sh's detect_init_system: systemd when
    // it is running, else SysV. Empty means this host has no init destination
    // we know (a dev machine) and the installer's own pre-flight decides.
    struct stat st {};
    if (helix::host_runs_systemd() && stat("/etc/systemd/system", &st) == 0 &&
        S_ISDIR(st.st_mode)) {
        return "/etc/systemd/system";
    }
    if (stat("/etc/init.d", &st) == 0 && S_ISDIR(st.st_mode)) {
        return "/etc/init.d";
    }
    return "";
}

namespace {

// True if `child` is within-or-equal-to `parent` (both already stripped of
// trailing slashes): child == parent, or child starts with parent + "/".
bool is_within_or_equal(const std::string& child, const std::string& parent) {
    if (parent.empty()) {
        return false;
    }
    if (child == parent) {
        return true;
    }
    return child.rfind(parent + "/", 0) == 0;
}

} // namespace

std::string UpdateChecker::compute_update_staging_dir(const std::string& tarball_path,
                                                      const std::string& install_root) {
    std::string base = helix::paths::dirname(tarball_path);

    // SAFETY: the staging dir must live OUTSIDE install_root. TMP_DIR is
    // rm -rf'd on installer cleanup, and the installer's --update flow does
    // dotfile `rm -rf` inside INSTALL_DIR plus `mv INSTALL_DIR ...` on the
    // atomic-swap path — a staging dir under INSTALL_DIR would be deleted or
    // relocated out from under the extracted new tree. When the download dir
    // sits within-or-equal-to the install root (the common self-update case
    // where both are e.g. /home/pi/helixscreen), relocate the base to the
    // install root's PARENT — a sibling of the install dir on the same
    // partition. The ancestor case (base is already a parent of install_root)
    // is left untouched: it's already a sibling location.
    const std::string norm_root = helix::paths::strip_trailing_slash(install_root);
    const std::string norm_base = helix::paths::strip_trailing_slash(base);
    if (!norm_root.empty() && is_within_or_equal(norm_base, norm_root)) {
        base = helix::paths::dirname(norm_root);
        if (base.empty()) {
            base = ".";
        }
    }

    // ALWAYS a dot-prefixed subdir, never the bare dir. The installer removes
    // TMP_DIR with rm -rf on cleanup, so the path handed to it must be a
    // directory that holds nothing but this update's staging files.
    static constexpr const char* kStagingName = ".helix-update-staging";
    if (base == "/") {
        return std::string("/") + kStagingName;
    }
    return base + "/" + kStagingName;
}

UpdateChecker::InstallPlan UpdateChecker::make_install_plan(const std::string& version) const {
    // Every field here belongs to the main thread, which is the only caller.
    InstallPlan plan(install_state_);
    plan.version = version;
    plan.install_root_override = install_root_override_;
    plan.install_log_override = install_log_override_;
    plan.environment = ChildEnvironment::snapshot();
    plan.rollback_dir = helix::update::rollback_dir();
    plan.rollback_supported = helix::update::auto_rollback_supported();
    plan.supervised = plan.environment.get("INVOCATION_ID") != nullptr ||
                      plan.environment.get("HELIX_SUPERVISED") != nullptr;
    plan.timeout = install_timeout_;
    plan.poll_interval = install_poll_interval_;
    plan.complete_hold_ms = complete_hold_ms_;
    plan.restart_hold_ms = restart_hold_ms_;
    plan.restart_marshal_timeout_ms = restart_marshal_timeout_ms_;
    plan.stop_after_arm_for_test = stop_after_arm_for_test_;
    plan.machine_busy_hook = machine_busy_hook_;
    return plan;
}

std::string UpdateChecker::cached_version_locked() const {
    return cached_info_ ? cached_info_->version : kUncachedVersion;
}

UpdateChecker::InstallPlan UpdateChecker::make_install_plan() const {
    std::string version;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        version = cached_version_locked();
    }
    return make_install_plan(version);
}

void UpdateChecker::do_install(UpdateChecker* checker, const InstallPlan& plan,
                               const std::string& tarball_path, InstallOrigin origin,
                               DownloadWorker* worker) {
    // On the download worker every report is queued for the main thread
    // through the worker's token; on the main thread it is written at once.
    const auto report = [checker, worker](DownloadStatus status, int progress,
                                          const std::string& text,
                                          const std::string& error = std::string()) {
        report_download(checker, worker, status, progress, text, error);
    };

    const std::string& version = plan.version;
    // The app's environment as the main thread saw it when it planned this install.
    const ChildEnvironment& env = plan.environment;

    if (worker && worker->cancelled.load()) {
        flog_info("[UpdateChecker] do_install() cancelled, aborting");
        std::remove(tarball_path.c_str());
        report(DownloadStatus::Idle, 0, "");
        return;
    }
    flog_info("[UpdateChecker] do_install() ENTER: tarball={}", tarball_path);

    // install.sh stops, reloads and restarts systemd units with the host's own
    // systemctl, and on a dev machine every one of those asks polkit.
    if (auto* rc = get_runtime_config(); rc && rc->test_mode) {
        flog_warn("[UpdateChecker] TEST MODE: not running the installer for {} on this host",
                  version);
        std::remove(tarball_path.c_str());
        report(DownloadStatus::Error, 0, lv_tr("Error: This install can't update itself"),
               "Test mode never runs the installer");
        return;
    }

    report(DownloadStatus::Installing, 100, "");

    // Resolve install root BEFORE install.sh runs: the installer then replaces
    // the tree this binary was started from, and app_get_install_root() finds
    // the tree through that binary. The path is needed to chdir() after
    // install.sh finishes (see below).
    const std::string install_root =
        plan.install_root_override.empty() ? app_get_install_root() : plan.install_root_override;

    // Safety net: copy config to fallback dir BEFORE calling install.sh.
    // The installer keeps its own settings backup in its TMP_DIR, which it
    // removes when it finishes. These backups supplement the rolling backups in
    // /var/lib/helixscreen/ maintained by Config::save(). Config::init()
    // auto-restores from either location.
    //
    // Prefer HELIX_CONFIG_DIR when set (Yocto-packaged baselines, where settings
    // live outside the RO install tree) — otherwise fall back to install_root.
    {
        if (!install_root.empty()) {
            std::string config_src_dir = install_root + "/config";
            if (const char* env_dir = env.get("HELIX_CONFIG_DIR");
                env_dir != nullptr && env_dir[0] != '\0') {
                config_src_dir = env_dir;
            }
            std::string config_src = config_src_dir + "/settings.json";
            std::string env_src = config_src_dir + "/helixscreen.env";
            const std::string cp_bin = resolve_tool("cp");
            const std::string mkdir_bin = resolve_tool("mkdir");
            const std::string config_bak = config_backup_fallback();
            const std::string env_bak = env_backup_fallback();

            std::string fallback_dir = app_constants::update::backup_fallback_dir();
            UpdateChecker::safe_exec({mkdir_bin, "-p", fallback_dir}, env);

            struct stat st {};
            if (stat(config_src.c_str(), &st) == 0) {
                int ret = UpdateChecker::safe_exec({cp_bin, "-f", config_src, config_bak}, env);
                if (ret == 0) {
                    flog_info("[UpdateChecker] Pre-update config backup: {}", config_bak);
                } else {
                    flog_warn("[UpdateChecker] Failed to create pre-update config backup (exit {})",
                              ret);
                }
            }
            if (stat(env_src.c_str(), &st) == 0) {
                int ret = UpdateChecker::safe_exec({cp_bin, "-f", env_src, env_bak}, env);
                if (ret == 0) {
                    flog_info("[UpdateChecker] Pre-update env backup: {}", env_bak);
                } else {
                    flog_warn("[UpdateChecker] Failed to create pre-update env backup (exit {})",
                              ret);
                }
            }
        } else {
            flog_warn("[UpdateChecker] Could not resolve install root for pre-update backup");
        }
    }

    // Extract install.sh from the NEW tarball so we always run the version-matched
    // installer. This prevents failures when the local install.sh is outdated and
    // missing functions that the new version's main() calls.
    std::string install_script;
    std::string extracted_dir = tarball_path + ".installer";
    bool extracted_from_tarball = false;

    flog_debug("[UpdateChecker] Creating extracted_dir: {}", extracted_dir);
    int mkdir_ret = mkdir(extracted_dir.c_str(), 0750);
    flog_debug("[UpdateChecker] mkdir returned {} (errno={})", mkdir_ret,
               mkdir_ret < 0 ? strerror(errno) : "ok");

    const std::string rm_bin = resolve_tool("rm");

    flog_debug("[UpdateChecker] Extracting installer from tarball...");
    install_script = extract_installer_from_tarball(tarball_path, extracted_dir, env);
    if (!install_script.empty()) {
        extracted_from_tarball = true;
        flog_info("[UpdateChecker] Using installer extracted from tarball: {}", install_script);
    } else {
        // Fall back to local install.sh (best effort for older tarballs without it)
        flog_warn(
            "[UpdateChecker] Could not extract install.sh from tarball, falling back to local");
        UpdateChecker::safe_exec({rm_bin, "-rf", extracted_dir}, env);
        install_script = find_local_installer();
        flog_info("[UpdateChecker] Local installer search result: '{}'", install_script);
    }

    if (install_script.empty()) {
        flog_error("[UpdateChecker] Cannot find install.sh");
        report(DownloadStatus::Error, 0, lv_tr("Error: Installer not found"),
               "Cannot locate install.sh script");
        TelemetryManager::instance().record_update_failure("installer_not_found", version,
                                                           helix::platform::current_key());
        return;
    }

    // Write installer output to a persistent log in /var/log/ so it survives
    // process restart and is available for post-update debugging.  Fall back
    // to the backup directory beside the config backups if /var/log/ isn't
    // writable: read-only rootfs, wedged tmpfs, etc.  See system/log_path_probe.h
    // for why a real-write probe is needed: open(O_CREAT|O_TRUNC) succeeds on a
    // full tmpfs and install.sh's first printf then dies silently under `set -e`
    // with a 0-byte log (the CC1 failure mode).
    //
    // Sizing the headroom: install.sh emits ~20-50 KB on the happy path and
    // up to ~500 KB on a cascading-error path.  On top of that the same
    // tmpfs typically hosts syslog, dropbear, wpa_supplicant, and install.sh's
    // own child processes, all writing during the install window.  5 MB is
    // ~10× the log's worst case and leaves enough room that "passed the
    // probe" means the FS is genuinely healthy, not marginal.
    constexpr uint64_t kMinInstallLogFreeBytes = 5 * 1024 * 1024; // 5 MB

    std::string install_log = plan.install_log_override.empty() ? "/var/log/helixscreen-install.log"
                                                                : plan.install_log_override;
    {
        auto probe = helix::system::probe_log_path_writable(install_log, kMinInstallLogFreeBytes);
        if (!probe.ok) {
            // Beside the backups, not beside the tarball: the tarball sits in the
            // install tree, which install.sh's swap moves away mid-install.
            const std::string fallback =
                app_constants::update::backup_fallback_dir() + "/helixscreen-install.log";
            flog_warn("[UpdateChecker] {} not writable ({}), falling back to {}", install_log,
                      probe.error, fallback);
            install_log = fallback;
            probe = helix::system::probe_log_path_writable(install_log, kMinInstallLogFreeBytes);
            if (!probe.ok) {
                flog_error("[UpdateChecker] fallback log {} also not writable ({}); "
                           "install.sh stdout/stderr will be lost",
                           install_log, probe.error);
            }
        }
    }

    flog_info("[UpdateChecker] Running: {} --local {} --update", install_script, tarball_path);
    flog_info("[UpdateChecker] install_script access(X_OK)={} tarball access(R_OK)={}",
              access(install_script.c_str(), X_OK), access(tarball_path.c_str(), R_OK));
    flog_info("[UpdateChecker] install_log={}", install_log);
    {
        char cwd_buf[PATH_MAX] = {};
        const char* cwd = getcwd(cwd_buf, sizeof(cwd_buf));
        flog_info("[UpdateChecker] cwd={} uid={} euid={} pid={}", cwd ? cwd : "(error)", getuid(),
                  geteuid(), getpid());
    }
    {
        struct stat st {};
        if (stat(tarball_path.c_str(), &st) == 0) {
            flog_info("[UpdateChecker] tarball size: {} bytes", st.st_size);
        } else {
            flog_error("[UpdateChecker] stat({}) failed: {}", tarball_path, strerror(errno));
        }
    }

    // Hand our already-probed staging dir to install.sh via TMP_DIR, so it
    // uses the directory this process picked instead of running its own
    // detect_tmp_dir probe. compute_update_staging_dir() guarantees a
    // dot-prefixed dir OUTSIDE the install root, never under INSTALL_DIR,
    // which the installer's --update flow rm -rf's (dotfile loop) and mv's
    // (atomic swap). Only hand it off when its parent is actually writable;
    // otherwise leave TMP_DIR unset and let install.sh's own detect_tmp_dir
    // probe take over. Computed and logged on the parent side because logging
    // may not flush from the child after fork().
    const std::string staging_dir = compute_update_staging_dir(tarball_path, install_root);
    const std::string staging_parent = helix::paths::dirname(staging_dir);
    const bool staging_writable = helix::paths::is_writable_dir(staging_parent);
    if (staging_writable) {
        flog_info("[UpdateChecker] Handing staging dir to installer: TMP_DIR={}", staging_dir);
    } else {
        flog_info("[UpdateChecker] Staging parent {} not writable; leaving TMP_DIR unset for "
                  "installer to probe",
                  staging_parent);
    }

    // A manual install during an automatic install's trial ends that trial: the
    // guard would otherwise restore the trial's predecessor over this install.
    const std::string& rollback_guard_dir = plan.rollback_dir;
    if (origin == InstallOrigin::User && helix::update::rollback_guard_armed(rollback_guard_dir)) {
        flog_info("[UpdateChecker] Manual install: ending the automatic update's rollback trial");
        helix::update::disarm_rollback_guard(rollback_guard_dir);
    }

    // An automatic install keeps the previous version beside the new one for the
    // launcher's rollback guard; install.sh refuses an update that cannot.
    const bool keep_previous = helix::update::keep_previous_for_install(
        origin == InstallOrigin::Automatic, plan.rollback_supported, !rollback_guard_dir.empty());
    // A print started from a slicer while the download ran owns the machine now.
    if (origin == InstallOrigin::Automatic && machine_busy(plan.machine_busy_hook)) {
        flog_info("[UpdateChecker] Automatic install of {} skipped: a job holds the machine",
                  version);
        std::remove(tarball_path.c_str());
        report(DownloadStatus::Idle, 0, "");
        queue_on_main(worker, "UpdateChecker::auto_install_retry",
                      [checker] { checker->auto_install_attempted_version_.clear(); });
        return;
    }

    std::string previous_file;
    std::string swapped_file;
    if (keep_previous) {
        previous_file = rollback_guard_dir + "/" + helix::update::kRollbackPreviousFile;
        swapped_file = rollback_guard_dir + "/" + helix::update::kRollbackSwappedFile;
        std::remove(previous_file.c_str());
        std::remove(swapped_file.c_str());
        flog_info("[UpdateChecker] Automatic install: keeping the previous version ({})",
                  previous_file);
    }

    // Fork install.sh with its output redirected to a persistent log file.
    // Using a file instead of a pipe means we get the full output even if this
    // process is killed by systemd's stop_service during the install step.
    int ret = -1;
    bool timed_out = false;
    std::vector<std::string> install_lines; // install.sh output, for the UI's failure detail
    bool installer_may_run = false;         // waitpid failed: the child may still be running
    // install.sh's swap changes release_info.json, which helixscreen-update.path
    // watches; without the sentinel that unit restarts the service under a
    // running install.sh, before this process can finish the update.
    plan.state->installing.store(true);
    write_self_restart_sentinel();
    {
        int log_fd = open(install_log.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0640);
        if (log_fd < 0) {
            flog_error("[UpdateChecker] Could not open install log {}: {}", install_log,
                       strerror(errno));
        } else {
            flog_info("[UpdateChecker] Install log fd={}", log_fd);
        }

        // Built before the fork: the child of this threaded process may not
        // allocate or call setenv().
        ChildEnvironment installer_env = env;
        // The installer re-detects the host, and a host only this build knows it
        // runs on (Arch Linux ARM on a tablet) looks unsupported to it. It takes
        // this key when its own detection finds nothing.
        installer_env.set("HELIX_APP_PLATFORM", helix::platform::current_key());
        // An in-app self-update: install.sh skips stop_service/start_service on
        // SysV, and the watchdog handles the restart.
        installer_env.set("HELIX_SELF_UPDATE", "1");
        if (keep_previous) {
            installer_env.set("HELIX_UPDATE_KEEP_PREVIOUS", "1");
            installer_env.set("HELIX_UPDATE_PREVIOUS_FILE", previous_file);
            installer_env.set("HELIX_UPDATE_SWAPPED_FILE", swapped_file);
        }
        if (staging_writable) {
            installer_env.set("TMP_DIR", staging_dir);
        }
        const char* argv[] = {install_script.c_str(), "--local", tarball_path.c_str(), "--update",
                              nullptr};
        // Without a log, install.sh writes where the app's own output goes.
        ChildIo io;
        io.stdout_fd = log_fd >= 0 ? log_fd : STDOUT_FILENO;
        io.stderr_fd = log_fd >= 0 ? log_fd : STDERR_FILENO;
        // A session of its own, so SIGTERM to the app's process group misses it.
        // That does NOT escape the systemd cgroup, so install.sh must not rely on
        // surviving a `systemctl stop helixscreen` mid-install. On a self-update
        // the installer stops and starts nothing itself: the restart is this
        // app's own _exit(0).
        ChildOptions options;
        options.new_session = true;
        const pid_t pid =
            spawn_child(install_script.c_str(), argv, installer_env.envp(), io, options);
        if (pid < 0) {
            flog_error("[UpdateChecker] Could not start install.sh: {}", strerror(errno));
            if (log_fd >= 0)
                close(log_fd);
        } else {
            // Naming the installer keeps the sentinel through a Moonraker
            // reconnect or an app restart while install.sh still runs.
            write_self_restart_sentinel(static_cast<int>(pid));
            flog_info("[UpdateChecker] Forked install.sh as pid={}, waiting...", pid);
            if (log_fd >= 0)
                close(log_fd);

            const int timeout_seconds = static_cast<int>(
                std::chrono::duration_cast<std::chrono::seconds>(plan.timeout).count());
            constexpr auto kTermGrace = std::chrono::milliseconds(500);

            static constexpr const char* install_message_keys[] = {
                "Still working...", "Almost there...", "Just a bit more...",
                "Hang tight...",    "Finishing up...",
            };
            constexpr int num_messages =
                sizeof(install_message_keys) / sizeof(install_message_keys[0]);

            const auto start = std::chrono::steady_clock::now();
            const auto elapsed_seconds = [start] {
                return static_cast<int>(std::chrono::duration_cast<std::chrono::seconds>(
                                            std::chrono::steady_clock::now() - start)
                                            .count());
            };
            int last_reported = 0;
            const ChildWaitResult wait =
                terminate_and_reap(pid, start + plan.timeout, kTermGrace, plan.poll_interval, [&] {
                    const int elapsed = elapsed_seconds();
                    if (elapsed >= last_reported + 10 && elapsed < timeout_seconds) {
                        last_reported = elapsed - elapsed % 10;
                        flog_info("[UpdateChecker] Still waiting for install.sh pid={} ({}s/{}s)",
                                  pid, last_reported, timeout_seconds);
                        if (last_reported >= 30) {
                            int idx = ((last_reported - 30) / 10) % num_messages;
                            report(DownloadStatus::Installing, 100,
                                   lv_tr(install_message_keys[idx]));
                        }
                    }
                    return true;
                });

            switch (wait.outcome) {
            case ChildWaitOutcome::Exited: {
                const int status = wait.status;
                bool normal_exit = WIFEXITED(status);
                bool signaled = WIFSIGNALED(status);
                ret = wait.exit_code();
                int sig = signaled ? WTERMSIG(status) : 0;
                flog_info("[UpdateChecker] install.sh (pid={}) exited after ~{}s", pid,
                          elapsed_seconds());
                flog_info(
                    "[UpdateChecker] install.sh exit: code={} normal={} signaled={} signal={}", ret,
                    normal_exit, signaled, sig);
                break;
            }
            case ChildWaitOutcome::TimedOut:
            case ChildWaitOutcome::Cancelled:
                timed_out = true;
                flog_error("[UpdateChecker] install.sh timed out after {}s, {}", timeout_seconds,
                           wait.killed ? "killed" : "terminated");
                // install.sh is reaped, but what it started (subshells, a hung
                // child) is not. setsid() made it the leader of its own group, and
                // the id stays reserved while any member lives.
                ::kill(-pid, SIGKILL);
                break;
            case ChildWaitOutcome::WaitFailed:
                flog_error("[UpdateChecker] waitpid(install) failed: {} (errno={})",
                           strerror(wait.wait_errno), wait.wait_errno);
                installer_may_run = true;
                break;
            }
        }

        // Read install log: emit it to spdlog, and keep its lines so a failed
        // install can show the cause in the UI (the user can't see the log file
        // from the touchscreen).
        {
            struct stat log_stat {};
            if (stat(install_log.c_str(), &log_stat) == 0) {
                flog_info("[UpdateChecker] Install log exists: {} bytes", log_stat.st_size);
            } else {
                flog_error("[UpdateChecker] Install log MISSING {}: {}", install_log,
                           strerror(errno));
            }
        }
        FILE* lf = fopen(install_log.c_str(), "r");
        if (lf) {
            char line[512];
            int line_count = 0;
            flog_info("[UpdateChecker] ---- install.sh output ----");
            while (fgets(line, sizeof(line), lf)) {
                size_t len = strlen(line);
                while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r')) {
                    line[--len] = '\0';
                }
                spdlog::info("[install.sh] {}", line);
                line_count++;
                install_lines.emplace_back(line);
            }
            flog_info("[UpdateChecker] ---- end install.sh output ({} lines) ----", line_count);
            fclose(lf);
        } else {
            flog_error("[UpdateChecker] Could not read install log {}: {}", install_log,
                       strerror(errno));
        }
        // install_log keeps what install.sh printed: step, warning and error
        // lines. The installer's full log is printer_data/logs/
        // helixscreen-install.log, or logs/ under its state root.
    }

    flog_info("[UpdateChecker] Cleaning up: tarball={} extracted={} (from_tarball={})",
              tarball_path, extracted_dir, extracted_from_tarball);
    std::remove(tarball_path.c_str());
    if (extracted_from_tarball) {
        UpdateChecker::safe_exec({rm_bin, "-rf", extracted_dir}, env);
    }

    // An automatic install whose swap already made the new tree live is not
    // undone here: the launcher's guard judges it, as it would a clean install.
    const bool swapped_then_failed =
        helix::update::decide_after_install(
            ret == 0, keep_previous,
            keep_previous && !installer_may_run &&
                helix::update::install_swapped_tree(rollback_guard_dir)) ==
        helix::update::AfterInstall::RestartGuarded;
    settle_self_restart_sentinel(ret == 0 || installer_may_run || swapped_then_failed);
    if (ret != 0 && !swapped_then_failed) {
        plan.state->installing.store(false);
    }
    if (ret != 0 && !swapped_then_failed) {
        flog_error("[UpdateChecker] Install script failed with code {}", ret);
        std::string ui_text =
            timed_out ? lv_tr("Installation timed out") : lv_tr("Installation failed");
        const std::string detail = install_failure_detail(install_lines);
        if (!detail.empty()) {
            ui_text += "\n" + detail;
        }
        report(DownloadStatus::Error, 0, ui_text,
               "install.sh returned error code " + std::to_string(ret));
        std::string reason = timed_out ? "install_timeout" : "install_failed";
        TelemetryManager::UpdateFailureDetail telemetry_detail;
        telemetry_detail.install_detail =
            install_failure_telemetry_detail(install_lines, device_identifiers(env));
        TelemetryManager::instance().record_update_failure(
            reason, version, helix::platform::current_key(), -1, -1, ret, telemetry_detail);
        return;
    }

    if (swapped_then_failed) {
        spdlog::warn("[UpdateChecker] install.sh failed (code {}) after the swap; restarting into "
                     "v{} under the rollback guard",
                     ret, version);
        TelemetryManager::UpdateFailureDetail telemetry_detail;
        telemetry_detail.install_detail =
            install_failure_telemetry_detail(install_lines, device_identifiers(env));
        TelemetryManager::instance().record_update_failure(
            timed_out ? "install_timeout_after_swap" : "install_failed_after_swap", version,
            helix::platform::current_key(), -1, -1, ret, telemetry_detail);
    } else {
        spdlog::info("[UpdateChecker] Update installed successfully!");
    }

    if (keep_previous) {
        arm_rollback_guard(rollback_guard_dir, install_root, version,
                           swapped_then_failed ? helix::update::kRollbackSwappedFile
                                               : helix::update::kRollbackPreviousFile);
    }
    // Restore CWD after install.sh moved/deleted the old install directory.
    // The init script does `cd $DAEMON_DIR` before launching, so our CWD was
    // inside the install dir.  install.sh does:
    //   mv /opt/helixscreen /opt/helixscreen.old
    //   mv new_install /opt/helixscreen
    //   rm -rf /opt/helixscreen.old
    // After the rm, our CWD inode is deleted and any relative path operation
    // (e.g. telemetry writes to "config/") triggers SIGABRT on some platforms.
    // install_root was resolved via /proc/self/exe BEFORE the swap; now it
    // points to the new install directory at the same path.
    if (!install_root.empty()) {
        if (chdir(install_root.c_str()) == 0) {
            spdlog::info("[UpdateChecker] Restored CWD to {}", install_root);
        } else {
            spdlog::warn("[UpdateChecker] chdir({}) failed: {}", install_root, strerror(errno));
        }
    }

    // After the chdir: a relative config path must resolve in the new install.
    if (origin == InstallOrigin::Automatic) {
        queue_on_main(worker, "UpdateChecker::remember_auto_installed",
                      [checker, version] { checker->remember_auto_installed(version); });
    }

    if (plan.stop_after_arm_for_test) {
        return;
    }

    // Write update success flag for telemetry (picked up on next boot)
    TelemetryManager::write_update_success_flag("config", version, HELIX_VERSION,
                                                helix::platform::current_key());

    // Write restart marker so watchdog knows this exit is expected.
    // Safety net: even if _exit(0) below doesn't execute (e.g., SIGABRT from
    // stale CWD), the watchdog sees the marker and skips the crash dialog.
    {
        std::string marker = app_constants::update::update_restart_marker_path();
        std::ofstream ofs(marker);
        if (ofs) {
            spdlog::info("[UpdateChecker] Wrote update restart marker: {}", marker);
        } else {
            spdlog::warn("[UpdateChecker] Failed to write update restart marker: {}", marker);
        }
    }

    // Write sentinel so helixscreen-update.service (triggered by release_info.json
    // change) knows the watchdog is already handling the restart.  Without this,
    // both the watchdog and the path-watcher race to restart, causing a double-start.
    // The sentinel is NOT deleted by the update service — the path watcher can fire
    // multiple times after an atomic swap.  Cleaned up on next successful startup.
    //
    // Written beside the install (survives PrivateTmp, read by update.service).
    // Also write legacy /tmp sentinel for backward compat with old service files.
    write_self_restart_sentinel();
    // The installing flag stays set: the process exits right after the status hold, and a
    // reconnect during the hold must keep this pid-less sentinel.
    {
        // Legacy location (may not work with PrivateTmp=true)
        std::ofstream ofs_legacy(app_constants::update::legacy_self_restart_sentinel());
    }

    finish_install_and_restart(checker, plan, install_root, worker);
}

void UpdateChecker::remember_auto_installed(const std::string& version) {
    auto* config = Config::get_instance();
    config->set<std::string>(kAutoInstalledVersionKey, version);
    config->save();
}

void UpdateChecker::finish_install_and_restart(UpdateChecker* checker, const InstallPlan& plan,
                                               const std::string& install_root,
                                               DownloadWorker* worker) {
    // Runs on the download worker.
    //
    // Each report is queued for the main thread, so ::_exit(0) immediately
    // after one of them means it never reaches the screen: the last frame the
    // user ever saw was "Installing... Do not power off your printer." while
    // the process was already gone. Hold between the reports so the LVGL
    // thread can render each, then hand the exit to that thread, the same
    // reason handle_update_response() queues handle_external_update_complete()
    // instead of calling it from the WebSocket callback.
    const std::string& version = plan.version;
    const auto report = [checker, worker](DownloadStatus status, int progress,
                                          const std::string& text) {
        report_download(checker, worker, status, progress, text, "");
    };
    report(DownloadStatus::Complete, 100,
           fmt::format(lv_tr("v{} installed! Restarting..."), version));
    std::this_thread::sleep_for(std::chrono::milliseconds(plan.complete_hold_ms));

    // Restarting (7): update_download_modal.xml renders this state and
    // documents the 2s/1s transition into it.
    report(DownloadStatus::Restarting, 100, "");
    std::this_thread::sleep_for(std::chrono::milliseconds(plan.restart_hold_ms));

    // The latch is reached through the shared state, not the checker: at
    // process exit the checker may be gone while this worker still runs.
    const auto state = plan.state;
    const bool supervised = plan.supervised;
    helix::ui::queue_update("UpdateChecker::restart_after_install",
                            [state, install_root, supervised]() {
                                perform_update_restart(*state, install_root, supervised);
                            });

    // Backstop: nothing may leave a half-installed process running just because
    // the main loop is gone (headless run, shutdown already underway). If the
    // marshalled call has not fired by the deadline, restart from here instead.
    // perform_update_restart() is once-only, so at most one of the two forks.
    const auto deadline = std::chrono::steady_clock::now() +
                          std::chrono::milliseconds(plan.restart_marshal_timeout_ms);
    while (!state->restart_initiated.load() && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    perform_update_restart(*state, install_root, supervised);
}

void UpdateChecker::perform_update_restart(InstallState& state, const std::string& install_root,
                                           bool supervised) {
    if (state.restart_initiated.exchange(true)) {
        return;
    }
    if (state.restart_action) {
        state.restart_action();
        return;
    }

    // Restart strategy depends on whether we're supervised.
    // _exit(0) is used in all cases to avoid racing with destructors on other
    // threads — the binary on disk has been replaced and normal shutdown may
    // touch stale resources.

    if (!supervised) {
        // No watchdog/systemd — fork+exec the new binary before exiting,
        // otherwise _exit(0) just kills the process with nothing to restart it.
        // Use the filesystem path (not /proc/self/exe) because install.sh has
        // replaced the binary at this path — /proc/self/exe still points to
        // the old (deleted) inode.
        char** argv = app_get_stored_argv();
        std::string bin_path = install_root + "/bin/helix-screen";

        spdlog::info("[UpdateChecker] Not supervised — fork+exec restart: {}", bin_path);
        spdlog::default_logger()->flush();

        pid_t pid = fork();
        if (pid < 0) {
            spdlog::error("[UpdateChecker] Fork failed: {} — falling back to _exit(0)",
                          strerror(errno));
            spdlog::default_logger()->flush();
        } else if (pid == 0) {
            // Child: brief delay for parent to exit, then exec new binary
            usleep(200000); // 200ms
            execv(bin_path.c_str(), argv);
            // execv failed — nothing we can do
            ::_exit(127);
        }
    }

    spdlog::info("[UpdateChecker] Restarting to apply update (supervised={})", supervised);
    spdlog::default_logger()->flush();
    ::_exit(0);
}

// Done with flush-on-write macros — only needed in do_install()
#undef flog_info
#undef flog_warn
#undef flog_error
#undef flog_debug
#undef FLOG

bool UpdateChecker::is_deployed_layout(const std::string& install_root) {
    return helix::install_provenance::is_install_tree(install_root);
}

bool UpdateChecker::startup_runs_restore(const char* service_restarts,
                                         const std::string& install_root, bool printers_install) {
    // Firmware that supervises HelixScreen owns its install root and config (#2154).
    if (helix::firmware_supervised()) {
        return false;
    }
    const bool service_runs_it = service_restarts != nullptr && service_restarts[0] != '\0';
    return !service_runs_it && printers_install && is_deployed_layout(install_root);
}

int UpdateChecker::run_restore_user_config(const std::string& install_root,
                                           std::chrono::milliseconds deadline) {
    const std::string script = install_root + "/config/restore-user-config.sh";
    struct stat st {};
    if (install_root.empty() || stat(script.c_str(), &st) != 0) {
        spdlog::warn("[UpdateChecker] No {} to relink the user config before the restart", script);
        return -1;
    }

    spdlog::debug("[UpdateChecker] Relinking the user config: {}", script);
    spdlog::default_logger()->flush();
    const auto start = std::chrono::steady_clock::now();

    // argv is built before fork(): the child of a threaded process may make
    // only async-signal-safe calls, so no allocation there.
    std::string sh = "/bin/sh";
    std::string arg = script;
    char* argv[] = {sh.data(), arg.data(), nullptr};
    pid_t pid = fork();
    if (pid < 0) {
        spdlog::warn("[UpdateChecker] fork() for {} failed: {}", script, strerror(errno));
        return -1;
    }
    if (pid == 0) {
        // Its own process group, so a timeout ends whatever the script started
        // too (cp, find, sync), not just the shell.
        setpgid(0, 0);
        execv(argv[0], argv);
        ::_exit(127);
    }
    setpgid(pid, pid); // both sides: whichever runs first wins the race

    constexpr auto kTermGrace = std::chrono::milliseconds(500);
    constexpr auto kPollInterval = std::chrono::milliseconds(20);
    const ChildWaitResult wait =
        terminate_and_reap(pid, start + deadline, kTermGrace, kPollInterval);
    if (wait.outcome == ChildWaitOutcome::TimedOut) {
        // The shell is reaped; the group id stays reserved while any member
        // lives, so this reaches only what the script left running.
        kill(-pid, SIGKILL);
    }
    const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                std::chrono::steady_clock::now() - start)
                                .count();
    if (wait.outcome != ChildWaitOutcome::Exited) {
        spdlog::warn("[UpdateChecker] {} did not finish within {} ms; starting without it", script,
                     deadline.count());
        return -1;
    }
    const int code = wait.exit_code();
    if (code == 0) {
        spdlog::debug("[UpdateChecker] User config relinked in {} ms", elapsed_ms);
    } else {
        spdlog::warn("[UpdateChecker] {} exited {} after {} ms; starting anyway", script, code,
                     elapsed_ms);
    }
    return code;
}

std::string
UpdateChecker::find_local_installer(const std::vector<std::string>& extra_search_paths) {
    std::vector<std::string> search_paths;

    // Caller-supplied paths first (e.g., exe-relative)
    for (const auto& p : extra_search_paths) {
        search_paths.push_back(p);
    }

    // Resolve the install root through the canonical accessor,
    // app_get_install_root(): it accepts the /build/bin dev layout, and it
    // works from the executable path stored at startup, so a self-update does
    // not change its answer.
    const std::string install_root = app_get_install_root();
    if (!install_root.empty()) {
        search_paths.push_back(install_root + "/" + INSTALLER_FILENAME);
    }

    // Belt-and-suspenders: also derive the root directly from /proc/self/exe
    // (strip the binary name and a trailing /bin) WITHOUT the is_valid_data_root()
    // gate app_get_install_root() applies. This candidate ranks below the
    // canonical one, ahead of the well-known install roots, covering a partial
    // install whose root lacks ui_xml/ (rejected by the canonical resolver) but still has
    // install.sh. Deduped against the canonical candidate above.
    char exe_buf[PATH_MAX] = {};
    ssize_t exe_len = readlink("/proc/self/exe", exe_buf, sizeof(exe_buf) - 1);
    if (exe_len > 0) {
        exe_buf[exe_len] = '\0';
        std::string exe_dir(exe_buf);
        auto slash = exe_dir.rfind('/');
        if (slash != std::string::npos) {
            exe_dir = exe_dir.substr(0, slash); // strip binary name → bin/
            if (exe_dir.size() >= 4 && exe_dir.substr(exe_dir.size() - 4) == "/bin") {
                std::string raw_root = exe_dir.substr(0, exe_dir.size() - 4);
                if (raw_root != install_root) {
                    search_paths.push_back(raw_root + "/" + INSTALLER_FILENAME);
                }
            }
        }
    }

    // Well-known install locations as fallback
    std::string fname = INSTALLER_FILENAME;
    for (const char* root : helix::kInstallRoots) {
        search_paths.push_back(std::string(root) + "/" + fname);
    }
    for (const char* root : helix::kHomeInstallRoots) {
        search_paths.push_back(std::string(root) + "/" + fname);
    }
    search_paths.push_back("build/installer/" + fname); // development fallback (make installer)

    for (const auto& path : search_paths) {
        if (access(path.c_str(), X_OK) == 0) {
            return path;
        }
    }

    return "";
}

void UpdateChecker::arm_rollback_guard(const std::string& guard_dir,
                                       const std::string& install_root, const std::string& version,
                                       const char* previous_note) {
    std::string previous;
    if (!helix::update::read_rollback_file(guard_dir, previous_note, previous)) {
        spdlog::warn("[UpdateChecker] install.sh kept no previous version; no rollback armed");
        return;
    }
    helix::update::remove_rollback_file(guard_dir, helix::update::kRollbackPreviousFile);
    helix::update::remove_rollback_file(guard_dir, helix::update::kRollbackSwappedFile);

    helix::update::RollbackMarker marker;
    marker.install_dir = install_root;
    marker.previous_dir = helix::update::rollback_value(previous, "previous_dir");
    marker.from_version = HELIX_VERSION;
    marker.to_version = version;
    if (marker.install_dir.empty() || marker.previous_dir.empty()) {
        spdlog::warn("[UpdateChecker] Previous version path unknown; no rollback armed");
        return;
    }
    if (helix::update::write_rollback_file(guard_dir, helix::update::kRollbackArmedFile,
                                           helix::update::format_rollback_marker(marker))) {
        spdlog::info("[UpdateChecker] Rollback armed: v{} -> v{}, previous at {}",
                     marker.from_version, marker.to_version, marker.previous_dir);
        return;
    }
    // Nothing will restore it, and left in place it crowds the next update.
    helix::update::discard_kept_previous(marker.install_dir, marker.previous_dir);
}

bool UpdateChecker::machine_busy_on_main() {
    auto& print_state = get_printer_state().print_state();
    const bool klippy_ready =
        lv_subject_get_int(get_printer_state().network_state().get_klippy_state_subject()) ==
        static_cast<int>(KlippyState::READY);
    return job_holds_machine(print_state.get_print_lifecycle()) ||
           print_state.is_plr_snapshot_valid() || !klippy_ready;
}

bool UpdateChecker::machine_busy(const std::function<bool()>& hook) {
    if (hook) {
        return hook();
    }
    auto answer = std::make_shared<std::promise<bool>>();
    std::future<bool> result = answer->get_future();
    helix::ui::queue_update("UpdateChecker::machine_busy",
                            [answer]() { answer->set_value(machine_busy_on_main()); });
    // No answer from the main thread is not a clear "idle".
    if (result.wait_for(std::chrono::seconds(10)) != std::future_status::ready) {
        return true;
    }
    return result.get();
}
