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
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <sys/resource.h>
#include <sys/types.h>
#include <vector>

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
/// A record that does not fit (a full or size-limited filesystem) is written again
/// without its kill_oom_report lines, so the kill's cause and numbers are never lost
/// to the report riding with them.
bool write_record_if_absent(const std::string& path, std::string_view record, long process_started);

/// "boot_id:<uuid>\n" for the boot this process runs in (/proc/sys/kernel/random/boot_id),
/// or "" where the kernel has none. Read on the first call, which must not come from a
/// signal handler; later calls only return the cached line.
const char* boot_id_line();

/// The `boot_id:` value of a crash record's text; "" when it has none.
std::string record_boot_id(std::string_view record);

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
    /// oom in the same memory.events: times this cgroup or one below it hit its memory
    /// limit. oom_kill counts every kill of a member, a machine-wide OOM's too.
    long long cgroup_limit = -1;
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
    /// What bounded the OOM: "CONSTRAINT_MEMCG" for a memory cgroup's limit,
    /// "CONSTRAINT_NONE" for the whole machine; "" when the report did not say.
    std::string constraint;
    std::string memcg; ///< the memory cgroup whose limit was hit ("/ext/firmware-config")
    long long memcg_limit_kb = -1; ///< that cgroup's limit, from the report's "memory:" line
};

/// Longest memory cgroup path a kill record carries.
inline constexpr size_t kOomMemcgMaxChars = 128;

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

    /// The lines of the report result() came from, header to "Killed process", as the
    /// kernel log printed them: Mem-Info, the free lists (CMA included) and the task
    /// table. Past kOomReportMaxLines the middle is left out and a note says how much.
    [[nodiscard]] const std::vector<std::string>& report_lines() const {
        return result_lines_;
    }

    /// Seconds past a report's opening line after which a line no longer belongs to it,
    /// so a header whose report never closed is not credited to a later kill.
    static constexpr double kMaxReportSpanS = 10.0;

  private:
    void keep_line(std::string_view line);
    std::vector<std::string> finish_lines();

    long victim_pid_;
    std::optional<OomInvocation> current_;
    std::vector<std::string> current_lines_;
    std::vector<std::string> current_tail_; ///< the newest lines past the cap
    size_t current_omitted_ = 0;
    std::vector<std::string> result_lines_;
    std::optional<double> current_stamp_s_;
    bool in_trace_ = false;
    std::optional<OomInvocation> result_;
    bool victim_killed_ = false;
};

/// Lines of one OOM report a kill record keeps. A printer's report runs 100-200 lines,
/// most of them the task table, one per process.
inline constexpr size_t kOomReportMaxLines = 400;
/// Lines kept from the end of a report longer than kOomReportMaxLines: its closing
/// `oom-kill:` and "Killed process" lines.
inline constexpr size_t kOomReportTailLines = 3;
/// Longest kernel log line a kill record keeps.
inline constexpr size_t kOomReportMaxLineChars = 240;

/// One DRM client (an open /dev/dri node) as /proc/<pid>/fdinfo/<fd> describes it.
struct DrmClientMemory {
    std::string driver;       ///< "v3d", "vc4", "panfrost", ...
    long long client_id = -1; ///< one client may sit behind several fds
    long long total_kb = -1;  ///< its buffers' memory; -1 when the driver prints none
};

/// The DRM client an fdinfo text describes; nullopt for an fd that is not a DRM node.
/// Memory is the sum of drm-resident-<region>: buffers in memory now. A driver that
/// prints none falls back to drm-total-<region>, then to the older drm-memory-<region>.
/// Values are bytes unless they say KiB, MiB or GiB.
std::optional<DrmClientMemory> parse_drm_fdinfo(std::string_view fdinfo);

/// A process's GPU memory: what its DRM clients hold, which RSS does not count.
struct GpuMemorySample {
    std::string drivers;     ///< each driver once, space-separated, sorted; "" for none
    long long total_kb = -1; ///< summed once per client; -1 when no client printed memory
};

/// @p clients folded into one sample, each client id counted once.
GpuMemorySample sum_drm_clients(const std::vector<DrmClientMemory>& clients);

/// A driver name as a kill record and the crash worker carry it: letters, digits, '_'
/// and '-' only, at most kOomInvokerMaxChars.
std::string driver_token(std::string_view driver);

/// Read @p pid's DRM clients from <proc_root>/<pid>/fd and fdinfo. Empty on a process
/// with none, or where /proc cannot be read. A /dev/dri node whose fdinfo has no
/// drm-driver line (a kernel without DRM fdinfo stats) is named by its node ("card1").
GpuMemorySample read_gpu_memory(long pid, const std::string& proc_root = "/proc");

/// How wait_for_child() ended.
enum class ChildWaitOutcome {
    Exited,        ///< the child was reaped: status and usage hold its wait4() result
    StopRequested, ///< stop_requested() turned true; the child still runs
    Error,         ///< wait4() failed for good (ECHILD, ...): error holds its errno
};

struct ChildWaitResult {
    ChildWaitOutcome outcome = ChildWaitOutcome::Error;
    int status = 0;
    struct rusage usage {};
    int error = 0;
};

/// What wait_for_child() calls while it waits.
struct ChildWaitHooks {
    /// A pidfd for the child, or -1 (no pidfd_open: a kernel before 5.3), in which case
    /// the wait blocks without samples. wait_for_child() closes it.
    std::function<int(pid_t)> open_pidfd;
    /// Called every sample_interval_ms while the child runs; false stops the sampling
    /// (the child holds no GPU), and the wait then blocks.
    std::function<bool()> sample;
    /// Checked before every wait and after every sample: a stop signal's flag.
    std::function<bool()> stop_requested;
    int sample_interval_ms = 5000;
};

/// Wait for @p child to die, reaping @p splash_pid (set to 0 once reaped) on the way,
/// and sampling the child while it runs. Signal handlers installed without SA_RESTART
/// end a blocked wait early, so a stop request is seen at once; one that lands during a
/// sample is seen right after it.
ChildWaitResult wait_for_child(pid_t child, pid_t& splash_pid, const ChildWaitHooks& hooks);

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
    /// The kernel's OOM report that killed the child (OomReportScanner::report_lines()).
    std::vector<std::string> oom_report;
    /// The child's GPU memory, sampled while it ran: a dead process's fdinfo is gone.
    std::string gpu_drivers;
    long long gpu_mem_kb = -1;      ///< the last sample before the death
    long long gpu_mem_peak_kb = -1; ///< the largest sample of the run
    /// memory.peak of the app's cgroup v2 group (the app, the watchdog and what they
    /// started) when the death was seen; -1 in the root cgroup or before Linux 5.19.
    long long cgroup_mem_peak_kb = -1;
};

/// Fold one GpuMemorySample of the running child into @p evidence.
void note_gpu_sample(KillEvidence& evidence, const GpuMemorySample& sample);

/// Whether the kernel's OOM killer, not a `kill -9` or a stop timeout, sent the SIGKILL:
/// an OOM-kill counter moved during the run, and the kernel log, when readable, names
/// the child as the victim (a counter also moves for a kill of any other process).
bool killed_by_oom(const KillEvidence& evidence);

/// Which OOM killer took the app.
enum class OomScope {
    None,   ///< not the OOM killer (killed_by_oom() is false)
    Cgroup, ///< a memory cgroup's limit: the rest of the machine has memory
    System, ///< the whole machine (or a cpuset or memory policy) ran out
};

/// The scope of an OOM kill. The kernel report's constraint decides when it was read
/// (the "Memory cgroup out of memory" kill line counts as CONSTRAINT_MEMCG). Without
/// it, the cgroup's limit-hit counter: a kill counter cannot tell, since a machine-wide
/// OOM's kill of a cgroup member moves the member's oom_kill too.
OomScope oom_scope(const KillEvidence& evidence);

/// The kill_cause text a record carries for @p scope.
const char* kill_cause_name(OomScope scope);

/// The scope a record's kill_cause names; None for "unknown", "" or any other text.
OomScope oom_scope_from_cause(std::string_view cause);

/// oom_scope() is System: the case where other processes are being killed too, so a
/// relaunch waits out the episode.
bool killed_by_system_oom(const KillEvidence& evidence);

/// The record text for a SIGKILL death: signal 9, named SIGKILL, with each piece of
/// evidence that is present as a number. kill_cause names the OOM killer only when an
/// OOM-kill counter moved during the run, oom_kill_in_cgroup or oom_kill_on_system by
/// oom_scope(), and is "unknown" otherwise: a `kill -9` and a stop timeout look the same
/// from outside. The kernel's own account of the kill (kill_oom_invoker,
/// kill_oom_function, kill_oom_order, kill_oom_constraint, kill_oom_memcg,
/// kill_oom_memcg_limit_kb) follows when it was read; its task, function and cgroup
/// names are cut to a plain charset, so they can never start a line.
/// kill_oom_victim_logged records whether the kernel log named the child. The meminfo
/// lines that tell a full machine from free memory the failed allocation could not use
/// (CMA) follow when /proc/meminfo has them, then the child's GPU memory, then the
/// kernel's report, one kill_oom_report line each, so it outlives a reboot's kernel log.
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

/// The cgroup counters of OomCounters from a cgroup v2 memory.events text.
void read_memory_events(std::string_view memory_events, OomCounters& counters);

/// A cgroup v2 memory.peak text (bytes) in kB; -1 when it is not a number.
long long parse_memory_peak_kb(std::string_view memory_peak);

/// memory.peak of the calling process's cgroup v2 group in kB; -1 where there is none.
long long read_cgroup_memory_peak_kb();

/// Read the OOM counters for the calling process. A few small /proc and
/// /sys reads, bounded.
OomCounters read_oom_counters();

} // namespace helix::crash_record
