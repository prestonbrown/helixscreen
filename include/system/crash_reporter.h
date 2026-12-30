// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

/**
 * @file crash_reporter.h
 * @brief Standalone crash reporter — sends crash data to developer on next launch
 *
 * When HelixScreen crashes, crash_handler.cpp writes config/crash.txt with signal,
 * version, uptime, and backtrace. On next startup, CrashReporter detects this file,
 * collects additional context (platform, logs, hardware info), and offers the user
 * a dialog to send the report.
 *
 * Delivery priority:
 * 1. Auto-send via CF Worker at crash.helixscreen.org → GitHub issue
 * 2. QR code with pre-filled GitHub issue URL (if no network)
 * 3. File fallback to ~/helixscreen/crash_report.txt (always)
 *
 * Independent of TelemetryManager — works without telemetry opt-in.
 */

#include "json_fwd.h"
#include "system/crash_record.h"

#include <string>
#include <vector>

/**
 * @brief Is a reported heap-snapshot age arithmetically possible?
 *
 * The snapshot is taken by the running process, so it can never be older than
 * the process itself. Bundle ED2YC336 reported an age of 120036989ms (33.3h)
 * against an uptime of 35390s (9.8h), which is not "stale" — it is impossible,
 * and every heap figure in that report was therefore meaningless.
 *
 * Two things produce it, and the raw stamps emitted alongside the age tell them
 * apart: the low 32 bits of CLOCK_MONOTONIC folding (needs ~49.7 days of
 * uptime), or the main loop's 10s refresh having genuinely stalled.
 *
 * Pure; unit-tested. `uptime_sec <= 0` means we have nothing to check against,
 * which counts as plausible rather than as a failure.
 *
 * @param age_ms     Reported heap_snapshot_age_ms
 * @param uptime_sec Reported process uptime in seconds
 */
bool heap_snapshot_age_is_plausible(long age_ms, int uptime_sec);

class CrashReporter {
  public:
    CrashReporter() = default;
    ~CrashReporter() = default;

    CrashReporter(const CrashReporter&) = delete;
    CrashReporter& operator=(const CrashReporter&) = delete;

    /**
     * @brief Initialize crash reporter with config directory
     * @param config_dir Directory containing crash.txt (e.g., "config" or temp dir for tests)
     */
    void init(const std::string& config_dir);

    /**
     * @brief Reset state for clean re-initialization (used in tests)
     */
    void shutdown();

    /**
     * @brief Check if crash.txt exists from a previous crash
     */
    bool has_crash_report() const;

    /**
     * @brief Structured crash report with all collected context
     */
    struct CrashReport {
        // From crash.txt
        int signal = 0;
        std::string signal_name;
        std::string app_version;
        std::string timestamp;
        /// "watchdog" when the supervisor wrote the record because the app could not;
        /// empty for the app's own handler.
        std::string recorded_by;
        int uptime_sec = 0;
        std::vector<std::string> backtrace;

        // Exception message (for signal 0 / EXCEPTION crashes)
        std::string exception_what;

        // glibc abort reason captured via __abort_msg on SIGABRT — e.g.
        // "free(): invalid pointer", "double free or corruption", an assertion
        // string, etc. Empty for non-SIGABRT signals and on non-glibc libcs
        // where __abort_msg doesn't exist.
        std::string abort_msg;

        // Why abort_msg may be blank on SIGABRT (issue #987): "present" (a real
        // glibc reason is in abort_msg), "empty" (glibc stored no message — a
        // bare abort()/raise or std::terminate fall-through, NOT malloc/assert/
        // fortify), or "unresolved" (__abort_msg symbol not found). Empty for
        // non-SIGABRT.
        std::string abort_msg_state;

        // std::terminate reason captured when a re-entrant terminate fell
        // through to a bare abort() (which leaves __abort_msg empty). This is
        // the reason behind an otherwise-blank SIGABRT (issue #987).
        std::string terminate_msg;
        /// The thread that threw an uncaught exception (its kernel name).
        std::string thread_name;

        // Most recent ERROR-level log lines before the crash (newest first),
        // captured by CrashErrorLogSink. Last-ditch context when neither
        // abort_msg nor terminate_msg is available (issue #987).
        std::vector<std::string> recent_errors;

        // Fault info (from siginfo_t)
        std::string fault_addr;
        int fault_code = 0;
        std::string fault_code_name;

        // Register state (from ucontext_t)
        std::string reg_pc;
        std::string reg_sp;
        std::string reg_lr; // ARM only
        std::string reg_bp; // x86_64 only

        // ASLR load base (for symbol resolution)
        std::string load_base;

        // UpdateQueue callback tag (identifies which queued callback was executing)
        std::string queue_callback;

        // LVGL event under dispatch at crash time (set by event_send_core hook).
        // event_target is a raw pointer hex string; event_code is an lv_event_code_t.
        // event_original_target differs from event_target only for bubbled events
        // (the originator's pointer); populated only when it differs from target.
        std::string event_target;
        std::string event_original_target;
        int event_code = 0;
        // "<major>.<minor>" of the LVGL the crashing binary was built against: the
        // enum event_code belongs to. Empty in records written before it was recorded.
        std::string lvgl_version;

        // Cached heap snapshot (refreshed every ~10s from main loop)
        struct HeapSnapshot {
            long age_ms = 0; // ms between snapshot capture and the crash
            // Raw stamps the age was derived from — both low 32 bits of
            // CLOCK_MONOTONIC. Present only on builds that emit them; 0 means
            // the crash predates the fields, not that the clock read zero.
            long snapshot_ts_ms = 0; // when refresh_heap_snapshot() ran
            long mono_ms_now = 0;    // clock reading taken in the signal handler
            long rss_kb = 0;
            long vsz_kb = 0;
            long arena_kb = 0;    // glibc mallinfo total arena
            long used_kb = 0;     // glibc uordblks
            long free_kb = 0;     // glibc fordblks
            long mmap_kb = 0;     // glibc hblkhd
            long lv_total_kb = 0; // LVGL internal heap total
            int lv_used_pct = 0;
            int lv_frag_pct = 0;
            long lv_free_biggest_kb = 0;
            bool present = false; // true if any heap_* was parsed
        };
        HeapSnapshot heap;

        // Breadcrumbs from the in-process ring buffer.
        // Each entry: "<monotonic_ms> <category> <subject>" (space-separated)
        std::vector<std::string> breadcrumbs;

        // Memory map (/proc/self/maps lines, for mapping addresses to libraries)
        std::vector<std::string> memory_map;

        // Stack-scanned backtrace metadata
        std::string bt_source;  // "stack_scan" if backtrace includes scanned entries
        std::string text_start; // Text segment start address
        std::string text_end;   // Text segment end address

        // Stack dump (ARM32/MIPS: 128 raw stack words for return-address scanning)
        std::string stack_base;
        std::vector<std::string> stack_dump;

        // Registers beyond pc/sp/lr/bp, from crash_handler::extra_registers()
        // Key = register name (e.g., "r0", "fp"), value = hex string
        std::vector<std::pair<std::string, std::string>> extra_registers;

        // Additional context (collected at startup, from the one
        // helix::diagnostics::collect() snapshot; the signal handler never
        // runs any of this — it only writes crash.txt)
        std::string platform;
        std::string printer_model;
        std::string klipper_version;
        std::string log_tail;
        std::string display_info;
        int ram_total_mb = 0;
        int cpu_cores = 0;
        // Which FlashForge mod tree this is ("none", "ZMOD" or "Forge-X"). One
        // platform key ("mips", "armv7") serves several boards; `board` names the board,
        // this names the mod's filesystem layout.
        std::string mod_flavor;
        std::string board; ///< helix::board::current_info().key
        // Resolved layout: where the config this process read and the cache it
        // would have used actually live, and which cascade rung won the cache.
        std::string config_dir;
        std::string cache_dir;
        std::string cache_tier; ///< "" for a fall-through rung (XDG, $HOME, /var/tmp, /tmp)

        /// What the watchdog recorded about a SIGKILL: who sent it, and the kernel's
        /// own account when the OOM killer did. Empty for any other death.
        struct KillInfo {
            std::string cause;          ///< "oom_kill_on_system", "oom_kill_in_cgroup" or "unknown"
            std::string oom_invoker;    ///< the task whose allocation invoked the OOM killer
            std::string oom_function;   ///< the work function or first frame past the allocator
            int oom_order = -1;         ///< order of the failed allocation; -1 unknown
            std::string oom_constraint; ///< "CONSTRAINT_MEMCG", "CONSTRAINT_NONE", ...
            std::string oom_memcg;      ///< the memory cgroup whose limit was hit
            long long oom_memcg_limit_kb = -1;
            long long cgroup_mem_peak_kb = -1; ///< memory.peak of the app's own cgroup
            long long peak_rss_kb = -1;
            long long mem_total_kb = -1;
            long long mem_available_kb = -1; ///< when the watchdog reaped the app
            // At the reaping too: free memory, the CMA share of it an unmovable
            // allocation cannot use, and shmem and anon use.
            long long mem_free_kb = -1;
            long long mem_cma_total_kb = -1;
            long long mem_cma_free_kb = -1;
            long long mem_shmem_kb = -1;
            long long mem_anon_kb = -1;
            /// The app's DRM drivers and the memory its GPU clients held, which RSS
            /// leaves out: the last sample before the kill and the run's largest.
            std::string gpu_drivers;
            long long gpu_mem_kb = -1;
            long long gpu_mem_peak_kb = -1;

            /// Which OOM killer the record names.
            [[nodiscard]] helix::crash_record::OomScope oom_scope() const {
                return helix::crash_record::oom_scope_from_cause(cause);
            }
            [[nodiscard]] bool is_oom() const {
                return oom_scope() != helix::crash_record::OomScope::None;
            }
        };
        KillInfo kill;

        // Share code of a debug bundle uploaded alongside this report. Empty
        // when no bundle was attached (bundle upload failed, disabled, or the
        // report is being sent via the QR-code fallback path). The worker
        // renders this as a "Debug Bundle: CODE" row in the issue body so the
        // deeper context (sanitized settings, syslog, crash history) is one
        // click away.
        std::string debug_bundle_share_code;
    };

    /**
     * @brief Collect crash data from crash.txt + system context
     * @return Populated CrashReport struct
     */
    CrashReport collect_report();

    /**
     * @brief Attempt to send crash report to CF Worker
     * @return true if report was sent successfully
     */
    bool try_auto_send(const CrashReport& report);

    /**
     * @brief Check if this crash has already been reported (client-side dedup)
     *
     * Computes a fingerprint matching the server-side formula and checks
     * CrashHistory for a previous submission with the same fingerprint.
     */
    bool is_duplicate(const CrashReport& report) const;

    /**
     * @brief Compute the fingerprint for a crash report
     *
     * Format: signal_name/app_version/backtrace[0]
     * Matches the server-side crashFingerprint() in crash-worker.
     */
    static std::string fingerprint(const CrashReport& report);

    /**
     * @brief "Killed by the kernel OOM killer (invoked by <task> in <function>, order N)"
     *
     * For a report the OOM killer explains, with whichever of the kernel's details
     * were recorded; "" for any other death. The crash worker titles its issue the
     * same way (server/crash-worker/src/index.ts#oomKillSummary).
     */
    static std::string oom_kill_summary(const CrashReport& report);

    /**
     * @brief What the OOM killer was bounded by: "memory cgroup `<path>`, limit N kB",
     *        "the whole machine", or another kernel constraint as recorded, then
     *        "; the app's cgroup peaked at N kB" when its memory.peak was read
     *
     * "" when the kernel's report was not read. The crash worker writes the same row
     * (server/crash-worker/src/oom-kill.ts#oomScopeSummary).
     */
    static std::string oom_scope_summary(const CrashReport& report);

    /**
     * @brief Generate a pre-filled GitHub issue URL (for QR code)
     *
     * URL is truncated to stay under ~2000 chars for QR code compatibility.
     */
    std::string generate_github_url(const CrashReport& report);

    /**
     * @brief Save human-readable crash report to file
     * @return true if file was written successfully
     */
    bool save_to_file(const CrashReport& report);

    /**
     * @brief Delete crash.txt after handling (prevents re-processing)
     */
    void consume_crash_file();

    /**
     * @brief Convert crash report to JSON (for CF Worker POST)
     */
    nlohmann::json report_to_json(const CrashReport& report);

    /**
     * @brief Convert crash report to human-readable text
     */
    std::string report_to_text(const CrashReport& report);

    /**
     * @brief Read the last N lines from the log file
     * @param num_lines Number of lines to read from end of file
     * @return Last N lines as a string, empty if log not found
     *
     * @note The caller typically requests a generous buffer (e.g., 500) so the
     *       report can filter out post-crash lines written by the reporting
     *       session and still retain pre-crash context (see crash report #827).
     */
    std::string get_log_tail(int num_lines = 500);

    /// Worker endpoint for auto-send
    static constexpr const char* kCrashWorkerUrl = "https://crash.helixscreen.org/v1/report";

    /// GitHub repo for issue URL generation
    static constexpr const char* GITHUB_REPO = "prestonbrown/helixscreen";

  private:
    std::string config_dir_;
    bool initialized_ = false;
    bool isolated_log_paths_ = false; ///< Test-only: skip system log search

    std::string crash_file_path() const;
    std::string report_file_path() const;

    friend class CrashReporterTestAccess;
};
