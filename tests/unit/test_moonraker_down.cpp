// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_moonraker_down.cpp
 * @brief A Moonraker that died on this host: the verdict, the prompt, the restart
 *
 * Bundle 4CFDH9V3: a kernel OOM kill took Moonraker on a Snapmaker U1, nothing
 * restarted it, and for two hours the screen only retried. The verdict
 * (moonraker_liveness::classify) separates "not running" from boot, a slow start
 * and a restart this app asked for; the prompt offers Restart Moonraker only on
 * this host and only where the platform knows how; the monitor turns an outage
 * into that verdict and shows the prompt when the client has already escalated.
 */

#include "ui_change_host_modal.h"

#include "../lvgl_test_fixture.h"
#include "moonraker_down_monitor.h"
#include "moonraker_liveness.h"
#include "moonraker_service.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using helix::ConnectFailureKind;
using helix::ConnectionState;
using helix::MoonrakerDownMonitor;
using helix::moonraker_liveness::classify;
using helix::moonraker_liveness::Evidence;
using helix::moonraker_liveness::Verdict;
using helix::ui::connection_failed_prompt;
using helix::ui::ConnectionFailedPrompt;

namespace {

/// Local Moonraker gone, long after boot, nothing requested: the U1 bundle's state.
Evidence dead_local() {
    Evidence e;
    e.same_host = true;
    e.last_failure = ConnectFailureKind::Refused;
    e.moonraker_processes = 0;
    e.port_listening = false;
    e.host_uptime_ms = 144359 * 1000LL;
    return e;
}

} // namespace

TEST_CASE("Moonraker verdict: dead on this host versus boot, a slow start and a requested "
          "restart",
          "[moonraker_down]") {
    CHECK(classify(dead_local()) == Verdict::NotRunning);

    Evidence boot = dead_local();
    boot.host_uptime_ms = 40 * 1000;
    CHECK(classify(boot) == Verdict::Starting);

    Evidence starting = dead_local();
    starting.moonraker_processes = 1;
    CHECK(classify(starting) == Verdict::Starting);

    Evidence requested = dead_local();
    requested.since_restart_request_ms = 30 * 1000;
    CHECK(classify(requested) == Verdict::Restarting);
    requested.since_restart_request_ms = helix::moonraker_liveness::kRequestedRestartGraceMs;
    CHECK(classify(requested) == Verdict::NotRunning);

    // Something holds the port (Moonraker on the LAN address only): restarting is not the fix
    Evidence listening = dead_local();
    listening.port_listening = true;
    CHECK(classify(listening) == Verdict::Unknown);

    // No process table: the refusal on this host's own port decides
    Evidence no_proc = dead_local();
    no_proc.moonraker_processes = -1;
    CHECK(classify(no_proc) == Verdict::NotRunning);
    no_proc.last_failure = ConnectFailureKind::Timeout;
    CHECK(classify(no_proc) == Verdict::Unknown);
}

TEST_CASE("Moonraker verdict: a remote host refusing the port is down; silence is not",
          "[moonraker_down]") {
    Evidence remote;
    remote.same_host = false;
    remote.last_failure = ConnectFailureKind::Refused;
    CHECK(classify(remote) == Verdict::NotRunningRemote);
    remote.last_failure = ConnectFailureKind::Timeout;
    CHECK(classify(remote) == Verdict::Unknown);
}

TEST_CASE("Moonraker verdict: a restart this app requests holds the verdict back",
          "[moonraker_down]") {
    helix::moonraker_liveness::note_restart_requested("test");
    Evidence e = dead_local();
    e.since_restart_request_ms = helix::moonraker_liveness::ms_since_restart_request();
    CHECK(e.since_restart_request_ms >= 0);
    CHECK(e.since_restart_request_ms < 1000);
    CHECK(classify(e) == Verdict::Restarting);
}

TEST_CASE("Connection-failed prompt: Restart Moonraker only on this host, only where the "
          "platform knows how",
          "[moonraker_down]") {
    CHECK(connection_failed_prompt(true, Verdict::NotRunning, true) ==
          ConnectionFailedPrompt::MoonrakerDownRestart);
    CHECK(connection_failed_prompt(true, Verdict::NotRunning, false) ==
          ConnectionFailedPrompt::MoonrakerDownNoRestart);
    // Remote: the message, never the button
    CHECK(connection_failed_prompt(false, Verdict::NotRunningRemote, true) ==
          ConnectionFailedPrompt::MoonrakerDownRemote);
    CHECK(connection_failed_prompt(false, Verdict::NotRunning, true) ==
          ConnectionFailedPrompt::Unreachable);
    // Starting, restarting or unknown: today's prompt
    CHECK(connection_failed_prompt(true, Verdict::Starting, true) ==
          ConnectionFailedPrompt::Unreachable);
    CHECK(connection_failed_prompt(true, Verdict::Restarting, true) ==
          ConnectionFailedPrompt::Unreachable);
}

TEST_CASE("Moonraker restart: the script's exit code is the outcome", "[moonraker_down]") {
    using helix::moonraker_service::Outcome;
    using helix::moonraker_service::outcome_of;
    helix::CommandResult r;
    r.started = true;
    r.exit_code = 0;
    CHECK(outcome_of(r) == Outcome::Restarted);
    r.exit_code = helix::moonraker_service::kExitUnsupported;
    CHECK(outcome_of(r) == Outcome::Unsupported);
    r.exit_code = 1;
    CHECK(outcome_of(r) == Outcome::Failed);
    r.timed_out = true;
    r.exit_code = -1;
    CHECK(outcome_of(r) == Outcome::TimedOut);
    helix::CommandResult never;
    CHECK(outcome_of(never) == Outcome::Failed);
}

namespace {

class DownMonitorFixture : public LVGLTestFixture {
  public:
    DownMonitorFixture() {
        helix::moonraker_liveness::set_current_verdict(Verdict::Unknown);
        helix::moonraker_liveness::clear_prompt_closed();
        helix::moonraker_service::set_runner([this](const std::vector<std::string>& argv, int) {
            runs.push_back(argv.size() > 1 ? argv[1] : "");
            helix::CommandResult r;
            r.started = true;
            r.exit_code = exit_code.load();
            return r;
        });
    }
    ~DownMonitorFixture() override {
        monitor.reset();
        helix::moonraker_service::set_runner({});
        helix::moonraker_liveness::set_current_verdict(Verdict::Unknown);
        helix::moonraker_liveness::clear_prompt_closed();
    }

    /// Each probe answers the next of @p answers; the last one repeats.
    void make(std::vector<Evidence> answers) {
        monitor = std::make_unique<MoonrakerDownMonitor>(
            [this, answers]() -> MoonrakerDownMonitor::Probe {
                const Evidence e = answers[std::min<size_t>(probes, answers.size() - 1)];
                ++probes;
                return [e] { return e; };
            },
            [](std::function<void()> job) { job(); }, // synchronous: the probe's own thread
            [this](bool show) { presented.push_back(show); });
    }

    void step(ConnectionState state, uint32_t now_ms) {
        monitor->step(state, now_ms);
        helix::ui::UpdateQueue::instance().drain();
    }

    /// Down from @p start, then @p count probes, kProbeIntervalMs apart. Returns the
    /// time of the last.
    uint32_t probe_times(ConnectionState state, uint32_t start, int count) {
        step(state, start);
        uint32_t t = start + MoonrakerDownMonitor::kProbeAfterMs;
        for (int n = 0; n < count; ++n, t += MoonrakerDownMonitor::kProbeIntervalMs) {
            step(state, t);
        }
        return t - MoonrakerDownMonitor::kProbeIntervalMs;
    }

    std::unique_ptr<MoonrakerDownMonitor> monitor;
    std::vector<bool> presented;
    std::vector<std::string> runs;
    std::atomic<int> exit_code{0};
    size_t probes = 0;
};

Evidence starting_local() {
    Evidence e = dead_local();
    e.moonraker_processes = 1;
    return e;
}

} // namespace

TEST_CASE_METHOD(DownMonitorFixture,
                 "Moonraker down monitor: probes after 30 s down, a verdict needs 3 probes in a "
                 "row, shows the prompt once the client escalated, clears on reconnect",
                 "[moonraker_down]") {
    make({dead_local()});
    step(ConnectionState::RECONNECTING, 1000);
    step(ConnectionState::RECONNECTING, 1000 + MoonrakerDownMonitor::kProbeAfterMs - 1);
    REQUIRE(probes == 0);

    // Two probes are not a verdict; the third, still before the client's 60 s
    // escalation, is, and the escalation's own prompt reads it
    probe_times(ConnectionState::RECONNECTING, 1000, MoonrakerDownMonitor::kConfirmProbes - 1);
    REQUIRE(probes == 2);
    CHECK(monitor->verdict() == Verdict::Unknown);
    step(ConnectionState::RECONNECTING,
         1000 + MoonrakerDownMonitor::kProbeAfterMs + 2 * MoonrakerDownMonitor::kProbeIntervalMs);
    REQUIRE(probes == 3);
    CHECK(monitor->verdict() == Verdict::NotRunning);
    CHECK(helix::moonraker_liveness::current_verdict() == Verdict::NotRunning);
    CHECK(presented.empty());

    // A verdict reached after the escalation shows the prompt itself
    monitor.reset();
    probes = 0;
    make({dead_local()});
    const uint32_t t =
        probe_times(ConnectionState::FAILED, 0, MoonrakerDownMonitor::kConfirmProbes);
    REQUIRE(monitor->verdict() == Verdict::NotRunning);
    // Shown once the restart check answers, so it shows the right buttons the first time
    REQUIRE(wait_until([this] { return !presented.empty(); }));
    CHECK(presented == std::vector<bool>{true});

    step(ConnectionState::CONNECTED, t + 100);
    CHECK(monitor->verdict() == Verdict::Unknown);
    CHECK(helix::moonraker_liveness::current_verdict() == Verdict::Unknown);
    CHECK(presented == std::vector<bool>{true, false});
}

TEST_CASE_METHOD(DownMonitorFixture,
                 "Moonraker down monitor: a crash-looping Moonraker does not open and close the "
                 "prompt",
                 "[moonraker_down]") {
    // systemd Restart=always: the process comes and goes between probes
    make({dead_local(), starting_local(), dead_local(), dead_local(), starting_local(),
          dead_local(), starting_local()});
    probe_times(ConnectionState::FAILED, 0, 7);
    REQUIRE(probes == 7);
    CHECK(monitor->verdict() == Verdict::Unknown);
    CHECK(presented.empty());
}

TEST_CASE_METHOD(DownMonitorFixture,
                 "Moonraker down monitor: a slow start is not a dead Moonraker, and the restart "
                 "check runs once it is",
                 "[moonraker_down]") {
    make({starting_local()});
    probe_times(ConnectionState::FAILED, 0, MoonrakerDownMonitor::kConfirmProbes);
    CHECK(monitor->verdict() == Verdict::Starting);
    CHECK(presented.empty());
    CHECK(runs.empty());

    monitor.reset();
    probes = 0;
    make({dead_local()});
    probe_times(ConnectionState::FAILED, 0, MoonrakerDownMonitor::kConfirmProbes);
    REQUIRE(wait_until([this] { return !presented.empty(); }));
    CHECK(runs == std::vector<std::string>{"check"});
    CHECK(*helix::moonraker_service::restart_supported());
    CHECK(presented == std::vector<bool>{true});
}

TEST_CASE_METHOD(DownMonitorFixture,
                 "Moonraker down monitor: a closed prompt stays closed for the rest of the outage",
                 "[moonraker_down]") {
    // Dead, then a start that dies again: the prompt would come back
    make({dead_local(), dead_local(), dead_local(), starting_local(), starting_local(),
          starting_local(), dead_local()});
    uint32_t t = probe_times(ConnectionState::FAILED, 0, 3);
    REQUIRE(wait_until([this] { return !presented.empty(); }));
    REQUIRE(presented == std::vector<bool>{true});
    helix::moonraker_liveness::note_prompt_closed(); // the user's Close

    for (int n = 0; n < 6; ++n) {
        t += MoonrakerDownMonitor::kProbeIntervalMs;
        step(ConnectionState::FAILED, t);
    }
    REQUIRE(monitor->verdict() == Verdict::NotRunning);
    CHECK(presented == std::vector<bool>{true, false});

    // A new outage shows it again
    step(ConnectionState::CONNECTED, t + 100);
    CHECK_FALSE(helix::moonraker_liveness::prompt_closed());
    presented.clear();
    probes = 0;
    monitor.reset();
    make({dead_local()});
    probe_times(ConnectionState::FAILED, t + 200, 3);
    CHECK(presented == std::vector<bool>{true});
}

TEST_CASE_METHOD(DownMonitorFixture,
                 "Moonraker restart: only an accepted restart holds the verdict back",
                 "[moonraker_down]") {
    helix::moonraker_liveness::note_restart_requested("seed");
    wait_until([] { return false; }, 30); // so a new note would read as younger than the seed
    exit_code = 1;
    std::atomic<bool> done{false};
    const int64_t before = helix::moonraker_liveness::ms_since_restart_request();
    helix::moonraker_service::restart_async(
        [&done](helix::moonraker_service::Outcome, const std::string&) { done = true; });
    REQUIRE(wait_until([&done] { return done.load(); }));
    REQUIRE(before >= 30);
    CHECK(helix::moonraker_liveness::ms_since_restart_request() >= before);

    exit_code = 0;
    done = false;
    const auto started = std::chrono::steady_clock::now();
    helix::moonraker_service::restart_async(
        [&done](helix::moonraker_service::Outcome outcome, const std::string&) {
            CHECK(outcome == helix::moonraker_service::Outcome::Restarted);
            done = true;
        });
    REQUIRE(wait_until([&done] { return done.load(); }));
    const auto waited = std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::steady_clock::now() - started)
                            .count();
    CHECK(helix::moonraker_liveness::ms_since_restart_request() <= waited);
}
