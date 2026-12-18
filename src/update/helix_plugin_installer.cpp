// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "helix_plugin_installer.h"

#include "app_globals.h"
#include "board_identity.h"
#include "config.h"
#include "core/file_io.h"
#include "core/process_table.h"
#include "helix_fs.h"
#include "helix_version.h"
#include "host_identity.h"
#include "install_provenance.h"
#include "local_plugin_installer.h"
#include "lvgl.h"
#include "memory_utils.h"
#include "moonraker_liveness.h"
#include "platform_info.h"
#include "system/child_process.h"
#include "system/moonraker_local_probe.h"
#include "system/process_runner.h"
#include "system/update_checker.h"
#include "system_settings_manager.h"
#include "version.h"
#include "wall_clock_trust.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <fcntl.h>
#include <unistd.h>
#include <vector>

#ifdef __APPLE__
#include <mach-o/dyld.h>
#endif

namespace hfs = helix::fs;

namespace helix {

// Process Execution Helpers

/**
 * @brief Wait result from wait_for_child_with_timeout()
 */
struct WaitResult {
    bool timed_out = false;
    /// The caller's cancel flag stopped it. Not a timeout: nothing was stuck.
    bool cancelled = false;
    bool error = false;
    bool spawn_failed = false;
    int exit_code = -1;
    std::string error_message;
    std::string output;
};

void log_command_output(const char* what, const std::string& output, bool succeeded) {
    for (const auto& line : script_output_lines(output)) {
        if (succeeded && line.rfind("[WARN]", 0) != 0) {
            spdlog::debug("[PluginInstaller] {}: {}", what, line);
        } else {
            spdlog::warn("[PluginInstaller] {}: {}", what, line);
        }
    }
}

static void log_script_output(const std::string& output, bool succeeded) {
    log_command_output("install.sh", output, succeeded);
}

#if !defined(ESP_PLATFORM)
// install.sh prints a handful of lines; anything past this is noise.
constexpr size_t kMaxScriptOutputBytes = 16 * 1024;

/**
 * @brief Append whatever the child has written so far; fd is non-blocking.
 */
static void drain_output(int fd, std::string& out) {
    char buf[512];
    while (true) {
        ssize_t n = read(fd, buf, sizeof(buf));
        if (n > 0) {
            if (out.size() < kMaxScriptOutputBytes) {
                out.append(buf,
                           std::min(static_cast<size_t>(n), kMaxScriptOutputBytes - out.size()));
            }
            continue;
        }
        if (n < 0 && errno == EINTR) {
            continue;
        }
        return;
    }
}

/**
 * @brief Wait for the child, draining its output, and end it at the timeout.
 *
 * @param pid Child process ID to wait for
 * @param timeout_seconds Maximum time to wait
 * @param operation_name Name for the log lines
 * @param out_fd Non-blocking read end of the child's stdout/stderr, drained
 *               while waiting so a full pipe can never stall the child
 * @param cancel When set and it turns true, the child is ended as at a timeout
 * @return WaitResult with exit code, captured output, or error info
 */
static WaitResult wait_for_child_with_timeout(pid_t pid, int timeout_seconds,
                                              const char* operation_name, int out_fd,
                                              const std::atomic<bool>* cancel) {
    constexpr auto kPollInterval = std::chrono::milliseconds(10);
    constexpr auto kTermGrace = std::chrono::milliseconds(500);
    WaitResult result;

    const ChildWaitResult wait = terminate_and_reap(
        pid, std::chrono::steady_clock::now() + std::chrono::seconds(timeout_seconds), kTermGrace,
        kPollInterval, [&] {
            drain_output(out_fd, result.output);
            return cancel == nullptr || !cancel->load();
        });
    drain_output(out_fd, result.output);

    switch (wait.outcome) {
    case ChildWaitOutcome::Exited:
        result.exit_code = wait.exit_code();
        break;
    case ChildWaitOutcome::TimedOut:
        spdlog::error("[PluginInstaller] {} timed out after {} seconds", operation_name,
                      timeout_seconds);
        result.timed_out = true;
        break;
    case ChildWaitOutcome::Cancelled:
        spdlog::warn("[PluginInstaller] {} stopped by its cancel flag", operation_name);
        result.cancelled = true;
        break;
    case ChildWaitOutcome::WaitFailed:
        result.error = true;
        result.error_message = strerror(wait.wait_errno);
        spdlog::error("[PluginInstaller] waitpid error: {}", result.error_message);
        break;
    }
    return result;
}

#endif // !ESP_PLATFORM

/**
 * @brief Run /bin/sh with @p sh_args, capturing and returning its output.
 *
 * fork/exec instead of popen(): every word reaches sh as its own argument,
 * never as a command string, so nothing inside a path is interpreted. An
 * inherited HELIX_JOB_STATE is left out of the child's environment: install.sh
 * asks Moonraker for the print state itself. The child reads /dev/null and
 * holds none of the app's other descriptors, so nothing it runs can wait on
 * the terminal or keep one of the app's sockets open.
 */
static WaitResult run_sh(const std::vector<std::string>& sh_args, int timeout_seconds,
                         const char* operation_name, const std::atomic<bool>* cancel = nullptr) {
    WaitResult result;
#if defined(ESP_PLATFORM)
    // No shell and no processes to spawn: the firmware cannot run commands.
    (void)sh_args;
    (void)timeout_seconds;
    (void)operation_name;
    (void)cancel;
    result.error = result.spawn_failed = true;
    result.error_message = "not supported on this device";
    return result;
#else
    int fds[2];
    if (pipe(fds) != 0) {
        result.error = result.spawn_failed = true;
        result.error_message = strerror(errno);
        spdlog::error("[PluginInstaller] pipe failed: {}", result.error_message);
        return result;
    }
    fcntl(fds[0], F_SETFD, FD_CLOEXEC);
    fcntl(fds[0], F_SETFL, fcntl(fds[0], F_GETFL) | O_NONBLOCK);

    // Built before the fork: the child of a threaded process may not allocate.
    auto env = ChildEnvironment::snapshot();
    env.unset("HELIX_JOB_STATE");
    std::vector<const char*> argv = {"sh"};
    for (const auto& arg : sh_args) {
        argv.push_back(arg.c_str());
    }
    argv.push_back(nullptr);
    ChildIo io;
    io.stdout_fd = fds[1];
    io.stderr_fd = fds[1];
    const pid_t pid = spawn_child("/bin/sh", argv.data(), env.envp(), io);
    if (pid < 0) {
        result.error = result.spawn_failed = true;
        result.error_message = strerror(errno);
        spdlog::error("[PluginInstaller] Fork failed: {}", result.error_message);
        close(fds[0]);
        close(fds[1]);
        return result;
    }

    close(fds[1]);
    result = wait_for_child_with_timeout(pid, timeout_seconds, operation_name, fds[0], cancel);
    close(fds[0]);
    return result;
#endif
}

/**
 * @brief Run install.sh in the given mode, capturing its output.
 *
 * Through /bin/sh, which also works when the file has no exec bit: Moonraker's
 * type:web self-update extracts the release zip with Python's zipfile, which
 * does not restore unix modes. --no-restart, unless @p no_restart is false:
 * the caller restarts Moonraker over its API.
 */
static WaitResult run_install_script(const std::string& script_path, const char* mode_flag,
                                     int timeout_seconds, const char* operation_name,
                                     bool no_restart = true) {
    // Firmware that supervises HelixScreen owns the plugin and Moonraker (#2154).
    if (firmware_supervised()) {
        spdlog::info("[PluginInstaller] {} refused: the printer's firmware manages "
                     "HelixScreen's software",
                     operation_name);
        WaitResult refused;
        refused.spawn_failed = true;
        refused.error_message = "the printer's firmware manages HelixScreen's software";
        return refused;
    }
    // Every mode may restart Moonraker, and the restart is this app's own.
    helix::moonraker_liveness::note_restart_requested(operation_name);
    std::vector<std::string> args = {script_path};
    if (no_restart) {
        args.emplace_back("--no-restart");
    }
    args.emplace_back(mode_flag);
    return run_sh(args, timeout_seconds, operation_name);
}

namespace {
CommandResult run_process_until(const std::vector<std::string>& argv, int timeout_seconds,
                                const std::atomic<bool>* cancel) {
    CommandResult out;
    if (argv.empty()) {
        return out;
    }
    // sh execs "$@": it looks the program up on PATH and passes each word as is.
    std::vector<std::string> args = {"-c", "exec \"$@\"", "sh"};
    args.insert(args.end(), argv.begin(), argv.end());
    const WaitResult result = run_sh(args, timeout_seconds, argv.front().c_str(), cancel);
    out.started = !result.spawn_failed;
    out.timed_out = result.timed_out;
    out.cancelled = result.cancelled;
    out.exit_code = result.timed_out || result.cancelled || result.error ? -1 : result.exit_code;
    out.output = result.output;
    if (result.error) {
        out.error = result.error_message;
    }
    return out;
}
} // namespace

CommandResult run_process(const std::vector<std::string>& argv, int timeout_seconds) {
    return run_process_until(argv, timeout_seconds, nullptr);
}

ProcessRunner cancellable_process_runner(const std::atomic<bool>& cancel) {
    return [&cancel](const std::vector<std::string>& argv, int timeout_seconds) {
        return run_process_until(argv, timeout_seconds, &cancel);
    };
}

ProcessRunner start_unless_cancelled(const std::atomic<bool>& cancel, ProcessRunner run) {
    return
        [&cancel, run = std::move(run)](const std::vector<std::string>& argv, int timeout_seconds) {
            if (cancel.load()) {
                CommandResult refused;
                refused.error = "cancelled before it started";
                return refused;
            }
            return run(argv, timeout_seconds);
        };
}

std::string last_output_line(const std::string& output) {
    const auto lines = script_output_lines(output);
    return lines.empty() ? std::string() : lines.back();
}

std::vector<std::string> script_output_lines(const std::string& output) {
    std::vector<std::string> lines;
    std::string line;
    auto flush = [&] {
        if (line.find_first_not_of(" \t\r") != std::string::npos) {
            lines.push_back(line);
        }
        line.clear();
    };
    for (size_t i = 0; i < output.size(); ++i) {
        const char c = output[i];
        if (c == '\033') {
            // A CSI sequence: ESC [ parameters, then a final byte in @..~
            if (i + 1 < output.size() && output[i + 1] == '[') {
                i += 2;
                while (i < output.size() && (output[i] < '@' || output[i] > '~')) {
                    ++i;
                }
            }
            continue;
        }
        if (c == '\n') {
            flush();
        } else {
            line.push_back(c);
        }
    }
    flush();
    return lines;
}

// HelixPluginInstaller Implementation

void HelixPluginInstaller::set_url_source(std::function<std::string()> source) {
    url_source_ = std::move(source);
}

std::string HelixPluginInstaller::current_websocket_url() const {
    return url_source_ ? url_source_() : std::string();
}

bool HelixPluginInstaller::has_moonraker_url() const {
    return !current_websocket_url().empty();
}

void HelixPluginInstaller::set_script_search_root(const std::string& root) {
    script_search_root_ = root;
}

void HelixPluginInstaller::set_running_exe(const std::string& exe, const std::string& probe_root) {
    running_exe_override_ = exe;
    probe_root_ = probe_root;
}

void HelixPluginInstaller::set_script_timeout_seconds(int seconds) {
    script_timeout_seconds_ = seconds;
}

void HelixPluginInstaller::set_service_definition_root(const std::string& root) {
    service_definition_root_ = root;
}

bool HelixPluginInstaller::is_local_moonraker() const {
    const std::string url = current_websocket_url();
    if (url.empty()) {
        return false;
    }

    // Canonical predicate (own hostname + interface IPs, not just loopback
    // literals) — installing into a printer whose address resolves to THIS
    // machine is exactly the local case.
    //
    // A URL that fails to parse yields an empty host, and is_loopback_literal()
    // reads empty as loopback — which would call a remote printer local. A parse
    // failure is not evidence of locality, so it is rejected here rather than in
    // the shared predicate, where an unset host does legitimately mean local.
    const std::string host = extract_host_from_websocket_url(url);
    if (host.empty()) {
        return false;
    }
    return is_moonraker_on_same_host(host);
}

LocalPluginRecipe helix_print_plugin_recipe(int install_timeout_seconds) {
    LocalPluginRecipe recipe;
    recipe.name = "HelixPrint";
    recipe.install_args = {"--no-restart", "--auto"};
    recipe.install_timeout_seconds = install_timeout_seconds;
    return recipe;
}

HelixPluginInstaller::LocalInstallJob HelixPluginInstaller::begin_local_install() {
    LocalInstallJob job;
    if (firmware_owns_plugin()) {
        spdlog::info("[PluginInstaller] Install refused: the firmware owns the plugin");
        job.refusal = {false, lv_tr("The HelixPrint plugin has to come from your printer's "
                                    "firmware, which manages HelixScreen's software.")};
        return job;
    }
    if (!is_local_moonraker()) {
        spdlog::warn("[PluginInstaller] Cannot auto-install on remote Moonraker");
        job.refusal = {false, lv_tr("Auto-install only works on local Moonraker")};
        return job;
    }

    job.script_path = get_install_script_path();
    if (job.script_path.empty()) {
        job.refusal = {false,
                       lv_tr("Install script not found. Use the remote install command instead.")};
        return job;
    }
    job.timeout_seconds = script_timeout_seconds_;
    state_.store(PluginInstallState::INSTALLING);
    return job;
}

HelixPluginInstaller::LocalInstallRun
HelixPluginInstaller::run_local_install(const LocalInstallJob& job) {
    LocalInstallRun run;
    if (job.script_path.empty()) {
        return run;
    }
    spdlog::info("[PluginInstaller] Starting local installation: {} --no-restart --auto",
                 job.script_path);

    // The plugin ships beside install.sh: nothing to fetch, no dependencies.
    LocalPluginPlan plan;
    plan.install_script = job.script_path;
    const LocalPluginResult installed =
        install_plugin_locally(helix_print_plugin_recipe(job.timeout_seconds), plan, run_process);
    run.installed = installed.outcome != LocalPluginOutcome::Failed;
    if (!run.installed) {
        run.failure = installed.failure;
    }
    return run;
}

namespace {
// install.sh --auto's exit code for a read-only Moonraker with no writable
// layer over its components (moonraker-plugin/install.sh, EXIT_INSTALL_READ_ONLY).
constexpr int kInstallExitReadOnly = 5;
} // namespace

HelixPluginInstaller::SyncInstallResult
HelixPluginInstaller::finish_local_install(const LocalInstallJob& job, const LocalInstallRun& run) {
    if (job.script_path.empty()) {
        return job.refusal;
    }
    if (run.installed) {
        state_.store(PluginInstallState::SUCCESS);
        spdlog::info("[PluginInstaller] Installation completed successfully");
        return {true, lv_tr("Plugin installed successfully.")};
    }

    state_.store(PluginInstallState::FAILED);
    const CommandResult& result = run.failure;
    if (!result.started) {
        return {false, lv_tr("Failed to start installer: ") + result.error};
    }
    if (result.timed_out) {
        spdlog::error("[PluginInstaller] Installation timed out after {} seconds",
                      job.timeout_seconds);
        return {false, lv_tr("Installation timed out. The script may be stuck.")};
    }
    if (!result.error.empty()) {
        return {false, lv_tr("Installation failed: ") + result.error};
    }
    spdlog::error("[PluginInstaller] Installation failed (exit code {})", result.exit_code);
    if (result.exit_code == kInstallExitReadOnly) {
        return {false, lv_tr("This printer's firmware keeps Moonraker read-only, so the "
                             "HelixPrint plugin cannot be installed on it.")};
    }
    return {false, lv_tr("Installation failed. Check logs for details.")};
}

namespace {
// install.sh's --uninstall / --uninstall-auto exit code for "the plugin was
// removed, but a config file was skipped or failed during the phase-tracking
// strip" (moonraker-plugin/install.sh, moonraker-plugin/strip_phase_tracking.py).
constexpr int kUninstallExitNeedsAttention = 2;
} // namespace

void HelixPluginInstaller::uninstall_local(UninstallCallback callback) {
    if (firmware_owns_plugin()) {
        spdlog::info("[PluginInstaller] Uninstall refused: the firmware owns the plugin");
        if (callback) {
            callback(UninstallOutcome::FAILED,
                     lv_tr("The HelixPrint plugin is managed by your printer's firmware."));
        }
        return;
    }
    if (!is_local_moonraker()) {
        spdlog::warn("[PluginInstaller] Cannot auto-uninstall on remote Moonraker");
        if (callback) {
            callback(UninstallOutcome::FAILED,
                     lv_tr("Auto-uninstall only works on local Moonraker"));
        }
        return;
    }

    std::string script_path = get_install_script_path();
    if (script_path.empty()) {
        if (callback) {
            callback(UninstallOutcome::FAILED, lv_tr("Uninstall script not found."));
        }
        return;
    }

    state_.store(PluginInstallState::INSTALLING);
    spdlog::info(
        "[PluginInstaller] Starting local uninstallation: {} --no-restart --uninstall-auto",
        script_path);

    WaitResult result = run_install_script(script_path, "--uninstall-auto", script_timeout_seconds_,
                                           "Uninstallation");
    log_script_output(result.output, !result.timed_out && !result.error && result.exit_code == 0);

    if (result.spawn_failed) {
        state_.store(PluginInstallState::FAILED);
        if (callback) {
            callback(UninstallOutcome::FAILED,
                     lv_tr("Failed to start uninstaller: ") + result.error_message);
        }
        return;
    }

    if (result.timed_out) {
        state_.store(PluginInstallState::FAILED);
        if (callback) {
            callback(UninstallOutcome::FAILED,
                     lv_tr("Uninstallation timed out. The script may be stuck."));
        }
        return;
    }

    if (result.error) {
        state_.store(PluginInstallState::FAILED);
        if (callback) {
            callback(UninstallOutcome::FAILED,
                     lv_tr("Uninstallation failed: ") + result.error_message);
        }
        return;
    }

    if (result.exit_code == 0) {
        state_.store(PluginInstallState::SUCCESS);
        spdlog::info("[PluginInstaller] Uninstallation completed successfully");
        if (callback) {
            callback(UninstallOutcome::SUCCESS, lv_tr("Plugin uninstalled successfully."));
        }
    } else if (result.exit_code == kUninstallExitNeedsAttention) {
        state_.store(PluginInstallState::NEEDS_ATTENTION);
        spdlog::warn("[PluginInstaller] Uninstallation removed the plugin but left a config "
                     "file needing attention (exit code {})",
                     result.exit_code);
        if (callback) {
            callback(UninstallOutcome::NEEDS_ATTENTION,
                     lv_tr("Plugin removed. A config file needs attention - check the "
                           "HelixScreen log for details."));
        }
    } else {
        state_.store(PluginInstallState::FAILED);
        spdlog::error("[PluginInstaller] Uninstallation failed (exit code {})", result.exit_code);
        if (callback) {
            callback(UninstallOutcome::FAILED,
                     lv_tr("Uninstallation failed. Check logs for details."));
        }
    }
}

namespace {
// install.sh --relink exit codes (moonraker-plugin/install.sh, EXIT_RELINK_*).
constexpr int kRelinkExitCurrent = 0;
constexpr int kRelinkExitDone = 3;
constexpr int kRelinkExitNotOurs = 4;
} // namespace

PluginLinkCheck relink_plugin(const std::string& script_path, int timeout_seconds) {
    if (script_path.empty()) {
        return PluginLinkCheck::Failed;
    }
    const WaitResult result =
        run_install_script(script_path, "--relink-owner", timeout_seconds, "Plugin relink");
    if (result.spawn_failed || result.timed_out || result.error) {
        log_script_output(result.output, false);
        return PluginLinkCheck::Failed;
    }
    switch (result.exit_code) {
    case kRelinkExitCurrent:
        log_script_output(result.output, true);
        return PluginLinkCheck::Current;
    case kRelinkExitDone:
        log_script_output(result.output, true);
        return PluginLinkCheck::Relinked;
    case kRelinkExitNotOurs:
        log_script_output(result.output, true);
        return PluginLinkCheck::NotOurs;
    default:
        log_script_output(result.output, false);
        return PluginLinkCheck::Failed;
    }
}

namespace {
// install.sh --restart-moonraker exit codes (moonraker_restart in
// moonraker-plugin/helix_print_conf.sh).
constexpr int kRestartExitDone = 0;
constexpr int kRestartExitManual = 3;
constexpr int kRestartExitHeldForPrint = 4;
constexpr int kRestartExitJobUnknown = 6;
constexpr int kRestartExitNotAnswering = 7;
constexpr int kRestartExitNoService = 8;
constexpr int kRestartExitRefused = 9;
} // namespace

PluginRestartOutcome restart_moonraker_for_plugin(const std::string& script_path,
                                                  int timeout_seconds) {
    if (script_path.empty()) {
        return PluginRestartOutcome::Failed;
    }
    const WaitResult result = run_install_script(script_path, "--restart-moonraker",
                                                 timeout_seconds, "Moonraker restart", false);
    if (result.timed_out) {
        log_script_output(result.output, false);
        return PluginRestartOutcome::TimedOut;
    }
    if (result.spawn_failed || result.error) {
        log_script_output(result.output, false);
        return PluginRestartOutcome::Failed;
    }
    switch (result.exit_code) {
    case kRestartExitDone:
        log_script_output(result.output, true);
        return PluginRestartOutcome::Restarted;
    case kRestartExitManual:
        log_script_output(result.output, false);
        return PluginRestartOutcome::NeedsManual;
    case kRestartExitHeldForPrint:
        log_script_output(result.output, true);
        return PluginRestartOutcome::HeldForPrint;
    case kRestartExitJobUnknown:
        log_script_output(result.output, false);
        return PluginRestartOutcome::JobUnknown;
    case kRestartExitNotAnswering:
        log_script_output(result.output, false);
        return PluginRestartOutcome::NotAnswering;
    case kRestartExitNoService:
        log_script_output(result.output, false);
        return PluginRestartOutcome::NoService;
    case kRestartExitRefused:
        log_script_output(result.output, false);
        return PluginRestartOutcome::Refused;
    default:
        log_script_output(result.output, false);
        return PluginRestartOutcome::Failed;
    }
}

bool plugin_restart_finished(PluginRestartOutcome outcome, bool plugin_was_loaded,
                             const std::string& process_before, const std::string& process_after) {
    if (outcome == PluginRestartOutcome::Restarted) {
        return true;
    }
    if (outcome != PluginRestartOutcome::NeedsManual || !plugin_was_loaded) {
        return false;
    }
    if (process_before.empty() && process_after.empty()) {
        return true;
    }
    return process_before != process_after;
}

std::string moonraker_process_identity(const std::string& proc_root) {
#if defined(ESP_PLATFORM)
    // The firmware has no local Moonraker and no /proc to read one from.
    (void)proc_root;
    return "";
#else
    std::vector<std::string> parts;
    for (const auto& proc : diag::select_moonraker_processes(proc::read_process_table(proc_root))) {
        if (!diag::is_moonraker_server(proc.cmdline)) {
            continue;
        }
        const std::string stat_path = proc_root + "/" + std::to_string(proc.pid) + "/stat";
        const auto stat = read_proc_stat(stat_path.c_str());
        if (!stat) {
            continue;
        }
        parts.push_back(std::to_string(proc.pid) + "@" + std::to_string(stat->start_ticks));
    }
    if (parts.empty()) {
        return "";
    }
    std::sort(parts.begin(), parts.end());
    std::string identity =
        text_io::read_file(proc_root + "/sys/kernel/random/boot_id", 64).value_or("");
    while (!identity.empty() && std::isspace(static_cast<unsigned char>(identity.back()))) {
        identity.pop_back();
    }
    for (const auto& part : parts) {
        identity += "/" + part;
    }
    return identity;
#endif
}

std::string parse_plugin_version(std::string_view text) {
    constexpr std::string_view kPrefix = "PLUGIN_VERSION = \"";
    size_t at = 0;
    while ((at = text.find(kPrefix, at)) != std::string_view::npos) {
        if (at == 0 || text[at - 1] == '\n') {
            const size_t start = at + kPrefix.size();
            const size_t end = text.find('"', start);
            const size_t eol = text.find('\n', start);
            if (end != std::string_view::npos && end < eol) {
                return std::string(text.substr(start, end - start));
            }
        }
        at += kPrefix.size();
    }
    return "";
}

bool plugin_versions_differ(const PluginSelfHealFacts& facts) {
    if (facts.reported_version.empty() || facts.bundled_version.empty()) {
        return false;
    }
    const auto reported = version::parse_version(facts.reported_version);
    const auto bundled = version::parse_version(facts.bundled_version);
    if (reported && bundled) {
        return *reported != *bundled;
    }
    return facts.reported_version != facts.bundled_version;
}

bool plugin_running_newer(const std::string& reported_version, const std::string& bundled_version) {
    const auto reported = version::parse_version(reported_version);
    const auto bundled = version::parse_version(bundled_version);
    return reported && bundled && *reported > *bundled;
}

PluginSelfHealStep decide_plugin_self_heal(const PluginSelfHealFacts& facts) {
    if (plugin_running_newer(facts.reported_version, facts.bundled_version)) {
        return PluginSelfHealStep::KeepNewer;
    }
    const bool version_differs = plugin_versions_differ(facts);
    if (!facts.local) {
        return version_differs ? PluginSelfHealStep::ReportOnly : PluginSelfHealStep::Nothing;
    }
    if (facts.link == PluginLinkCheck::Current && version_differs &&
        facts.memory.restarted_for_bundled == facts.bundled_version &&
        facts.memory.restarted_for_reported == facts.reported_version &&
        facts.memory.restarted_moonraker == facts.moonraker_process) {
        return PluginSelfHealStep::GiveUp;
    }
    if (facts.link == PluginLinkCheck::Relinked && !facts.plugin_file.empty() &&
        facts.memory.relinked_for == facts.plugin_file) {
        return PluginSelfHealStep::GiveUp;
    }
    const bool needs_restart = facts.link == PluginLinkCheck::Relinked ||
                               (facts.link == PluginLinkCheck::Current && version_differs);
    if (!needs_restart) {
        return facts.link == PluginLinkCheck::NotOurs && version_differs
                   ? PluginSelfHealStep::ReportOnly
                   : PluginSelfHealStep::Nothing;
    }
    return facts.job_holds ? PluginSelfHealStep::WaitForJob : PluginSelfHealStep::RestartNow;
}

PluginSelfHealMemory remember_plugin_self_heal(const PluginSelfHealFacts& facts,
                                               bool restart_finished) {
    PluginSelfHealMemory memory = facts.memory;
    const bool version_differs = plugin_versions_differ(facts);
    if (restart_finished) {
        if (version_differs) {
            memory.restarted_for_bundled = facts.bundled_version;
            memory.restarted_for_reported = facts.reported_version;
            memory.restarted_moonraker = facts.moonraker_process;
        }
        if (facts.link == PluginLinkCheck::Relinked) {
            memory.relinked_for = facts.plugin_file;
        }
    } else if (!version_differs) {
        memory.restarted_for_bundled.clear();
        memory.restarted_for_reported.clear();
        memory.restarted_moonraker.clear();
    }
    if (facts.link == PluginLinkCheck::Current) {
        memory.relinked_for.clear();
    }
    return memory;
}

std::string HelixPluginInstaller::bundled_plugin_file() const {
    const std::string script = get_install_script_path();
    if (script.empty()) {
        return "";
    }
    return std::string(hfs::parent_path(script)) + "/helix_print.py";
}

install_provenance::ServiceClaim HelixPluginInstaller::install_claim() const {
#if defined(ESP_PLATFORM)
    return install_provenance::ServiceClaim::NamesNoInstall;
#else
    const std::string script = get_install_script_path();
    if (script.empty()) {
        return install_provenance::ServiceClaim::NamesNoInstall;
    }
    const std::string install_root(hfs::parent_path(hfs::parent_path(script)));
    return install_provenance::service_claim(install_root, service_definition_root_);
#endif
}

std::string HelixPluginInstaller::bundled_plugin_version() const {
    const std::string plugin = bundled_plugin_file();
    if (plugin.empty()) {
        return "";
    }
    // PLUGIN_VERSION sits near the top; the rest of the file is not needed.
    const auto text = text_io::read_file(plugin, 16 * 1024);
    if (!text) {
        spdlog::warn("[PluginInstaller] Cannot read {}", plugin);
        return "";
    }
    return parse_plugin_version(*text);
}

std::string plugin_release_ref(std::string_view version) {
    if (version.empty() || version.front() < '0' || version.front() > '9') {
        return "main";
    }
    return "v" + std::string(version.substr(0, version.find('+')));
}

std::string plugin_remote_install_command(std::string_view ref) {
    // -f: an HTTP error pipes nothing into sh rather than an error page.
    const std::string r(ref);
    if (r == "main") {
        return "curl -fsSL https://raw.githubusercontent.com/prestonbrown/helixscreen/main/"
               "moonraker-plugin/remote-install.sh | sh -s -- main";
    }
    return std::string("curl -fsSL ") + UpdateChecker::kDefaultR2BaseUrl +
           "/plugin/remote-install.sh | sh -s -- " + r;
}

std::string HelixPluginInstaller::get_remote_install_command() const {
    return plugin_remote_install_command(plugin_release_ref(helix_version()));
}

std::string HelixPluginInstaller::get_install_script_path() const {
    std::vector<std::string> search_paths;
    std::string exe_dir;

    if (!script_search_root_.empty()) {
        exe_dir = script_search_root_;
        search_paths = {script_search_root_ + "/moonraker-plugin/install.sh"};
    } else {
        // The app's own install root first: it also tries the path the binary was
        // invoked by, which still names a tree whose build/ is a symlink.
        // A set executable stands for another install, so it is resolved alone.
        if (running_exe_override_.empty()) {
            const std::string app_root = app_get_install_root();
            if (!app_root.empty()) {
                search_paths.push_back(app_root + "/moonraker-plugin/install.sh");
            }
        }

        const std::string exe = running_exe();
        if (exe.empty() && search_paths.empty()) {
            return "";
        }
        exe_dir = exe.empty() ? std::string() : std::string(hfs::parent_path(exe));

        const std::string install_root =
            exe.empty() ? std::string() : board::resolve_install_root(exe, probe_root_);
        if (!install_root.empty()) {
            search_paths.push_back(install_root + "/moonraker-plugin/install.sh");
        }
        // Layouts with no install root of their own: the script beside the binary,
        // or in a share dir.
        if (!exe_dir.empty()) {
            for (const std::string& candidate :
                 {exe_dir + "/moonraker-plugin/install.sh",
                  exe_dir + "/../moonraker-plugin/install.sh",
                  exe_dir + "/../../moonraker-plugin/install.sh",
                  exe_dir + "/../share/helix/moonraker-plugin/install.sh"}) {
                search_paths.push_back(candidate);
            }
        }
        search_paths.push_back("/usr/share/helix/moonraker-plugin/install.sh");
    }

    for (const auto& candidate : search_paths) {
        if (!hfs::exists(candidate)) {
            continue;
        }
        // canonical() resolves symlinks and normalizes the path; nullopt when
        // the path is inaccessible
        auto canonical_path = hfs::canonical(candidate);
        if (!canonical_path) {
            spdlog::warn("[PluginInstaller] Failed to resolve {}: {}", candidate,
                         std::strerror(errno));
            continue;
        }

        // Security check: ensure the resolved path still points to install.sh
        // This prevents symlink attacks where a malicious symlink points elsewhere
        if (hfs::filename(*canonical_path) != "install.sh") {
            spdlog::warn("[PluginInstaller] Skipping {} - resolved to unexpected file: {}",
                         candidate, *canonical_path);
            continue;
        }

        // No exec-bit check: the script runs via /bin/sh, and a release
        // unpacked by Moonraker's zip extractor carries no unix modes.
        // A candidate already in normal form is returned as named: install.sh
        // links the plugin by the path it runs from, and a firmware package's
        // `latest` link in that path outlives the version dir an upgrade deletes.
        // One with "." or ".." elements is returned resolved.
        return hfs::lexically_normal(candidate) == candidate ? candidate : *canonical_path;
    }

    spdlog::warn("[PluginInstaller] install.sh not found below exe dir {}", exe_dir);
    return "";
}

namespace {

bool local_moonraker_loads_addons() {
#if defined(ESP_PLATFORM)
    return true;
#else
    return diag::moonraker_loads_python_addons(diag::find_moonraker_processes());
#endif
}

} // namespace

std::string HelixPluginInstaller::running_exe() const {
    if (!running_exe_override_.empty()) {
        return running_exe_override_;
    }
#ifdef __APPLE__
    char path[1024];
    uint32_t size = sizeof(path);
    if (_NSGetExecutablePath(path, &size) == 0) {
        return path;
    }
#else
    char path[1024];
    ssize_t len = readlink("/proc/self/exe", path, sizeof(path) - 1);
    if (len != -1) {
        path[len] = '\0';
        return path;
    }
#endif
    return "";
}

bool HelixPluginInstaller::firmware_owns_plugin() const {
    if (firmware_supervised()) {
        return true;
    }
    // The real path: the firmware's package dir is matched against the file it runs.
    const std::string exe = running_exe();
    return board::firmware_manages_updates(board::current(), exe.empty() ? "/proc/self/exe" : exe,
                                           probe_root_);
}

bool HelixPluginInstaller::should_prompt_install() const {
    Config* config = Config::get_instance();

    // Don't show plugin prompt until the first-run wizard is complete.
    // The prompt will be triggered when wizard completes and connects to Moonraker,
    // which fires PrintSelectPanel's connection observer.
    if (config->is_wizard_required()) {
        spdlog::debug("[PluginInstaller] Wizard not complete, deferring plugin prompt");
        return false;
    }

    if (prompt_settled_for_session_) {
        spdlog::debug("[PluginInstaller] Plugin prompt already settled this session");
        return false;
    }

    if (firmware_owns_plugin()) {
        spdlog::debug("[PluginInstaller] The firmware owns the plugin, not offering it");
        return false;
    }

    SystemSettingsManager& settings = SystemSettingsManager::instance();
    if (settings.get_plugin_install_declined()) {
        return false;
    }

    if (is_local_moonraker() && !(addon_check_ ? addon_check_() : local_moonraker_loads_addons())) {
        spdlog::debug("[PluginInstaller] This Moonraker cannot load the plugin, not offering it");
        return false;
    }

    const PluginPromptSnooze stored{settings.get_plugin_prompt_snoozed_at(),
                                    settings.get_plugin_prompt_unmeasured_starts()};
    const PluginPromptSnoozeTurn turn =
        decide_plugin_prompt_snooze(stored, read_prompt_clock(), !snooze_checked_this_start_);
    snooze_checked_this_start_ = true;
    if (turn.snooze.snoozed_at_s != stored.snoozed_at_s ||
        turn.snooze.unmeasured_starts != stored.unmeasured_starts) {
        settings.set_plugin_prompt_snooze(turn.snooze.snoozed_at_s, turn.snooze.unmeasured_starts);
    }
    if (!turn.open) {
        spdlog::debug("[PluginInstaller] Plugin prompt snoozed");
    }
    return turn.open;
}

bool HelixPluginInstaller::prompt_settled_for_session_ = false;
bool HelixPluginInstaller::snooze_checked_this_start_ = false;
HelixPluginInstaller::PromptClock HelixPluginInstaller::prompt_clock_ = nullptr;
HelixPluginInstaller::AddonCheck HelixPluginInstaller::addon_check_ = nullptr;

void HelixPluginInstaller::set_addon_check(AddonCheck check) {
    addon_check_ = check;
}

void HelixPluginInstaller::set_prompt_clock(PromptClock clock) {
    prompt_clock_ = clock;
}

int64_t HelixPluginInstaller::read_prompt_clock() {
    return prompt_clock_ ? prompt_clock_() : static_cast<int64_t>(std::time(nullptr));
}

void HelixPluginInstaller::settle_prompt_for_session() {
    prompt_settled_for_session_ = true;
}

void HelixPluginInstaller::set_install_declined() {
    SystemSettingsManager::instance().set_plugin_install_declined();
    spdlog::debug("[PluginInstaller] User declined plugin install prompt");
}

void HelixPluginInstaller::snooze_install_prompt() {
    const PluginPromptSnooze snooze = plugin_prompt_snooze_at(read_prompt_clock());
    SystemSettingsManager::instance().set_plugin_prompt_snooze(snooze.snoozed_at_s,
                                                               snooze.unmeasured_starts);
}

PluginPromptSnooze plugin_prompt_snooze_at(int64_t now_s) {
    return {wall_clock_trusted(now_s) ? now_s : kPluginPromptStampUnknown, 0};
}

PluginPromptSnoozeTurn decide_plugin_prompt_snooze(PluginPromptSnooze snooze, int64_t now_s,
                                                   bool new_start) {
    if (snooze.snoozed_at_s <= 0) {
        return {true, snooze};
    }
    const bool now_trusted = wall_clock_trusted(now_s);
    if (now_trusted && !wall_clock_trusted(snooze.snoozed_at_s)) {
        return {false, {now_s, 0}};
    }
    if (now_trusted && now_s >= snooze.snoozed_at_s) {
        if (now_s - snooze.snoozed_at_s >= kPluginPromptSnoozeSeconds) {
            return {true, snooze};
        }
        return {false, {snooze.snoozed_at_s, 0}};
    }
    if (new_start) {
        ++snooze.unmeasured_starts;
    }
    return {snooze.unmeasured_starts >= kPluginPromptMaxUnmeasuredStarts, snooze};
}

PluginInstallState HelixPluginInstaller::get_state() const {
    return state_.load();
}

bool HelixPluginInstaller::is_installing() const {
    return state_.load() == PluginInstallState::INSTALLING;
}

} // namespace helix
