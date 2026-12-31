// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "moonraker_liveness.h"

#include <spdlog/spdlog.h>

#include <atomic>
#include <chrono>

namespace helix::moonraker_liveness {

namespace {

using Clock = std::chrono::steady_clock;

/// Clock::time_point ticks of the last restart request; 0 means none.
std::atomic<int64_t> g_restart_requested_at{0};
std::atomic<int> g_verdict{static_cast<int>(Verdict::Unknown)};
std::atomic<bool> g_prompt_closed{false};

int64_t now_ticks() {
    // Never 0, so 0 stays free to mean "never requested".
    const int64_t t = Clock::now().time_since_epoch().count();
    return t == 0 ? 1 : t;
}

} // namespace

Verdict classify(const Evidence& e) {
    if (!e.same_host) {
        // A refusal is the remote host's own answer: it is up and nothing listens on
        // the port. Silence (a timeout, no route) could be the host, the network or
        // the address, which is the prompt's existing message.
        return e.last_failure == ConnectFailureKind::Refused ? Verdict::NotRunningRemote
                                                             : Verdict::Unknown;
    }
    if (e.since_restart_request_ms >= 0 && e.since_restart_request_ms < kRequestedRestartGraceMs) {
        return Verdict::Restarting;
    }
    if (e.host_uptime_ms >= 0 && e.host_uptime_ms < kBootGraceMs) {
        return Verdict::Starting;
    }
    if (e.port_listening) {
        // Something holds the port (Moonraker bound to the LAN address only, or hung):
        // restarting the service is not the fix the prompt can promise.
        return Verdict::Unknown;
    }
    if (e.moonraker_processes > 0) {
        return Verdict::Starting;
    }
    if (e.moonraker_processes == 0) {
        return Verdict::NotRunning;
    }
    // No process table: a refusal on this host's own port is the only evidence left.
    return e.last_failure == ConnectFailureKind::Refused ? Verdict::NotRunning : Verdict::Unknown;
}

const char* verdict_name(Verdict verdict) {
    switch (verdict) {
    case Verdict::Unknown:
        return "unknown";
    case Verdict::Starting:
        return "starting";
    case Verdict::Restarting:
        return "restarting";
    case Verdict::NotRunning:
        return "not_running";
    case Verdict::NotRunningRemote:
        return "not_running_remote";
    }
    return "unknown";
}

void note_restart_requested(const char* why) {
    g_restart_requested_at.store(now_ticks(), std::memory_order_relaxed);
    spdlog::info("[MoonrakerLiveness] Moonraker restart requested ({}); not reporting it down "
                 "for {}s",
                 why ? why : "unspecified", kRequestedRestartGraceMs / 1000);
}

int64_t ms_since_restart_request() {
    const int64_t at = g_restart_requested_at.load(std::memory_order_relaxed);
    if (at == 0) {
        return -1;
    }
    const auto elapsed = Clock::duration(now_ticks() - at);
    return std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count();
}

void clear_restart_request() {
    g_restart_requested_at.store(0, std::memory_order_relaxed);
}

bool restart_expected() {
    const int64_t since = ms_since_restart_request();
    return since >= 0 && since < kRequestedRestartGraceMs;
}

void note_prompt_closed() {
    g_prompt_closed.store(true, std::memory_order_relaxed);
    spdlog::info("[MoonrakerLiveness] Moonraker-down prompt closed; not shown again this outage");
}

bool prompt_closed() {
    return g_prompt_closed.load(std::memory_order_relaxed);
}

void clear_prompt_closed() {
    g_prompt_closed.store(false, std::memory_order_relaxed);
}

Verdict current_verdict() {
    return static_cast<Verdict>(g_verdict.load(std::memory_order_relaxed));
}

void set_current_verdict(Verdict verdict) {
    g_verdict.store(static_cast<int>(verdict), std::memory_order_relaxed);
}

} // namespace helix::moonraker_liveness
