// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "system/process_runner.h"

#include <functional>
#include <optional>
#include <string>

/**
 * @file moonraker_service.h
 * @brief Restart the Moonraker service on this host
 *
 * The only way to bring back a Moonraker that died is its service manager, and
 * which one a printer has is platform knowledge. That knowledge lives in the
 * shipped `<install>/bin/helix-moonraker-service.sh {check|restart}` and the
 * platform hook it sources (`platform_moonraker_init_script`), never here: this
 * module runs the fixed script with a fixed verb and reads its exit code.
 */
namespace helix::moonraker_service {

/// How a restart ended.
enum class Outcome {
    Restarted,   ///< The service manager accepted the restart
    Unsupported, ///< This host has no known way to restart Moonraker
    Failed,      ///< The restart command failed
    TimedOut,    ///< The restart command was killed past its deadline
};

/// helix-moonraker-service.sh's exit code for "no known way on this host".
constexpr int kExitUnsupported = 3;

/// `<install>/bin/helix-moonraker-service.sh`, or empty with no install root.
std::string script_path();

/// Seconds `check` may take: it reads a hook file and stats an init script or a unit.
constexpr int kCheckTimeoutSeconds = 10;
/// Seconds `restart` may take: an init script's stop of a dead service returns at once,
/// and a systemd restart returns once the unit has started.
constexpr int kRestartTimeoutSeconds = 60;

/// Outcome of one finished run of the script.
Outcome outcome_of(const CommandResult& result);

/// Replace how the script is run: the --test mock and unit tests. The runner gets
/// {script_path(), verb}. An empty runner restores run_process(). The cached `check`
/// answer belongs to the runner that gave it, so it is forgotten.
void set_runner(ProcessRunner runner);

/// The cached answer of `check`, or nullopt before check_support_async() answered.
std::optional<bool> restart_supported();

/// Run `check` off the UI thread once and cache the answer; @p on_done runs on the
/// main thread. A cached answer calls @p on_done straight away.
void check_support_async(std::function<void(bool supported)> on_done);

/// Run `restart` off the UI thread; @p on_done runs on the main thread with the
/// outcome and the script's output. A Restarted outcome is recorded with
/// moonraker_liveness::note_restart_requested() before @p on_done runs. A second request while one
/// runs is refused with Failed.
void restart_async(std::function<void(Outcome, const std::string& detail)> on_done);

} // namespace helix::moonraker_service
