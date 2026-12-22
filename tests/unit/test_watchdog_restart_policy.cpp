// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_watchdog_restart_policy.cpp
 * @brief Unit tests for helix-watchdog exec-failure classification and restart pacing.
 *
 * helix-watchdog itself is only built for DISPLAY_BACKEND=drm/fbdev (see
 * mk/watchdog.mk), so the decisions live in the header-only
 * include/watchdog_restart_policy.h, which these tests exercise. The
 * fork/exec/waitpid plumbing in src/helix_watchdog.cpp is not reachable here.
 *
 * On a low-RAM board under swap pressure, execv() of an intact binary can return
 * ENOEXEC, which must not spend the small give-up budget.
 */

#include "watchdog_restart_policy.h"

#include <cerrno>
#include <string>

#include "../catch_amalgamated.hpp"

using namespace helix::watchdog;

TEST_CASE("An exec errno is classified, and the parent decodes it from the exit code",
          "[watchdog][restart]") {
    struct Row {
        int err;
        ExecFailureClass cls;
        int exit_code;
    };
    const auto transient = [](int err) {
        return Row{err, ExecFailureClass::TRANSIENT, kExecFailedTransientExit};
    };
    const auto permanent = [](int err) {
        return Row{err, ExecFailureClass::PERMANENT, kExecFailedPermanentExit};
    };
    // An unrecognized errno must not inherit the generous transient budget.
    const auto unknown = [](int err) {
        return Row{err, ExecFailureClass::NONE, kExecFailedUnclassifiedExit};
    };
    const Row rows[] = {
        transient(ENOEXEC), transient(ENOMEM), transient(EAGAIN), transient(ETXTBSY),
        transient(EIO),     transient(EBUSY),  permanent(ENOENT), permanent(EACCES),
        permanent(ENOTDIR), permanent(ELOOP),  permanent(EPERM),  unknown(EINVAL),
        unknown(EMFILE),    unknown(0),
    };
    for (const Row& row : rows) {
        INFO("errno " << row.err);
        CHECK(classify_exec_errno(row.err) == row.cls);
        CHECK(exec_failure_exit_code(row.err) == row.exit_code);
        CHECK(classify_child_exit_code(row.exit_code) == row.cls);
    }

    // The parent tells the three apart, and none reads as a clean exit (0), a
    // startup failure (1), the surrender signal (42) or a signal (128..159).
    CHECK(kExecFailedTransientExit != kExecFailedPermanentExit);
    CHECK(kExecFailedTransientExit != kExecFailedUnclassifiedExit);
    CHECK(kExecFailedPermanentExit != kExecFailedUnclassifiedExit);
    for (int code :
         {kExecFailedTransientExit, kExecFailedPermanentExit, kExecFailedUnclassifiedExit}) {
        INFO("reserved exit code " << code);
        CHECK(code > 1);
        CHECK(code < 128);
        CHECK(code != 42);
    }

    // A child that ran and exited non-zero is not an exec failure.
    for (int code : {0, 1, 139}) {
        CAPTURE(code);
        CHECK(classify_child_exit_code(code) == ExecFailureClass::NONE);
    }
}

TEST_CASE("Restart backoff grows exponentially and is capped", "[watchdog][restart]") {
    CHECK(restart_backoff_seconds(1) == 3);
    CHECK(restart_backoff_seconds(2) == 6);
    CHECK(restart_backoff_seconds(3) == 12);
    CHECK(restart_backoff_seconds(4) == 24);
    CHECK(restart_backoff_seconds(5) == 48);
    CHECK(restart_backoff_seconds(6) == kRestartBackoffMaxSec);
    CHECK(restart_backoff_seconds(50) == kRestartBackoffMaxSec);

    // Never regresses, never runs away, never returns a zero/negative sleep
    // (a zero sleep would busy-loop the supervisor).
    int prev = 0;
    for (int n = 0; n <= 100; ++n) {
        int d = restart_backoff_seconds(n);
        INFO("attempt " << n);
        CHECK(d > 0);
        CHECK(d <= kRestartBackoffMaxSec);
        CHECK(d >= prev);
        prev = d;
    }
}

TEST_CASE("Permanent and unclassified failures still give up quickly", "[watchdog][restart]") {
    for (auto cls : {ExecFailureClass::PERMANENT, ExecFailureClass::NONE}) {
        for (int n = 1; n <= kRestartLoopMaxFailures; ++n) {
            INFO("failure " << n);
            CHECK(decide_restart_action(cls, n, 0).action == RestartAction::RETRY_BACKOFF);
        }
        CHECK(decide_restart_action(cls, kRestartLoopMaxFailures + 1, 0).action ==
              RestartAction::GIVE_UP);
        // No cooldown reprieve for these: retrying provably cannot help.
        CHECK(decide_restart_action(cls, kRestartLoopMaxFailures + 1, 5).action ==
              RestartAction::GIVE_UP);
    }
}

TEST_CASE("Transient budget rolls into cooldown, not surrender", "[watchdog][restart]") {
    const auto cls = ExecFailureClass::TRANSIENT;

    // Last attempt inside the backoff budget.
    CHECK(decide_restart_action(cls, kTransientMaxFailures, 0).action ==
          RestartAction::RETRY_BACKOFF);

    // One past it: slow down, do not surrender.
    RestartDecision cooldown = decide_restart_action(cls, kTransientMaxFailures + 1, 0);
    CHECK(cooldown.action == RestartAction::COOLDOWN_RETRY);
    CHECK(cooldown.delay_seconds == kTransientCooldownSec);

    // Cooldown rounds are bounded but generous.
    CHECK(decide_restart_action(cls, kTransientMaxFailures + 1, kTransientMaxCooldownRounds - 1)
              .action == RestartAction::COOLDOWN_RETRY);
    CHECK(
        decide_restart_action(cls, kTransientMaxFailures + 1, kTransientMaxCooldownRounds).action ==
        RestartAction::GIVE_UP);
}

TEST_CASE("Transient policy outlasts a long calibration", "[watchdog][restart]") {
    // The trigger was a SHAPER_CALIBRATE pass on both axes; a multi-minute FFT
    // on a slower board must be survivable, so sum the wall time the policy
    // will keep trying for before it ever returns GIVE_UP.
    const auto cls = ExecFailureClass::TRANSIENT;
    long total = 0;
    int failures = 0;
    int cooldowns = 0;

    for (int i = 0; i < 5000; ++i) {
        RestartDecision d = decide_restart_action(cls, failures + 1, cooldowns);
        if (d.action == RestartAction::GIVE_UP) {
            break;
        }
        total += d.delay_seconds;
        if (d.action == RestartAction::COOLDOWN_RETRY) {
            ++cooldowns;
            failures = 0; // cooldown clears the failure window
        } else {
            ++failures;
        }
    }

    INFO("total retry window: " << total << "s across " << cooldowns << " cooldown rounds");
    CHECK(cooldowns == kTransientMaxCooldownRounds);
    CHECK(total > 60 * 60);      // at least an hour of patience
    CHECK(total < 12 * 60 * 60); // but still bounded — the loop must terminate
}

TEST_CASE("Repeated deliberate failures reach the give-up budget", "[watchdog][restart]") {
    // Each failure is paced by the backoff the one before it earned, and the
    // child's own time-to-fail adds to that gap without bound. Counting has to
    // be consecutive: any fixed window forgets earlier failures faster than the
    // backoff delivers new ones, so the budget is never spent and the watchdog
    // retries a permanently broken child forever.
    RestartFailureCounters counters;

    int count = 0;
    for (int i = 0; i <= kRestartLoopMaxFailures; ++i) {
        count = counters.record(ExecFailureClass::NONE);
    }

    REQUIRE(count > kRestartLoopMaxFailures);
    REQUIRE(decide_restart_action(ExecFailureClass::NONE, count, counters.cooldown_rounds).action ==
            RestartAction::GIVE_UP);
}

TEST_CASE("A launch that ran clears the failure history", "[watchdog][restart]") {
    RestartFailureCounters counters;
    for (int i = 0; i < kRestartLoopMaxFailures; ++i) {
        counters.record(ExecFailureClass::NONE);
    }

    counters.on_launch_succeeded();

    REQUIRE(counters.record(ExecFailureClass::NONE) == 1);
}

TEST_CASE("Transient and deliberate failures spend separate budgets", "[watchdog][restart]") {
    // A transient exec failure must not spend the small deliberate budget, and
    // a deliberate exit must not spend the transient one.
    RestartFailureCounters counters;

    for (int i = 0; i < kTransientMaxFailures; ++i) {
        counters.record(ExecFailureClass::TRANSIENT);
    }
    REQUIRE(counters.record(ExecFailureClass::NONE) == 1);

    for (int i = 0; i < kRestartLoopMaxFailures; ++i) {
        counters.record(ExecFailureClass::NONE);
    }
    REQUIRE(counters.record(ExecFailureClass::TRANSIENT) == 1);
}

TEST_CASE("Only an update restart is handed back instead of respawning in place",
          "[watchdog][restart][auto_update]") {
    struct Row {
        bool update_restart;
        const char* service_restarts;
        bool rollback_armed;
        bool handed_off;
    };
    const Row rows[] = {
        // helixscreen.service restarts on exit and re-runs ExecStartPre (#1713).
        {true, "1", false, true},
        // Nothing restarts the service, so exiting leaves a dead screen.
        {true, nullptr, false, false},
        {true, "", false, false},
        // With the rollback guard armed the launcher starts the new version.
        {true, nullptr, true, true},
        {true, "1", true, true},
        // An ordinary clean exit respawns in place.
        {false, "1", false, false},
        {false, nullptr, false, false},
        {false, "1", true, false},
        {false, nullptr, true, false},
    };
    for (const Row& row : rows) {
        CAPTURE(row.update_restart, row.rollback_armed,
                row.service_restarts ? row.service_restarts : "(unset)");
        CHECK(hand_clean_exit_to_service_manager(row.update_restart, row.service_restarts,
                                                 row.rollback_armed) == row.handed_off);
    }
}

TEST_CASE("Only a crash-loop dialog gives up on waiting, at its deadline",
          "[watchdog][crash_dialog]") {
    CHECK_FALSE(crash_loop_deadline_passed(true, 1000, 1000 + kCrashLoopDialogDeadlineMs - 1));
    CHECK(crash_loop_deadline_passed(true, 1000, 1000 + kCrashLoopDialogDeadlineMs));
    CHECK_FALSE(crash_loop_deadline_passed(false, 1000, 1000 + 10 * kCrashLoopDialogDeadlineMs));

    // The tick counter wraps between the dialog and its deadline.
    const unsigned shown = 0xFFFFFFFFu - 1000u;
    CHECK_FALSE(crash_loop_deadline_passed(true, shown, shown + 2000u));
    CHECK(crash_loop_deadline_passed(true, shown, shown + kCrashLoopDialogDeadlineMs));
}

TEST_CASE("After an OOM kill the relaunch waits until the kills stop", "[watchdog][oom_settle]") {
    using V = OomEpisode::Verdict;
    OomEpisode ep(7);

    SECTION("no further kill: quiet after the shorter first period") {
        CHECK(ep.observe(1, 7) == V::Wait);
        CHECK(ep.observe(kOomFirstQuietSec - 1, 7) == V::Wait);
        CHECK(ep.observe(kOomFirstQuietSec, 7) == V::Quiet);
        CHECK(ep.later_kills() == 0);
    }
    SECTION("a later kill restarts the quiet period from that kill") {
        // A burst: the app's kill, then another 24 s later (#2259).
        CHECK(ep.observe(24, 8) == V::Wait);
        CHECK(ep.observe(kOomQuietSec, 8) == V::Wait);
        CHECK(ep.observe(24 + kOomQuietSec - 1, 8) == V::Wait);
        CHECK(ep.observe(24 + kOomQuietSec, 8) == V::Quiet);
        CHECK(ep.later_kills() == 1);
    }
    SECTION("kills that never stop end the wait at its cap") {
        long t = 0;
        for (long long count = 8; t + 10 < kOomSettleMaxSec; ++count) {
            t += 10;
            CHECK(ep.observe(t, count) == V::Wait);
        }
        CHECK(ep.observe(kOomSettleMaxSec, 99) == V::Capped);
    }
    SECTION("an unreadable counter neither restarts nor extends the wait") {
        CHECK(ep.observe(kOomFirstQuietSec - 1, -1) == V::Wait);
        CHECK(ep.observe(kOomFirstQuietSec, -1) == V::Quiet);
        CHECK(ep.later_kills() == 0);
    }
}

TEST_CASE("An explicit rotation wins; without one each launch reads the saved one",
          "[watchdog][rotation]") {
    int reads = 0;
    int saved_value = 90;
    const auto saved = [&] {
        ++reads;
        return saved_value;
    };

    CHECK(rotation_for_launch(270, saved) == 270);
    CHECK(rotation_for_launch(270, saved) == 270);
    CHECK(reads == 0);

    CHECK(rotation_for_launch(0, saved) == 90);
    saved_value = 270;
    CHECK(rotation_for_launch(0, saved) == 270);
    saved_value = 0;
    CHECK(rotation_for_launch(0, saved) == 0);
}
