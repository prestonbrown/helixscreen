// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "moonraker_service.h"

#include "app_globals.h"
#include "core/http_executor.h"
#include "core/update_queue.h"
#include "moonraker_liveness.h"

#include <spdlog/spdlog.h>

#include <atomic>
#include <chrono>
#include <mutex>
#include <unistd.h>
#include <vector>

namespace helix::moonraker_service {

namespace {

std::mutex g_mutex;
ProcessRunner g_runner; ///< Guarded by g_mutex; empty means run_process().
/// -1 unknown, 0 unsupported, 1 supported.
std::atomic<int> g_supported{-1};
bool g_check_running = false;                           ///< Guarded by g_mutex.
std::vector<std::function<void(bool)>> g_check_waiters; ///< Guarded by g_mutex.
std::atomic<bool> g_restart_running{false};

/// Run the script with @p verb, blocking. A missing script is a host with no known way.
CommandResult run_verb(const char* verb, int timeout_seconds) {
    ProcessRunner runner;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        runner = g_runner;
    }
    const std::string script = script_path();
    if (!runner) {
        if (script.empty() || ::access(script.c_str(), X_OK) != 0) {
            CommandResult missing;
            missing.started = true;
            missing.exit_code = kExitUnsupported;
            missing.output = script.empty() ? "no install root" : script + " is not installed";
            return missing;
        }
        runner = run_process;
    }
    return runner({script, verb}, timeout_seconds);
}

} // namespace

Outcome outcome_of(const CommandResult& result) {
    if (result.timed_out) {
        return Outcome::TimedOut;
    }
    if (!result.started) {
        return Outcome::Failed;
    }
    if (result.exit_code == 0) {
        return Outcome::Restarted;
    }
    if (result.exit_code == kExitUnsupported) {
        return Outcome::Unsupported;
    }
    return Outcome::Failed;
}

std::string script_path() {
    const std::string root = app_get_install_root();
    return root.empty() ? std::string() : root + "/bin/helix-moonraker-service.sh";
}

void set_runner(ProcessRunner runner) {
    std::lock_guard<std::mutex> lock(g_mutex);
    g_runner = std::move(runner);
    g_supported.store(-1);
}

std::optional<bool> restart_supported() {
    const int v = g_supported.load();
    if (v < 0) {
        return std::nullopt;
    }
    return v == 1;
}

void check_support_async(std::function<void(bool supported)> on_done) {
    if (const auto cached = restart_supported()) {
        if (on_done) {
            on_done(*cached);
        }
        return;
    }
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        if (on_done) {
            g_check_waiters.push_back(std::move(on_done));
        }
        if (g_check_running) {
            return; // the running check answers every waiter
        }
        g_check_running = true;
    }
    http::HttpExecutor::slow().submit([]() {
        const CommandResult result = run_verb("check", kCheckTimeoutSeconds);
        const bool supported = outcome_of(result) == Outcome::Restarted;
        spdlog::info("[MoonrakerService] Moonraker restart {} on this host (check exit {}): {}",
                     supported ? "supported" : "not supported", result.exit_code,
                     last_output_line(result.output));
        std::vector<std::function<void(bool)>> waiters;
        {
            std::lock_guard<std::mutex> lock(g_mutex);
            g_supported.store(supported ? 1 : 0);
            g_check_running = false;
            waiters.swap(g_check_waiters);
        }
        ui::queue_update("MoonrakerService::check_support",
                         [waiters = std::move(waiters), supported]() {
                             for (const auto& w : waiters) {
                                 w(supported);
                             }
                         });
    });
}

void restart_async(std::function<void(Outcome, const std::string& detail)> on_done) {
    if (g_restart_running.exchange(true)) {
        spdlog::warn("[MoonrakerService] A Moonraker restart is already running");
        if (on_done) {
            on_done(Outcome::Failed, "A restart is already running");
        }
        return;
    }
    spdlog::info("[MoonrakerService] Restarting Moonraker through {}", script_path());
    http::HttpExecutor::slow().submit([on_done = std::move(on_done)]() {
        const auto started = std::chrono::steady_clock::now();
        const CommandResult result = run_verb("restart", kRestartTimeoutSeconds);
        const Outcome outcome = outcome_of(result);
        const auto took = std::chrono::duration_cast<std::chrono::milliseconds>(
                              std::chrono::steady_clock::now() - started)
                              .count();
        log_command_output("Moonraker restart", result.output, outcome == Outcome::Restarted);
        if (outcome == Outcome::Restarted) {
            spdlog::info("[MoonrakerService] Moonraker restart accepted after {}ms", took);
            // Only an accepted restart holds the verdict back: after a failed one
            // the prompt and its button stay available.
            moonraker_liveness::note_restart_requested("Restart Moonraker");
        } else {
            spdlog::error("[MoonrakerService] Moonraker restart failed after {}ms (exit {}{}{})",
                          took, result.exit_code, result.timed_out ? ", timed out" : "",
                          result.error.empty() ? "" : ", " + result.error);
        }
        g_restart_running.store(false);
        std::string reason = last_output_line(result.output);
        if (reason.empty()) {
            reason = result.error;
        }
        ui::queue_update("MoonrakerService::restart", [on_done, outcome, reason]() {
            if (on_done) {
                on_done(outcome, reason);
            }
        });
    });
}

} // namespace helix::moonraker_service
