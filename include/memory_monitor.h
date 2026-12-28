// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
/**
 * @file memory_monitor.h
 * @brief Background thread that samples memory usage and evaluates pressure thresholds
 *
 * Periodically reads /proc/self/status (Linux) and logs RSS, VmSize, etc.
 * Evaluates device-tier-aware thresholds and fires callbacks on breach.
 *
 * Usage:
 *   MemoryMonitor::instance().start();  // Start monitoring
 *   MemoryMonitor::instance().set_warning_callback(fn);  // Wire telemetry
 *   MemoryMonitor::instance().stop();   // Stop monitoring
 */

#pragma once

#include "main_loop_heartbeat.h"
#include "memory_utils.h"

#include <spdlog/common.h>

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace helix {

/**
 * @brief Memory pressure level based on threshold evaluation
 */
enum class MemoryPressureLevel { none, elevated, warning, critical };

/**
 * @brief Device-tier-aware memory thresholds
 */
struct MemoryThresholds {
    size_t warn_rss_kb = 0;
    size_t critical_rss_kb = 0;
    size_t warn_available_kb = 0;
    size_t critical_available_kb = 0;
    size_t growth_5min_kb = 0; ///< Max acceptable RSS growth over 5 minutes

    size_t clear_warn_rss_kb = 0;
    size_t clear_critical_rss_kb = 0;
    size_t clear_warn_available_kb = 0;
    size_t clear_critical_available_kb = 0;

    /// How long available memory may sit in the warning band before the level
    /// escalates to critical.
    ///
    /// A device whose idle free memory falls between warn_available_kb and
    /// critical_available_kb is in warning permanently and reaches critical
    /// only by running out, so every responder gated at critical never runs.
    /// A dip that does not recover is not a dip. Only low available memory
    /// escalates: an RSS warning with ample free memory is our footprint, not
    /// pressure, and holding it does not make it critical.
    uint32_t sustained_warning_secs_to_critical = 60;

    /// Free arena growth the periodic heap trim answers (should_trim_heap_periodically).
    size_t heap_trim_free_bytes = kHeapTrimFreeThresholdBytes;

    /// Build thresholds appropriate for the device tier
    static MemoryThresholds for_device(const MemoryInfo& info);
};

/// What the monitor last reported, so a level held steady is reported once.
struct MemoryReportState {
    MemoryPressureLevel level = MemoryPressureLevel::none;
    size_t rss_kb = 0; ///< RSS at the last report (or at the last drop in level)
};

/**
 * @brief Memory usage snapshot
 */
struct MemoryStats {
    size_t vm_size_kb = 0; ///< Virtual memory size (total mapped)
    size_t vm_rss_kb = 0;  ///< Resident set size (actual RAM)
    size_t vm_data_kb = 0; ///< Data + stack
    size_t vm_swap_kb = 0; ///< Swapped out memory
    size_t vm_peak_kb = 0; ///< Peak virtual memory
    size_t vm_hwm_kb = 0;  ///< Peak RSS (high water mark)
};

/**
 * @brief Data emitted when a memory pressure threshold is breached
 */
struct MemoryWarningEvent {
    MemoryPressureLevel level = MemoryPressureLevel::none;
    std::string reason;
    std::string reason_code; ///< stable id of the cause; see memory_pressure_cause_code()
    MemoryStats stats;
    MemoryInfo system_info;
    int64_t growth_5min_kb = 0;
    SmapsRollup smaps;
};

/**
 * @brief Background memory monitoring thread with threshold evaluation
 *
 * Singleton that periodically samples memory usage, evaluates pressure
 * thresholds, and fires callbacks when limits are breached. Its 30 s deep
 * sample also returns stranded free heap to the OS (trim_stranded_heap).
 * Only active on Linux (reads /proc/self/status).
 */
class MemoryMonitor {
  public:
    using WarningCallback = std::function<void(const MemoryWarningEvent&)>;

    static MemoryMonitor& instance();

    /**
     * @brief Start the monitoring thread
     * @param interval_ms Sampling interval in milliseconds (default: 5000ms)
     */
    void start(int interval_ms = 5000);

    /**
     * @brief Stop the monitoring thread
     */
    void stop();

    /**
     * @brief Check if monitoring is active
     */
    bool is_running() const {
        return running_.load();
    }

    /**
     * @brief Get current memory stats (can be called from any thread)
     */
    static MemoryStats get_current_stats();

    /**
     * @brief Log current memory stats immediately (useful for specific events)
     * @param context Optional context string to include in log
     * @param level Log level (default: TRACE for backward compat with periodic loop callers)
     */
    static void log_now(const char* context = nullptr,
                        spdlog::level::level_enum level = spdlog::level::trace);

    /**
     * @brief Set callback for memory pressure warnings
     *
     * Called from the monitor thread when a threshold is breached.
     * Rate-limited to at most once per level per 5 minutes.
     */
    void set_warning_callback(WarningCallback cb);

    /// Unique ID for a registered pressure responder
    using PressureResponderId = uint32_t;

    /**
     * @brief Register a pressure responder callback
     *
     * Called from the monitor thread when a threshold is breached.
     * Responders receive only the pressure level (not full diagnostic data).
     * The implementation copies the responder list under callback_mutex_ and
     * invokes callbacks OUTSIDE the lock — so responders may themselves
     * call add/remove_pressure_responder without deadlocking. Responders
     * still need to be thread-safe against their own state.
     *
     * @return ID for later removal
     */
    PressureResponderId add_pressure_responder(std::function<void(MemoryPressureLevel)> cb);

    /**
     * @brief Remove a previously registered pressure responder
     *
     * Blocks if a callback is currently in flight (holds callback_mutex_).
     */
    void remove_pressure_responder(PressureResponderId id);

    /**
     * @brief Get current memory pressure level (lock-free)
     */
    MemoryPressureLevel pressure_level() const {
        return pressure_level_.load();
    }

    /// Fired from the monitor thread when the LVGL main loop has been stuck
    /// past the hang threshold. Argument is the stall duration in ms.
    using HangCallback = std::function<void(uint32_t stalled_ms)>;

    /**
     * @brief Watch the LVGL main loop for a hang, alongside memory sampling.
     *
     * This rides the existing monitor thread rather than spawning its own.
     * Thread creation is not free on the memory-constrained ARM targets — an
     * EAGAIN there terminates the process (#724, #837) — and this loop already
     * wakes on exactly the cadence a liveness check wants.
     *
     * Called from the monitor thread, at most once per stall; the loop
     * recovering re-arms it.
     */
    void set_hang_callback(HangCallback cb);

    /**
     * @brief Set the question asked before each liveness check: is the platform
     *        showing the app? While it says no, a still loop is parked, not hung.
     *
     * Runs on the monitor thread. Unset means always shown.
     */
    void set_app_shown_query(std::function<bool()> query);

    /**
     * @brief Set the main-loop hang threshold. 0 disables detection.
     *
     * Default is MainLoopHangDetector::kDefaultThresholdMs. It has to clear the
     * longest legitimate main-thread block, and those are real: the startup XML
     * parse alone runs ~8s on AD5M.
     */
    void set_hang_threshold_ms(uint32_t ms);
    uint32_t hang_threshold_ms() const;

    /// How long the main loop has gone without ticking, to within one sample; 0 while
    /// it ticks, and before the monitor has sampled it. Any thread.
    uint32_t main_loop_stalled_ms() const;

  private:
    MemoryMonitor() = default;
    ~MemoryMonitor();

    MemoryMonitor(const MemoryMonitor&) = delete;
    MemoryMonitor& operator=(const MemoryMonitor&) = delete;

    void monitor_loop();
    void check_main_loop_liveness();
    void trim_stranded_heap(size_t rss_kb);
    void evaluate_thresholds(const MemoryStats& stats);
    void fire_warning(MemoryPressureLevel level, const std::string& reason,
                      const MemoryStats& stats, const MemoryInfo& sys_info, int64_t growth_kb,
                      bool report, bool dispatch, const char* reason_code = "");

    friend class MemoryMonitorTestAccess;

    std::atomic<bool> running_{false};
    std::atomic<int> interval_ms_{5000};
    std::thread monitor_thread_;
    // The loop sleeps a whole interval on wake_cv_; stop() wakes it early.
    std::mutex wake_mutex_;
    std::condition_variable wake_cv_;

    // Threshold evaluation
    MemoryThresholds thresholds_{};
    std::atomic<MemoryPressureLevel> pressure_level_{MemoryPressureLevel::none};
    WarningCallback warning_callback_;
    std::mutex callback_mutex_;

    // Main-loop hang detection. hang_detector_ is touched only by the monitor
    // thread; the threshold is atomic because it is set from the UI thread at
    // startup, and the callback is guarded by callback_mutex_ like the others.
    MainLoopHangDetector hang_detector_{};
    std::atomic<uint32_t> hang_threshold_ms_{MainLoopHangDetector::kDefaultThresholdMs};
    HangCallback hang_callback_;
    std::function<bool()> app_shown_query_;
    uint64_t last_liveness_check_ms_ = 0; ///< monitor thread only
    // What the detector last saw, for main_loop_stalled_ms() on other threads.
    std::atomic<uint64_t> loop_seen_count_{0};
    std::atomic<uint64_t> loop_seen_change_ms_{0};
    std::vector<std::pair<PressureResponderId, std::function<void(MemoryPressureLevel)>>>
        pressure_responders_;
    std::atomic<uint32_t> next_responder_id_{1};

    // Growth tracking: circular buffer of RSS samples at 30s intervals (5-min window)
    static constexpr size_t kRssHistorySize = 10;
    std::array<size_t, kRssHistorySize> rss_history_{};
    size_t rss_history_index_ = 0;
    size_t rss_history_count_ = 0;
    int deep_sample_counter_ = 0; ///< Counts 5s ticks; deep sample every 6th (30s)

    // The periodic heap trim's memory of its last trim, and of when the
    // allocator was last worth reading. Cleared by start() before the monitor
    // thread exists, then touched only by that thread, on the deep sample.
    HeapTrimState heap_trim_{};
    HeapReadGate heap_read_gate_{};

    // Rate limiting per level: responder dispatch and reports are separate,
    // because responders re-run on a cadence while reports go out on change.
    static constexpr int kNumLevels = 4;
    std::array<std::chrono::steady_clock::time_point, kNumLevels> last_warning_time_{};
    std::array<std::chrono::steady_clock::time_point, kNumLevels> last_report_time_{};
    MemoryReportState report_state_{};

    /// When the level first reached `warning` and stayed there; reset whenever
    /// it drops below warning. Feeds assess_memory_pressure()'s escalation.
    std::chrono::steady_clock::time_point warning_since_{};
};

const char* pressure_level_to_string(MemoryPressureLevel level);

/// Which band put the level where it is. Drives the reason text, so the text
/// always names the band that produced the level.
enum class MemoryPressureCause {
    none,
    rss_critical,
    rss_warning,
    available_critical,
    available_warning,
    growth,
    sustained_low_available, ///< available held in the warning band, escalated
    hysteresis,              ///< a band was breached and has not cleared yet
};

struct MemoryPressureAssessment {
    MemoryPressureLevel level = MemoryPressureLevel::none;
    MemoryPressureCause cause = MemoryPressureCause::none;
};

/// Classify memory pressure and name the band responsible.
MemoryPressureAssessment assess_memory_pressure(const MemoryStats& stats,
                                                const MemoryThresholds& thresholds,
                                                MemoryPressureLevel current_level,
                                                const MemoryInfo& sys_info, int64_t growth_kb,
                                                uint32_t sustained_warning_secs = 0);

/// Human-readable reason for an assessment, naming the band in its cause.
std::string describe_memory_pressure(const MemoryPressureAssessment& assessment,
                                     const MemoryStats& stats, const MemoryThresholds& thresholds,
                                     const MemoryInfo& sys_info, int64_t growth_kb);

/// Stable snake_case id of a cause (for example "rss_warning"). Unlike the reason
/// text it carries no measurements, so telemetry can group warnings on it.
const char* memory_pressure_cause_code(MemoryPressureCause cause);

/// Decide whether this sample is worth a log line and a telemetry event.
///
/// Reports a rise to a higher level, and growth of at least @p growth_step_kb
/// in RSS since the last report at the same level. A level held steady, a
/// drop, or a return to none reports nothing; a drop re-arms the higher level
/// so a later rise reports again. @p interval_elapsed is the per-level floor
/// against a level flapping: a report it blocks is not consumed, and fires on
/// the first sample after the floor if the condition still holds.
bool should_report_memory_pressure(MemoryReportState& state, MemoryPressureLevel level,
                                   size_t rss_kb, size_t growth_step_kb, bool interval_elapsed);

/// Gap between two warning-or-worse dispatches past which the pressure is taken
/// to have let go in between: while it holds, the monitor re-dispatches each
/// level every 5 minutes.
constexpr int64_t kHeapReleaseRearmMs = 10 * 60 * 1000;

/// The highest level that has already returned freed heap in this episode.
struct HeapReleaseState {
    MemoryPressureLevel released = MemoryPressureLevel::none;
    std::optional<int64_t> last_dispatch_ms; ///< Last warning-or-worse dispatch
};

/// Decide whether a pressure dispatch at @p level should return freed heap to
/// the OS. Each rise to warning or critical releases once; the same level
/// re-dispatched while it holds does not. A dispatch below warning, or a gap
/// of more than kHeapReleaseRearmMs since the last warning-or-worse dispatch,
/// ends the episode so the next rise releases again.
bool should_release_heap_on_pressure(HeapReleaseState& state, MemoryPressureLevel level,
                                     int64_t now_ms);

} // namespace helix
