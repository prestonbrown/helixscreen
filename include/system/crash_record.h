// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file crash_record.h
 * @brief What the crash file says about a signal, shared by the app and its watchdog
 *
 * The app's crash handler writes the full record from inside the dying process. A
 * signal it does not handle, or one that kills the process before the handler can
 * write, leaves nothing; the watchdog sees the death from outside and writes the
 * minimal record here, which crash_handler::read_crash_file() reads like any other.
 *
 * A SIGKILL (the kernel OOM killer, a supervisor's stop timeout, a `kill -9`) cannot
 * be caught at all. The watchdog records one that no intended stop explains, with
 * the memory evidence it can read unprivileged at the moment it reaps the process.
 */

#pragma once

#include <csignal>
#include <optional>
#include <string>
#include <string_view>

namespace helix::crash_record {

/// The fatal signals a crash is recorded for. SIGILL is what a jump into non-code
/// bytes raises on ARM (a zero word is `udf #0`) and what `__builtin_trap` raises on
/// 32-bit ARM and x86; SIGTRAP is `__builtin_trap` on aarch64; SIGSYS a syscall a
/// seccomp filter refuses.
inline constexpr int kCrashSignals[] = {SIGSEGV, SIGABRT, SIGBUS, SIGFPE, SIGILL, SIGTRAP, SIGSYS};

/// Whether @p sig is one of kCrashSignals: a crash, as opposed to a stop request.
bool is_crash_signal(int sig);

/// "SIGSEGV", "SIGILL", ... for kCrashSignals and "SIGKILL"; "UNKNOWN" for any other.
/// Async-signal-safe.
const char* signal_name(int sig);

/// Write a record for a process killed by @p sig into @p path, unless that process
/// wrote its own: a record modified at or after @p process_started is its fuller
/// account and stays. An older one is a previous run's leftover and is replaced.
/// @p writer names who wrote it ("watchdog"). Returns true when a record was written.
bool write_external(const std::string& path, int sig, const char* version, long timestamp,
                    const char* writer, long process_started);

/// Write @p record into @p path under write_external()'s rules: a record modified at or
/// after @p process_started stays, an older one is replaced. Returns true when written.
bool write_record_if_absent(const std::string& path, std::string_view record, long process_started);

// Deaths by signal, as the supervisor sees them

/// What the supervisor writes for a child that died.
enum class DeathRecord {
    None,        ///< an exit, a stop request, a --test child, or an explained SIGKILL
    CrashSignal, ///< one of kCrashSignals: write_external()
    Killed,      ///< a SIGKILL no intended stop explains: format_kill_record()
};

/// What the supervisor knows about a child's death when it reaps it.
struct DeathFacts {
    bool was_signaled = false;
    int signal = 0;
    bool stop_requested = false; ///< the supervisor itself was asked to stop (SIGTERM/SIGINT)
    bool update_restart = false; ///< the app left the update-restart marker before it died
    bool test_child = false;     ///< a --test child, which records nothing
};

/// A crash signal is a crash whatever else is going on. A SIGKILL is recorded unless
/// a stop the supervisor was asked for, or an update restart, explains it: those
/// escalate to SIGKILL when the app is slow to leave.
DeathRecord classify_death(const DeathFacts& facts);

/// The kernel's OOM-kill counters at one moment; -1 where a source is unreadable.
struct OomCounters {
    long long system = -1; ///< /proc/vmstat oom_kill: every OOM kill on the machine
    long long cgroup = -1; ///< oom_kill in this process's cgroup v2 memory.events
};

/// Longest task name and function name a kill record carries; the kernel's own limits
/// are 15 and about 64.
inline constexpr size_t kOomInvokerMaxChars = 32;
inline constexpr size_t kOomFunctionMaxChars = 64;
/// Highest allocation order a kill record believes (MAX_PAGE_ORDER is 10 to 13).
inline constexpr int kOomMaxOrder = 20;

/// What the kernel's OOM report says about the allocation that killed a process.
struct OomInvocation {
    std::string invoker;  ///< the task whose allocation invoked the OOM killer ("kworker/0:1")
    std::string function; ///< a kworker's work function, else the first call-trace frame past
                          ///< the allocator ("usbnet_deferred_kevent"); "" when no trace
    int order = -1;       ///< the order of the allocation that failed; -1 when unknown
};

/// Finds, in a kernel log fed one line at a time, the OOM report that ended by killing
/// one process. Holds one report's header at a time, so a whole kernel ring streams
/// through it in constant memory. The latest matching report wins.
class OomReportScanner {
  public:
    explicit OomReportScanner(long victim_pid) : victim_pid_(victim_pid) {}

    void feed(std::string_view line);

    /// The invocation of the latest report that killed the victim; nullopt when none did.
    [[nodiscard]] const std::optional<OomInvocation>& result() const {
        return result_;
    }

    /// Whether the OOM killer logged killing the victim ("Killed process <pid> ("), with
    /// or without a report header: a rate-limited kill logs that line alone.
    [[nodiscard]] bool victim_killed() const {
        return victim_killed_;
    }

    /// Seconds past a report's opening line after which a line no longer belongs to it,
    /// so a header whose report never closed is not credited to a later kill.
    static constexpr double kMaxReportSpanS = 10.0;

  private:
    long victim_pid_;
    std::optional<OomInvocation> current_;
    std::optional<double> current_stamp_s_;
    bool in_trace_ = false;
    std::optional<OomInvocation> result_;
    bool victim_killed_ = false;
};

/// Evidence about a SIGKILL death. Every field is optional: -1 or "" when unknown.
struct KillEvidence {
    long uptime_sec = -1;             ///< seconds from launch to reaping, monotonic
    long long peak_rss_kb = -1;       ///< the child's peak RSS, from wait4()'s ru_maxrss
    std::string meminfo;              ///< /proc/meminfo text when the death was seen
    std::string pressure;             ///< /proc/pressure/memory text, when the kernel has PSI
    OomCounters at_start;             ///< read just before the launch
    OomCounters at_death;             ///< read when the death was seen
    std::optional<OomInvocation> oom; ///< the kernel's report of this kill, when readable
    /// Whether the kernel log named the child as the OOM killer's victim: 1 yes, 0 the
    /// log was read and did not, -1 the log could not be read.
    int oom_victim_logged = -1;
};

/// Whether the kernel's OOM killer, not a `kill -9` or a stop timeout, sent the SIGKILL:
/// an OOM-kill counter moved during the run, and the kernel log, when readable, names
/// the child as the victim (a counter also moves for a kill of any other process).
bool killed_by_oom(const KillEvidence& evidence);

/// killed_by_oom(), by the machine-wide OOM killer rather than the app's memory cgroup:
/// the case where other processes are being killed too.
bool killed_by_system_oom(const KillEvidence& evidence);

/// The record text for a SIGKILL death: signal 9, named SIGKILL, with each piece of
/// evidence that is present as a number. kill_cause names the OOM killer only when an
/// OOM-kill counter moved during the run, and is "unknown" otherwise: a `kill -9` and a
/// stop timeout look the same from outside. The kernel's own account of the kill
/// (kill_oom_invoker, kill_oom_function, kill_oom_order) follows when it was read; its
/// task and function names are cut to a plain charset, so they can never start a line.
/// kill_oom_victim_logged records whether the kernel log named the child.
std::string format_kill_record(const KillEvidence& evidence, const char* version, long timestamp,
                               const char* writer);

/// The value N of the first "<key> N" line in @p text (/proc/vmstat, memory.events).
/// -1 when absent or not a number.
long long parse_counter(std::string_view text, std::string_view key);

/// The avg10 value of the "some" or "full" line of /proc/pressure/memory text, as its
/// decimal digits ("3.25"); "" when absent or not a plain decimal.
std::string parse_psi_avg10(std::string_view pressure, std::string_view kind);

/// The cgroup v2 directory of the process whose /proc/<pid>/cgroup reads @p proc_cgroup
/// ("/sys/fs/cgroup/system.slice/helixscreen.service"); "" when it has no v2 entry.
std::string cgroup_v2_dir(std::string_view proc_cgroup);

/// Read both OOM-kill counters for the calling process. A few small /proc and
/// /sys reads, bounded.
OomCounters read_oom_counters();

} // namespace helix::crash_record
