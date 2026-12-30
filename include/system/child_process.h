// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <chrono>
#include <functional>
#include <mutex>
#include <string>
#include <string_view>
#include <sys/types.h>
#include <vector>

namespace helix {

/// Where a spawned child's standard streams go; -1 is /dev/null.
struct ChildIo {
    int stdin_fd = -1;
    int stdout_fd = -1;
    int stderr_fd = -1;
};

struct ChildOptions {
    /// Look @p file up on PATH (execvp, with the app's own environment)
    /// instead of running it as given with @p envp.
    bool search_path = false;
    /// Raise the child's nice value this much above the spawning thread's,
    /// which it inherits (0 leaves it alone).
    int nice = 0;
    /// Kill the child when the thread that spawned it exits (Linux only), so
    /// a crashed app leaves no child running. A child whose app is already
    /// gone by the time it arms this exits 127 instead.
    bool die_with_parent = false;
    /// Start the child in a session and process group of its own (setsid), so
    /// a signal to the app's group misses it and kill(-pid) reaches all it starts.
    bool new_session = false;
};

/// Held by every runtime change to the process environment and by every
/// ChildEnvironment::snapshot(). musl replaces and frees environ's array on a
/// setenv(), so a copy made while another thread changes it can read freed memory.
std::mutex& environment_mutex();

/// setenv(@p name, @p value), or unsetenv(@p name) when @p value is nullptr,
/// under environment_mutex(). Every environment change made while other threads run goes
/// through it. Exempt: main()'s setenv before any thread starts, and the watchdog's forked
/// child. libc's own TZ read inside localtime_r takes no lock, so this does not cover it.
void set_process_env(const char* name, const char* value);

/// The PATH a child gets when the app runs with none.
inline constexpr const char* kDefaultChildPath =
    "/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin";

/**
 * @brief The app's environment with some variables set or removed, for a child
 *
 * Built before spawn_child(): the child of a threaded process may not call
 * setenv(), which takes libc's environment lock and allocates. The app's own
 * environment is read once, by snapshot(), and never changed.
 */
class ChildEnvironment {
  public:
    /// No variables at all.
    ChildEnvironment() = default;

    /// The app's environment as it is now, copied under environment_mutex().
    static ChildEnvironment snapshot();

    /// @p name is @p value in the child.
    void set(std::string_view name, std::string_view value);
    /// @p name is absent from the child.
    void unset(std::string_view name);
    /// The child's value of @p name, or nullptr when it has none.
    [[nodiscard]] const char* get(std::string_view name) const;

    /// Give the child kDefaultChildPath when its PATH is unset or empty: systemd
    /// services can start with none, and the tools a child runs (tar starting
    /// gzip, say) look their own helpers up on it.
    void ensure_path();
    /// @p name looked up on the child's PATH, or empty when no directory on it
    /// holds an executable of that name; never the working directory, which
    /// execvp reads into an empty PATH entry. A name with a '/' comes back as it is.
    [[nodiscard]] std::string find_program(std::string_view name) const;

    /// The envp to hand spawn_child(); valid until the next set() or unset().
    [[nodiscard]] char* const* envp();

  private:
    std::vector<std::string>::iterator find(std::string_view name);

    std::vector<std::string> vars_;
    std::vector<char*> envp_;
};

/**
 * @brief fork() and exec @p file with @p argv, as a clean process
 *
 * Until exec the child is a copy of the app, signal handlers included, so a
 * signal that ends it early must not run the app's own handler in it: every
 * signal stays blocked across the fork, and the child resets each handled one
 * to its default before unblocking. It closes every inherited fd above stderr
 * and wires its streams per @p io. @p argv and @p envp (nullptr: the app's own
 * environment) must be built before the call: the child of a threaded process
 * may not allocate.
 *
 * @return the child's pid, or -1 with errno set when the fork failed (and
 *         always on a build that cannot spawn processes)
 */
pid_t spawn_child(const char* file, const char* const* argv, char* const* envp, ChildIo io,
                  ChildOptions options = {});

enum class ChildWaitOutcome {
    Exited,     ///< The child exited on its own before the deadline
    TimedOut,   ///< The deadline passed and the child was terminated
    Cancelled,  ///< on_poll asked to stop and the child was terminated
    WaitFailed, ///< waitpid failed; the child was not signalled
};

struct ChildWaitResult {
    ChildWaitOutcome outcome = ChildWaitOutcome::WaitFailed;
    int status = 0;      ///< waitpid status of the reaped child
    bool reaped = false; ///< status is valid; the pid must never be signalled again
    bool killed = false; ///< the child outlived the SIGTERM grace and got SIGKILL
    int wait_errno = 0;  ///< errno of the failed waitpid, when one failed

    /// Exit code of a child that exited, or -1 (signalled, not reaped).
    int exit_code() const;
};

/// Wait up to @p timeout for child @p pid to exit, polling waitpid(WNOHANG)
/// every @p poll_interval, and signal nothing. Outcome is Exited (status valid),
/// TimedOut (the child still runs and stays unreaped) or WaitFailed (waitpid
/// failed; wait_errno is ECHILD for a child already reaped elsewhere). EINTR is
/// retried. Unlike terminate_and_reap() it never blocks past @p timeout, so a
/// child stuck in an uninterruptible syscall cannot wedge the caller.
ChildWaitResult wait_for_exit(pid_t pid, std::chrono::milliseconds timeout,
                              std::chrono::milliseconds poll_interval);

/// Wait for child @p pid, then end it if it outlives @p deadline.
///
/// Polls waitpid(WNOHANG) every @p poll_interval until the child exits or the
/// deadline passes. Past the deadline it sends SIGTERM, keeps polling for up to
/// @p term_grace (returning as soon as the child is reaped), and sends SIGKILL
/// only to a child still unreaped, then reaps it. A pid is never signalled after
/// it was reaped or after waitpid failed, because it may already belong to an
/// unrelated process. EINTR is retried.
///
/// @p on_poll runs before every poll, the grace period's included, so a caller
/// can drain the child's output pipe. Returning false ends the wait early and
/// terminates the child the same way a timeout does; its return value is ignored
/// during the grace period.
///
/// With @p end_group, for a child spawned with ChildOptions::new_session, both
/// signals go to its whole process group, and once the child itself is gone or
/// the grace is over SIGKILL ends whatever of the group is left. A child that
/// exits on its own leaves the rest of its group running.
ChildWaitResult terminate_and_reap(pid_t pid, std::chrono::steady_clock::time_point deadline,
                                   std::chrono::milliseconds term_grace,
                                   std::chrono::milliseconds poll_interval,
                                   const std::function<bool()>& on_poll = {},
                                   bool end_group = false);

/// run_child_capture() with this timeout waits as long as the child takes.
inline constexpr std::chrono::milliseconds kNoChildTimeout{0};

struct CaptureOptions {
    bool capture_stdout = true;
    bool capture_stderr = false;
    /// Output past this many bytes is read and dropped.
    size_t max_output = 256 * 1024;
    /// The child's environment; nullptr gives it a snapshot of the app's with
    /// a usable PATH. The program is looked up on this environment's PATH.
    ChildEnvironment* env = nullptr;
    std::chrono::milliseconds term_grace{500};
    std::chrono::milliseconds poll_interval{20};
    /// Run the child in a session of its own and end everything it started
    /// with it at a timeout or cancel (terminate_and_reap's end_group). Off
    /// for a command that may start a service, which has to outlive it.
    bool end_group = false;
    /// Runs before every poll; false ends the child (outcome Cancelled).
    std::function<bool()> keep_waiting;
};

struct ChildCapture {
    bool started = false; ///< false: no child ran, and start_errno says why
    int start_errno = 0;  ///< ENOENT when the program is on no PATH directory
    std::string output;   ///< the captured streams, interleaved as written
    ChildWaitResult wait;

    /// Exit code of a child that exited on its own, else -1.
    int exit_code() const;
};

/**
 * @brief Run @p argv to completion with no shell, collecting what it prints
 *
 * argv[0] is the program: a path, or a name looked up on PATH. The child reads
 * /dev/null, holds none of the app's other descriptors, and gets /dev/null for
 * each stream that is not captured. Past @p timeout it is ended as
 * terminate_and_reap() does it. Blocks the calling thread until then.
 */
ChildCapture run_child_capture(const std::vector<std::string>& argv,
                               std::chrono::milliseconds timeout,
                               const CaptureOptions& options = {});

} // namespace helix
