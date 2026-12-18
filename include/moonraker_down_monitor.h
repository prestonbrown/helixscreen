// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "async_lifetime_guard.h"
#include "connection_state.h"
#include "moonraker_liveness.h"

#include <cstdint>
#include <functional>

namespace helix {

/**
 * @brief Watches an outage and decides whether Moonraker itself is down
 *
 * Main thread only. step() is called from the app's periodic tick with the
 * client's connection state. Once the connection has been down for
 * kProbeAfterMs it gathers evidence off the UI thread every kProbeIntervalMs,
 * classifies it (moonraker_liveness::classify) and, once kConfirmProbes probes
 * in a row agree, publishes the verdict through
 * moonraker_liveness::set_current_verdict(), which the connection-failed prompt
 * reads. The client escalates an outage to that prompt after 60 s; when the
 * verdict turns NotRunning or NotRunningRemote after that (state FAILED), the
 * monitor asks for the prompt itself, unless the user closed it during this
 * outage. A restored connection clears the verdict and closes the prompt.
 */
class MoonrakerDownMonitor {
  public:
    /// Gathers evidence; runs on a worker thread.
    using Probe = std::function<moonraker_liveness::Evidence()>;
    /// Builds the probe on the main thread, where the target's host and port are read.
    using ProbeFactory = std::function<Probe()>;
    /// Runs a job off the UI thread.
    using Submit = std::function<void(std::function<void()>)>;
    /// Shows the prompt for the current verdict; closes it when @p show is false.
    using Present = std::function<void(bool show)>;

    /// Down this long before the first probe: under the client's 60 s escalation, so
    /// the first prompt already knows the verdict.
    static constexpr uint32_t kProbeAfterMs = 30000;
    static constexpr uint32_t kProbeIntervalMs = 5000;
    /// Probes in a row that must agree before a verdict changes. A crash-looping
    /// Moonraker (systemd Restart=always, RestartSec=10) alternates between a
    /// process and none; without this the prompt would open and close with it.
    static constexpr int kConfirmProbes = 3;

    MoonrakerDownMonitor(ProbeFactory make_probe, Submit submit, Present present);
    ~MoonrakerDownMonitor();

    MoonrakerDownMonitor(const MoonrakerDownMonitor&) = delete;
    MoonrakerDownMonitor& operator=(const MoonrakerDownMonitor&) = delete;

    /// Advance with the client's state at @p now_ms (a monotonic millisecond clock).
    void step(ConnectionState state, uint32_t now_ms);

    moonraker_liveness::Verdict verdict() const {
        return verdict_;
    }

  private:
    void apply(moonraker_liveness::Verdict verdict, ConnectionState state);
    void on_probe(moonraker_liveness::Verdict probed);
    void present_unless_closed();

    ProbeFactory make_probe_;
    Submit submit_;
    Present present_;
    bool down_ = false;
    uint32_t down_since_ms_ = 0;
    uint32_t last_probe_ms_ = 0;
    bool probed_ = false;
    bool probe_in_flight_ = false;
    ConnectionState last_state_ = ConnectionState::DISCONNECTED;
    moonraker_liveness::Verdict verdict_ = moonraker_liveness::Verdict::Unknown;
    moonraker_liveness::Verdict candidate_ = moonraker_liveness::Verdict::Unknown;
    int candidate_count_ = 0;
    AsyncLifetimeGuard lifetime_;
};

} // namespace helix
