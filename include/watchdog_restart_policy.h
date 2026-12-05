// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
/**
 * @file watchdog_restart_policy.h
 * @brief Pure decision logic for helix-watchdog child restart handling.
 *
 * Header-only and dependency-free so it can be unit tested on hosts where
 * helix-watchdog itself is never built (mk/watchdog.mk only produces the
 * binary for DISPLAY_BACKEND=drm/fbdev, i.e. never on macOS/SDL).
 *
 * Two questions live here:
 *
 *  1. When exec/fork fails, is the failure PERMANENT (a broken or missing
 *     install; retrying reproduces it forever) or TRANSIENT (the machine was
 *     momentarily out of memory / the binary was momentarily unreadable;
 *     retrying succeeds)? The distinction matters because the two deserve
 *     opposite responses, and the kernel already tells us which is which via
 *     errno — the caller only has to stop throwing that away.
 *
 *  2. Given a classified failure and how many have piled up, should the
 *     supervisor retry soon, retry slowly, or surrender to the service manager?
 *
 *  3. Which display rotation does each launch of helix-screen get?
 */

#ifndef HELIX_WATCHDOG_RESTART_POLICY_H
#define HELIX_WATCHDOG_RESTART_POLICY_H

#include <cerrno>

namespace helix::watchdog {

// =============================================================================
// Failure classification
// =============================================================================

/// How a failed execv()/fork() should be treated by the supervisor.
enum class ExecFailureClass {
    /// Not an exec/fork failure at all (the child ran and chose to exit non-zero).
    NONE,
    /// The install is broken: wrong path, no permission, not a directory, …
    /// Retrying reproduces the identical failure, so fail fast and loudly.
    PERMANENT,
    /// The system was momentarily unable to honour the exec: out of memory,
    /// process table full, image busy, I/O hiccup. The same binary execs fine
    /// once the pressure lifts, so retry patiently instead of surrendering.
    TRANSIENT,
};

// Reserved child exit codes used ONLY by the forked child to report why exec
// failed, plus the fork-failure path in the parent.
//
// The values must not collide with:
//   - 0                : clean exit
//   - 1                : helix-screen's own argument/startup failure exit
//   - 42               : kRestartLoopExitCode, the watchdog's own surrender code
//   - 128..159         : the crash handler's exit(128 + signum) encoding
//
// 125/126/127 sit just below the signal-encoding range and follow the POSIX
// shell convention for exec problems (126 "found but not executable",
// 127 "not found"), so they read correctly in a shell-oriented log too.
inline constexpr int kExecFailedTransientExit = 125;
inline constexpr int kExecFailedPermanentExit = 126;
inline constexpr int kExecFailedUnclassifiedExit = 127;

/// Classify an errno set by a failed execv() or fork().
inline ExecFailureClass classify_exec_errno(int err) {
    switch (err) {
    // Resource pressure or a momentarily unusable image. All of these have
    // been observed to clear on their own: ENOEXEC in particular shows up on
    // low-RAM armv7 boards when the loader cannot fault in enough of the
    // program headers to validate the image.
    case ENOEXEC:
    case ENOMEM:
    case EAGAIN:
    case ETXTBSY:
    case EIO:
    case EBUSY:
        return ExecFailureClass::TRANSIENT;

    // The path itself is wrong or forbidden. No amount of waiting fixes it.
    case ENOENT:
    case EACCES:
    case ENOTDIR:
    case ELOOP:
    case EPERM:
        return ExecFailureClass::PERMANENT;

    default:
        return ExecFailureClass::NONE;
    }
}

/// Child exit code that reports @p err back to the supervising parent.
inline int exec_failure_exit_code(int err) {
    switch (classify_exec_errno(err)) {
    case ExecFailureClass::TRANSIENT:
        return kExecFailedTransientExit;
    case ExecFailureClass::PERMANENT:
        return kExecFailedPermanentExit;
    case ExecFailureClass::NONE:
    default:
        return kExecFailedUnclassifiedExit;
    }
}

/// Recover the classification the child encoded in its exit code.
/// Any other exit code means the child actually ran, so it is not an exec
/// failure at all.
inline ExecFailureClass classify_child_exit_code(int exit_code) {
    switch (exit_code) {
    case kExecFailedTransientExit:
        return ExecFailureClass::TRANSIENT;
    case kExecFailedPermanentExit:
        return ExecFailureClass::PERMANENT;
    default:
        return ExecFailureClass::NONE;
    }
}

/// Short, log-friendly name for a classification.
inline const char* exec_failure_class_name(ExecFailureClass cls) {
    switch (cls) {
    case ExecFailureClass::TRANSIENT:
        return "transient";
    case ExecFailureClass::PERMANENT:
        return "permanent";
    case ExecFailureClass::NONE:
    default:
        return "unclassified";
    }
}

// =============================================================================
// Restart pacing
// =============================================================================

/// First retry delay. Doubles on each consecutive failure.
inline constexpr int kRestartBackoffBaseSec = 3;
/// Ceiling for the doubling sequence: 3, 6, 12, 24, 48, 60, 60, …
inline constexpr int kRestartBackoffMaxSec = 60;

/// Consecutive TRANSIENT exec/fork failures tolerated at the backoff cadence
/// before dropping to the slow cooldown cadence. With the backoff above this
/// spans roughly 16 minutes, which comfortably outlasts an input-shaper FFT on
/// a low-RAM board (the pressure window that produces ENOEXEC in the first
/// place).
inline constexpr int kTransientMaxFailures = 20;
/// Delay between cooldown rounds once the backoff budget is spent.
inline constexpr int kTransientCooldownSec = 60;
/// Cooldown rounds before the supervisor finally surrenders. Each round starts
/// the backoff budget over, so a round is one cooldown plus a fresh ~16-minute
/// backoff sweep and ten of them span roughly three hours. Deliberately
/// generous: the alternative outcome is a black screen until the user reboots,
/// which is strictly worse than a supervisor that keeps quietly trying — but
/// still bounded, so a genuinely dead install eventually reaches the service
/// manager instead of retrying forever.
inline constexpr int kTransientMaxCooldownRounds = 10;

/// Delay before the Nth consecutive retry (N counted from 1).
inline int restart_backoff_seconds(int consecutive_failures) {
    if (consecutive_failures < 1) {
        consecutive_failures = 1;
    }
    long delay = kRestartBackoffBaseSec;
    for (int i = 1; i < consecutive_failures; ++i) {
        if (delay >= kRestartBackoffMaxSec) {
            break;
        }
        delay *= 2;
    }
    return delay > kRestartBackoffMaxSec ? kRestartBackoffMaxSec : static_cast<int>(delay);
}

/// What the supervisor should do after a failed child launch.
enum class RestartAction {
    /// Sleep for the (exponentially growing) backoff, then relaunch.
    RETRY_BACKOFF,
    /// Backoff budget spent: sleep a long fixed cooldown, reset the failure
    /// counter, and relaunch. Consumes one cooldown round.
    COOLDOWN_RETRY,
    /// Out of options — exit with kRestartLoopExitCode so the service
    /// manager (or a human) sees the failure.
    GIVE_UP,
};

struct RestartDecision {
    RestartAction action = RestartAction::RETRY_BACKOFF;
    int delay_seconds = kRestartBackoffBaseSec;
};

/// Failure budget for non-transient failures: deliberate non-zero exits
/// ("another instance is already running", config validation, missing shared
/// library) and PERMANENT exec failures. These do not resolve by retrying, so
/// the budget stays small and the supervisor gives up quickly.
inline constexpr int kRestartLoopMaxFailures = 5;

/**
 * @brief Consecutive launch-failure counters feeding decide_restart_action().
 *
 * Counting is consecutive, never windowed. The restart backoff spaces failures
 * further apart as they accumulate, and the child's own time-to-fail adds to
 * every gap without bound, so any fixed window forgets earlier failures faster
 * than the backoff delivers new ones and the budget is never spent. A launch
 * that actually ran clears the history instead.
 *
 * The two budgets are separate so a transient exec failure cannot spend the
 * small deliberate-failure budget and strand the user at a black screen.
 */
struct RestartFailureCounters {
    int transient = 0;
    int deliberate = 0;
    int cooldown_rounds = 0;

    /// Record one failed launch. Returns the count for @p cls including this
    /// one, ready to hand to decide_restart_action().
    int record(ExecFailureClass cls) {
        if (cls == ExecFailureClass::TRANSIENT) {
            return ++transient;
        }
        // A deliberate exit proves the binary ran, so no exec squeeze is in
        // progress and the transient pressure history is stale.
        transient = 0;
        cooldown_rounds = 0;
        return ++deliberate;
    }

    /// A launch that ran, whether it exited cleanly or crashed afterwards,
    /// clears every budget: whatever was blocking startup is gone.
    void on_launch_succeeded() {
        transient = 0;
        deliberate = 0;
        cooldown_rounds = 0;
    }
};

/**
 * @brief Decide how to respond to a failed child launch.
 *
 * @param cls                   Classification of this failure.
 * @param consecutive_failures  Consecutive failures of this class including
 *                              this one, as counted by RestartFailureCounters.
 * @param cooldown_rounds_used  Cooldown rounds already consumed (TRANSIENT only).
 */
inline RestartDecision decide_restart_action(ExecFailureClass cls, int consecutive_failures,
                                             int cooldown_rounds_used) {
    RestartDecision decision;

    if (cls == ExecFailureClass::TRANSIENT) {
        if (consecutive_failures <= kTransientMaxFailures) {
            decision.action = RestartAction::RETRY_BACKOFF;
            decision.delay_seconds = restart_backoff_seconds(consecutive_failures);
            return decision;
        }
        if (cooldown_rounds_used < kTransientMaxCooldownRounds) {
            decision.action = RestartAction::COOLDOWN_RETRY;
            decision.delay_seconds = kTransientCooldownSec;
            return decision;
        }
        decision.action = RestartAction::GIVE_UP;
        decision.delay_seconds = 0;
        return decision;
    }

    if (consecutive_failures > kRestartLoopMaxFailures) {
        decision.action = RestartAction::GIVE_UP;
        decision.delay_seconds = 0;
        return decision;
    }

    decision.action = RestartAction::RETRY_BACKOFF;
    decision.delay_seconds = restart_backoff_seconds(consecutive_failures);
    return decision;
}

// =============================================================================
// Clean exits
// =============================================================================

/**
 * @brief Whether a clean child exit should end the watchdog instead of respawning.
 *
 * An update replaces the install dir, and under systemd the root-privileged
 * unit refresh (helixscreen.service's ExecStartPre) only runs when the service
 * itself restarts. Respawning the child inside the running service skips it,
 * so a release's unit changes never reach the machine until a reboot
 * (prestonbrown/helixscreen#1713). Exiting lets Restart=always restart the
 * whole service.
 *
 * Only a service manager that restarts on a clean exit can take that over, so
 * the unit has to say so: helixscreen.service sets HELIX_SERVICE_RESTARTS
 * beside Restart=always. INVOCATION_ID is not enough, because systemd also sets
 * it for an init script wrapped by systemd-sysv-generator, whose unit does not
 * restart. Every other clean exit respawns in place.
 *
 * An automatic install that armed helix-launcher.sh's rollback guard (#1304)
 * exits too, under any service manager: the launcher starts the new version
 * under the guard, which a respawn in place would skip.
 *
 * @param was_update_restart  The child left the update-restart marker.
 * @param service_restarts    getenv("HELIX_SERVICE_RESTARTS").
 * @param rollback_armed      The launcher's rollback marker is present.
 */
inline bool hand_clean_exit_to_service_manager(bool was_update_restart,
                                               const char* service_restarts,
                                               bool rollback_armed = false) {
    if (!was_update_restart) {
        return false;
    }
    return rollback_armed || (service_restarts != nullptr && service_restarts[0] != '\0');
}

// =============================================================================
// Rotation
// =============================================================================

/**
 * @brief Rotation in degrees for one launch of helix-screen and its splash.
 *
 * An explicit `-r` holds for the watchdog's whole lifetime. Without one, the
 * saved setting is read again for every launch: changing the rotation in
 * Settings restarts helix-screen through this supervisor, not the supervisor
 * itself, and helix-screen's `--rotate` outranks its own settings.json.
 *
 * @param cli_rotation  The watchdog's `-r` value, 0 when none was given.
 * @param read_saved    Returns the saved /display/rotate (read_config_rotation()).
 */
template <typename ReadSaved>
inline int rotation_for_launch(int cli_rotation, ReadSaved read_saved) {
    return cli_rotation != 0 ? cli_rotation : read_saved();
}

// =============================================================================
// Crash-loop dialog deadline
// =============================================================================

/// How long the crash-loop dialog waits before starting Safe Mode by itself. A
/// tap does not extend it: the panel may be showing a screen nobody can use.
inline constexpr unsigned kCrashLoopDialogDeadlineMs = 120000;

/// Whether the crash dialog should stop waiting and start Safe Mode.
/// Unsigned subtraction keeps this right across a tick counter wrap.
inline bool crash_loop_deadline_passed(bool crash_loop_detected, unsigned shown_at_ms,
                                       unsigned now_ms) {
    return crash_loop_detected && now_ms - shown_at_ms >= kCrashLoopDialogDeadlineMs;
}

// =============================================================================
// Waiting out an OOM episode
// =============================================================================

/// Seconds with no new OOM kill on the machine before the app is relaunched after
/// the OOM killer took it. Kills come in bursts tens of seconds apart, because the
/// first victim rarely frees what the failing allocation needs (#2259), and a
/// relaunch inside the burst is the next victim. kOomFirstQuietSec applies while the
/// app's kill is the only one; once another follows, the burst is known to be
/// running and kOomQuietSec applies from the latest kill.
inline constexpr int kOomFirstQuietSec = 30;
inline constexpr int kOomQuietSec = 45;
/// Longest wait, from the death, before relaunching whatever the kills are doing.
inline constexpr int kOomSettleMaxSec = 180;

/// The machine's OOM kills after the one that took the app, read once a second.
class OomEpisode {
  public:
    enum class Verdict {
        Wait,   ///< a kill too recent to call the episode over
        Quiet,  ///< kOomQuietSec with no new kill
        Capped, ///< kOomSettleMaxSec since the death
    };

    /// @p count_at_death: /proc/vmstat oom_kill when the death was seen.
    explicit OomEpisode(long long count_at_death) : last_count_(count_at_death) {}

    /// One reading of the system's oom_kill counter (-1 when unreadable), taken
    /// @p since_death_sec seconds after the death.
    Verdict observe(long since_death_sec, long long count) {
        if (count >= 0 && (last_count_ < 0 || count > last_count_)) {
            if (last_count_ >= 0) {
                later_kills_ += count - last_count_;
                last_kill_sec_ = since_death_sec;
            }
            last_count_ = count;
        }
        if (since_death_sec >= kOomSettleMaxSec) {
            return Verdict::Capped;
        }
        const int quiet = later_kills_ > 0 ? kOomQuietSec : kOomFirstQuietSec;
        return since_death_sec - last_kill_sec_ >= quiet ? Verdict::Quiet : Verdict::Wait;
    }

    /// OOM kills seen after the app's.
    [[nodiscard]] long long later_kills() const {
        return later_kills_;
    }

  private:
    long long last_count_;
    long last_kill_sec_ = 0;
    long long later_kills_ = 0;
};

} // namespace helix::watchdog

#endif // HELIX_WATCHDOG_RESTART_POLICY_H
