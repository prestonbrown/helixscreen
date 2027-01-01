// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "connection_state.h"

#include <cstdint>

/**
 * @file moonraker_liveness.h
 * @brief Whether a Moonraker the app cannot reach is running at all
 *
 * A WebSocket that keeps failing says nothing about why. When Moonraker runs on
 * this host, the host itself can answer: no Moonraker process and nothing
 * listening on its port means the service is down and stays down until something
 * starts it, which on most printers nothing will. classify() turns that evidence
 * into a verdict; the connection-failed prompt words itself from the verdict and
 * offers to restart the service only for NotRunning.
 */
namespace helix::moonraker_liveness {

enum class Verdict {
    Unknown,          ///< Nothing to say beyond "unreachable"
    Starting,         ///< Booting, or a Moonraker process is up and not listening yet
    Restarting,       ///< A restart this app asked for is still in its window
    NotRunning,       ///< Moonraker on this host is not running
    NotRunningRemote, ///< The remote host answered and refused Moonraker's port
};

/// What the host knows about a Moonraker the app cannot reach.
struct Evidence {
    /// The configured Moonraker is this host.
    bool same_host = true;
    /// Why the last connect attempt failed, from the client.
    ConnectFailureKind last_failure = ConnectFailureKind::Unknown;
    /// Moonraker processes on this host; -1 when there is no process table to read.
    int moonraker_processes = -1;
    /// Something listens on Moonraker's port on any local address.
    bool port_listening = false;
    /// Host uptime; -1 when unknown.
    int64_t host_uptime_ms = -1;
    /// Time since this app last asked Moonraker to restart; -1 when it never has.
    int64_t since_restart_request_ms = -1;
};

/// Host uptime below this is boot: init may not have started Moonraker yet, and a
/// K2 cold boot brings it up 70 to 120 s in.
constexpr int64_t kBootGraceMs = 180000;

/// A restart this app asked for may leave Moonraker down this long before it counts
/// as dead: a slow board answers 10 to 40 s after a restart, and the plugin installer
/// waits 60 s.
constexpr int64_t kRequestedRestartGraceMs = 120000;

Verdict classify(const Evidence& evidence);

/// Stable lowercase name for logs.
const char* verdict_name(Verdict verdict);

/// Record that this app asked Moonraker to restart, by any route. Thread-safe.
void note_restart_requested(const char* why);

/// Milliseconds since note_restart_requested(), or -1 when it was never called.
int64_t ms_since_restart_request();

/// Forget the last request, as if none was ever made.
void clear_restart_request();

/// True within kRequestedRestartGraceMs of a restart this app asked for: a lost
/// connection is then expected, not news. Thread-safe.
bool restart_expected();

/// The user closed the Moonraker-down prompt during the current outage, so the
/// outage monitor does not show it again until the connection comes back.
/// Main thread.
void note_prompt_closed();
bool prompt_closed();
void clear_prompt_closed();

/// The verdict the app holds for the current outage; Unknown while connected.
/// Written by the outage monitor on the main thread, read by the prompt.
Verdict current_verdict();
void set_current_verdict(Verdict verdict);

} // namespace helix::moonraker_liveness
