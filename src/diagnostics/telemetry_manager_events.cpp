// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "json_utils.h"
#include "system/telemetry_manager.h"
#include "system/telemetry_outcomes.h"
#include "system/usage_history.h"
#include "telemetry_manager_internal.h"
#include "version.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <utility>

using json = nlohmann::json;
namespace fs = std::filesystem;
using namespace helix;
using namespace telemetry_manager_detail;

void TelemetryManager::record_print_outcome(const std::string& outcome, int duration_sec,
                                            int phases_completed, float filament_used_mm,
                                            const std::string& filament_type, int nozzle_temp,
                                            int bed_temp, const helix::PrintOutcomeDetail& detail) {
    if (shutting_down_.load() || !initialized_.load() || !enabled_.load()) {
        return;
    }

    spdlog::debug("[TelemetryManager] Recording print outcome: {} ({}s)", outcome, duration_sec);
    helix::PrintOutcomeDetail aged = detail;
    aged.days_since_coach = days_since_run(helix::telemetry::TrackedRun::Coach);
    aged.days_since_pa_tower = days_since_run(helix::telemetry::TrackedRun::PaTower);
    aged.days_since_calibration = days_since_run(helix::telemetry::TrackedRun::Calibration);
    auto event =
        build_print_outcome_event(outcome, duration_sec, phases_completed, filament_used_mm,
                                  filament_type, nozzle_temp, bed_temp, aged);
    enqueue_event(std::move(event));
}

void TelemetryManager::record_update_failure(const std::string& reason, const std::string& version,
                                             const std::string& platform, int http_code,
                                             int64_t file_size, int exit_code,
                                             const UpdateFailureDetail& detail) {
    if (shutting_down_.load() || !initialized_.load() || !enabled_.load()) {
        return;
    }

    spdlog::info("[TelemetryManager] Recording update failure: reason={} version={}", reason,
                 version);
    auto event = build_update_failed_event(reason, version, platform, http_code, file_size,
                                           exit_code, detail);
    enqueue_event(std::move(event));
}

void TelemetryManager::write_update_success_flag(const std::string& config_dir,
                                                 const std::string& version,
                                                 const std::string& from_version,
                                                 const std::string& platform) {
    json flag;
    flag["version"] = version;
    flag["from_version"] = from_version;
    flag["platform"] = platform;

    // Use ISO 8601 timestamp
    auto now = std::chrono::system_clock::now();
    auto tt = std::chrono::system_clock::to_time_t(now);
    struct tm utc {};
    gmtime_r(&tt, &utc);
    char buf[32];
    strftime(buf, sizeof(buf), "%Y-%m-%dT%H:%M:%SZ", &utc);
    flag["timestamp"] = buf;

    std::string path = config_dir + "/update_success.json";
    std::ofstream ofs(path);
    if (ofs) {
        ofs << helix::json_util::safe_dump(flag);
        spdlog::info("[TelemetryManager] Wrote update success flag: {}", path);
    } else {
        spdlog::error("[TelemetryManager] Failed to write update success flag: {}", path);
    }
}

void TelemetryManager::check_previous_update() {
    std::string flag_path = config_dir_ + "/update_success.json";

    if (!fs::exists(flag_path)) {
        return;
    }

    spdlog::info("[TelemetryManager] Found update success flag from previous session");

    json flag;
    {
        std::ifstream ifs(flag_path);
        if (!ifs) {
            spdlog::warn("[TelemetryManager] Could not open update success flag");
            std::remove(flag_path.c_str());
            return;
        }
        try {
            flag = json::parse(ifs);
        } catch (const json::parse_error& e) {
            spdlog::warn("[TelemetryManager] Malformed update success flag: {}", e.what());
            std::remove(flag_path.c_str());
            return;
        }
    }

    // Always clean up the flag file
    std::remove(flag_path.c_str());

    // The try above covers only json::parse, and it catches parse_error only —
    // neither protects the reads below. A flag file that parsed but isn't an
    // object carries nothing worth reporting, so drop it rather than enqueue an
    // event whose every field reads "unknown".
    if (!flag.is_object()) {
        spdlog::warn("[TelemetryManager] Update success flag is not an object; discarding");
        return;
    }

    if (enabled_.load()) {
        // safe_string, not .value(): the installer writes this file, and a null
        // field (e.g. an unresolved platform) would throw type_error.302 out of
        // .value() — uncaught here, and this runs during telemetry init.
        const std::string version = helix::json_util::safe_string(flag, "version", "unknown");
        auto event = build_update_success_event(
            version, helix::json_util::safe_string(flag, "from_version", "unknown"),
            helix::json_util::safe_string(flag, "platform", "unknown"),
            helix::json_util::safe_string(flag, "timestamp", get_timestamp()));
        enqueue_event(std::move(event));
        save_queue();
        spdlog::info("[TelemetryManager] Enqueued update_success event (version={})", version);
    } else {
        spdlog::debug("[TelemetryManager] Update success event discarded (telemetry disabled)");
    }
}

nlohmann::json TelemetryManager::build_print_outcome_event(
    const std::string& outcome, int duration_sec, int phases_completed, float filament_used_mm,
    const std::string& filament_type, int nozzle_temp, int bed_temp,
    const helix::PrintOutcomeDetail& detail) const {
    json event;
    stamp_envelope(event);
    event["event"] = "print_outcome";
    event["device_id"] = get_hashed_device_id();
    event["timestamp"] = get_timestamp();
    event["outcome"] = outcome;
    event["duration_sec"] = duration_sec;
    event["phases_completed"] = phases_completed;
    event["filament_used_mm"] = filament_used_mm;
    event["filament_type"] = filament_type;
    event["nozzle_temp"] = nozzle_temp;
    event["bed_temp"] = bed_temp;
    if (detail.progress_pct >= 0) {
        event["progress_pct"] = std::min(detail.progress_pct, 100);
    }
    if (!detail.cancel_origin.empty()) {
        event["cancel_origin"] = detail.cancel_origin;
    }
    if (!detail.failure_class.empty()) {
        event["failure_class"] = detail.failure_class;
    }
    if (detail.cancelled_first_layer >= 0) {
        event["cancelled_first_layer"] = detail.cancelled_first_layer == 1;
    }
    for (const auto& [key, days] :
         {std::pair{"days_since_coach", detail.days_since_coach},
          std::pair{"days_since_pa_tower", detail.days_since_pa_tower},
          std::pair{"days_since_calibration", detail.days_since_calibration}}) {
        if (days >= 0) {
            event[key] = std::min(days, helix::kRunAgeCapDays);
        }
    }

    return event;
}

nlohmann::json TelemetryManager::build_update_failed_event(
    const std::string& reason, const std::string& version, const std::string& platform,
    int http_code, int64_t file_size, int exit_code, const UpdateFailureDetail& detail) const {
    json event;
    stamp_envelope(event);
    event["event"] = "update_failed";
    event["device_id"] = get_hashed_device_id();
    event["timestamp"] = get_timestamp();
    event["reason"] = reason;
    event["version"] = version;
    event["from_version"] = HELIX_VERSION;
    event["platform"] = platform;

    if (http_code >= 0) {
        event["http_code"] = http_code;
    }
    if (file_size >= 0) {
        event["file_size"] = file_size;
    }
    if (exit_code >= 0) {
        event["exit_code"] = exit_code;
    }
    if (!detail.transfer_error.empty()) {
        event["transfer_error"] = detail.transfer_error;
        event["transfer_code"] = detail.transfer_code;
    }
    if (!detail.host.empty()) {
        event["host"] = detail.host;
    }
    if (!detail.install_detail.empty()) {
        event["install_detail"] = detail.install_detail;
    }

    return event;
}

nlohmann::json TelemetryManager::build_update_success_event(const std::string& version,
                                                            const std::string& from_version,
                                                            const std::string& platform,
                                                            const std::string& timestamp) const {
    json event;
    stamp_envelope(event);
    event["event"] = "update_success";
    event["device_id"] = get_hashed_device_id();
    event["timestamp"] = timestamp;
    event["version"] = version;
    event["from_version"] = from_version;
    event["platform"] = platform;

    return event;
}

// Print Start Context + Error Tracking

void TelemetryManager::record_print_start_context(const std::string& source, bool has_thumbnail,
                                                  int64_t file_size_bytes,
                                                  int estimated_duration_sec,
                                                  const std::string& slicer, int tool_count_used,
                                                  bool ams_active) {
    if (shutting_down_.load() || !initialized_.load() || !enabled_.load()) {
        return;
    }

    spdlog::debug("[TelemetryManager] Recording print start context: source={}, slicer={}", source,
                  slicer);
    auto event = build_print_start_context_event(source, has_thumbnail, file_size_bytes,
                                                 estimated_duration_sec, slicer, tool_count_used,
                                                 ams_active);
    enqueue_event(std::move(event));
}

void TelemetryManager::notify_print_started_in_app() {
    print_started_in_app_.store(true);
}

bool TelemetryManager::consume_print_started_in_app() {
    return print_started_in_app_.exchange(false);
}

void TelemetryManager::notify_print_cancel_requested() {
    print_cancels_requested_.fetch_add(1, std::memory_order_relaxed);
}

void TelemetryManager::record_error(const std::string& category, const std::string& code,
                                    const std::string& context) {
    if (!admit_error(category)) {
        return;
    }
    spdlog::debug("[TelemetryManager] Recording error: category={}, code={}, context={}", category,
                  code, context);
    enqueue_event(build_error_event(category, code, context));
}

void TelemetryManager::record_main_loop_hang(uint32_t stalled_ms,
                                             const helix::HangMemoryContext& memory,
                                             const helix::HangThreadState& thread) {
    if (!admit_error("ui")) {
        return;
    }
    auto event =
        build_error_event("ui", "main_loop_hang", fmt::format("stalled_{}s", stalled_ms / 1000));
    event["active_panel"] =
        helix::telemetry_context::active_panel_int.load(std::memory_order_relaxed);
    std::string overlay = helix::telemetry_context::top_overlay();
    if (!overlay.empty()) {
        event["active_overlay"] = std::move(overlay);
    }
    add_gl_renderer(event);
    if (memory.mem_available_mb) {
        event["mem_available_mb"] = *memory.mem_available_mb;
    }
    event["pressure_level"] = helix::pressure_level_to_string(memory.pressure);
    if (memory.major_faults) {
        event["major_faults"] = *memory.major_faults;
    }
    if (!thread.state.empty()) {
        event["main_state"] = thread.state;
    }
    if (!thread.wchan.empty()) {
        event["main_wchan"] = thread.wchan;
    }
    spdlog::debug("[TelemetryManager] Recording main loop hang: {}", event["context"].dump());
    enqueue_event(std::move(event));
}

void TelemetryManager::add_gl_renderer(nlohmann::json& section, bool allow_prior_run) {
    auto renderer = helix::telemetry_context::gl_renderer();
    if (renderer.name.empty() && allow_prior_run) {
        renderer = helix::telemetry_context::prior_run_gl_renderer();
        if (!renderer.name.empty()) {
            section["gl_identity_prior_run"] = true;
        }
    }
    if (renderer.name.empty()) {
        return;
    }
    section["gl_renderer"] = renderer.name;
    section["gl_software"] = renderer.software;
    if (!renderer.driver.empty()) {
        section["gl_driver"] = renderer.driver;
    }
    if (!renderer.version.empty()) {
        section["gl_version"] = renderer.version;
    }
    section["gpu_denylisted"] = renderer.denylisted;
}

bool TelemetryManager::admit_error(const std::string& category) {
    // Check shutdown/initialized BEFORE touching the mutex — background threads
    // (libhv health timer) can call this after shutdown() has run, and locking a
    // destroyed mutex causes SIGBUS on ARM.
    if (shutting_down_.load() || !initialized_.load() || !enabled_.load()) {
        return false;
    }

    // The category keys the rate-limit map and is sent as-is, so it must be a
    // short identifier.
    if (!is_telemetry_identifier(category)) {
        spdlog::trace("[TelemetryManager] Ignoring error with invalid category");
        return false;
    }

    // Rate limit: max 1 event per category per 5 minutes
    // Guarded by mutex_ since record_error() is called from background threads
    auto now = std::chrono::steady_clock::now();
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto it = error_rate_limit_.find(category);
        if (it != error_rate_limit_.end() && now - it->second < kErrorRateLimitInterval) {
            spdlog::trace("[TelemetryManager] Error event rate-limited: category={}", category);
            return false;
        }
        error_rate_limit_[category] = now;

        // Prune expired entries to prevent unbounded growth
        if (error_rate_limit_.size() > 200) {
            for (auto prune_it = error_rate_limit_.begin(); prune_it != error_rate_limit_.end();) {
                if (now - prune_it->second >= kErrorRateLimitInterval) {
                    prune_it = error_rate_limit_.erase(prune_it);
                } else {
                    ++prune_it;
                }
            }
        }
    }

    return true;
}

nlohmann::json TelemetryManager::build_print_start_context_event(
    const std::string& source, bool has_thumbnail, int64_t file_size_bytes,
    int estimated_duration_sec, const std::string& slicer, int tool_count_used,
    bool ams_active) const {
    json event;
    stamp_envelope(event);
    event["event"] = "print_start_context";
    event["device_id"] = get_hashed_device_id();
    event["timestamp"] = get_timestamp();
    event["source"] = source;
    event["has_thumbnail"] = has_thumbnail;
    event["file_size_bucket"] = bucket_file_size(file_size_bytes);
    event["estimated_duration_bucket"] = bucket_duration(estimated_duration_sec);
    event["slicer"] = slicer;
    event["tool_count_used"] = tool_count_used;
    event["ams_active"] = ams_active;

    return event;
}

nlohmann::json TelemetryManager::build_error_event(const std::string& category,
                                                   const std::string& code,
                                                   const std::string& context) const {
    json event;
    stamp_envelope(event);
    event["event"] = "error_encountered";
    event["device_id"] = get_hashed_device_id();
    event["timestamp"] = get_timestamp();
    event["category"] = category;
    event["code"] = code;
    event["context"] = context;

    auto now = std::chrono::steady_clock::now();
    auto uptime = std::chrono::duration_cast<std::chrono::seconds>(now - init_time_);
    event["uptime_sec"] = static_cast<int>(uptime.count());

    return event;
}

std::string TelemetryManager::bucket_file_size(int64_t bytes) {
    if (bytes < 1024 * 1024)
        return "<1MB";
    if (bytes < 10 * 1024 * 1024)
        return "1-10MB";
    if (bytes < 50 * 1024 * 1024)
        return "10-50MB";
    if (bytes < 100LL * 1024 * 1024)
        return "50-100MB";
    return "100MB+";
}

std::string TelemetryManager::bucket_duration(int sec) {
    if (sec < 1800)
        return "<30min";
    if (sec < 3600)
        return "30min-1hr";
    if (sec < 14400)
        return "1-4hr";
    if (sec < 43200)
        return "4-12hr";
    return "12hr+";
}

std::string TelemetryManager::bucket_short_duration(int sec) {
    if (sec < 10)
        return "<10s";
    if (sec < 30)
        return "10-30s";
    if (sec < 60)
        return "30-60s";
    if (sec < 120)
        return "1-2min";
    if (sec < 300)
        return "2-5min";
    if (sec < 900)
        return "5-15min";
    if (sec < 3600)
        return "15-60min";
    return "1hr+";
}

// Filament operations

void TelemetryManager::record_filament_op(const std::string& backend,
                                          helix::telemetry::FilamentOp op,
                                          helix::telemetry::FilamentOpOutcome outcome,
                                          helix::telemetry::FilamentOpError error, int duration_sec,
                                          bool during_print) {
    if (shutting_down_.load() || !initialized_.load() || !enabled_.load()) {
        return;
    }
    using namespace helix::telemetry;
    const bool success = outcome == FilamentOpOutcome::Succeeded;
    FilamentOpTally tally{backend,      op, outcome, error, bucket_short_duration(duration_sec),
                          during_print, 1};
    const std::string key = fmt::format(
        "{}|{}|{}|{}|{}|{}", backend, filament_op_name(op), filament_op_outcome_name(outcome),
        filament_op_error_name(error), tally.duration_bucket, during_print);
    bool queue_now = false;
    bool pool_full = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto now = tracker_now();
        auto last = filament_op_last_failure_.find(key);
        queue_now = !success && filament_op_failures_ < kMaxFilamentOpFailures &&
                    (last == filament_op_last_failure_.end() ||
                     now - last->second >= kFilamentOpRepeatInterval);
        auto pooled = filament_op_pool_.find(key);
        if (queue_now) {
            // The repeats pooled since the last one alike ride on this event.
            if (pooled != filament_op_pool_.end()) {
                tally.count += pooled->second.count;
                filament_op_pool_.erase(pooled);
            }
            filament_op_last_failure_[key] = now;
            ++filament_op_failures_;
        } else if (pooled != filament_op_pool_.end()) {
            ++pooled->second.count;
        } else {
            filament_op_pool_.emplace(key, tally);
        }
        pool_full = filament_op_pool_.size() > kMaxPooledFilamentOps;
    }
    spdlog::debug("[TelemetryManager] filament_op {}: {} ({}s)", queue_now ? "queued" : "pooled",
                  key, duration_sec);
    if (queue_now) {
        enqueue_event(build_filament_op_event(tally));
    }
    if (pool_full) {
        flush_filament_ops();
    }
}

void TelemetryManager::flush_filament_ops() {
    std::unordered_map<std::string, FilamentOpTally> pool;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        pool.swap(filament_op_pool_);
    }
    // Built now, so each is stamped when its tally closes.
    for (const auto& [key, tally] : pool) {
        enqueue_event(build_filament_op_event(tally));
    }
}

void TelemetryManager::record_calibration_outcome(const std::string& type,
                                                  helix::telemetry::CalibrationOutcome outcome,
                                                  helix::telemetry::FailureClass failure_class,
                                                  int duration_sec) {
    if (shutting_down_.load() || !initialized_.load() || !enabled_.load()) {
        return;
    }
    if (!is_telemetry_identifier(type)) {
        spdlog::trace("[TelemetryManager] Ignoring calibration outcome with invalid type");
        return;
    }
    spdlog::debug("[TelemetryManager] Recording calibration outcome: {} {} ({}s)", type,
                  helix::telemetry::calibration_outcome_name(outcome), duration_sec);
    enqueue_event(build_calibration_outcome_event(type, outcome, failure_class, duration_sec));
}

nlohmann::json TelemetryManager::build_calibration_outcome_event(
    const std::string& type, helix::telemetry::CalibrationOutcome outcome,
    helix::telemetry::FailureClass failure_class, int duration_sec) const {
    json event;
    stamp_envelope(event);
    event["event"] = "calibration_outcome";
    event["device_id"] = get_hashed_device_id();
    event["timestamp"] = get_timestamp();
    event["type"] = type;
    event["outcome"] = helix::telemetry::calibration_outcome_name(outcome);
    event["failure_class"] = helix::telemetry::failure_class_name(failure_class);
    event["duration_bucket"] = bucket_short_duration(duration_sec);
    return event;
}

nlohmann::json TelemetryManager::build_filament_op_event(const FilamentOpTally& tally) const {
    using namespace helix::telemetry;
    json event;
    stamp_envelope(event);
    event["event"] = "filament_op";
    event["device_id"] = get_hashed_device_id();
    event["timestamp"] = get_timestamp();
    event["backend"] = tally.backend;
    event["op"] = filament_op_name(tally.op);
    event["outcome"] = filament_op_outcome_name(tally.outcome);
    event["error_class"] = filament_op_error_name(tally.error);
    event["duration_bucket"] = tally.duration_bucket;
    event["during_print"] = tally.during_print;
    event["count"] = tally.count;
    return event;
}

// Frame Time Sampling

void TelemetryManager::record_frame_time(uint32_t frame_time_us) {
    // Skip idle frames where LVGL did no rendering work.
    // Validated on Pi 4 (DRM/dumb buffers): minimum real render is ~1.3ms,
    // giving 2.6x safety margin above 500µs threshold.
    if (frame_time_us < kIdleFrameThresholdUs)
        return;
    ++rendered_frames_total_;

    // Always record even when telemetry is disabled to keep the buffer warm —
    // if telemetry is re-enabled mid-session the first snapshot has real data.
    // No mutex needed — LVGL thread only.
    auto& sample = frame_ring_[frame_ring_idx_ % kFrameRingSize];
    sample.frame_time_us = frame_time_us;
    sample.panel_id = current_panel_id_;
    frame_ring_idx_++;
    frame_ring_count_++;
}

nlohmann::json TelemetryManager::build_performance_snapshot_event() const {
    json event;
    stamp_envelope(event);
    event["event"] = "performance_snapshot";
    event["device_id"] = get_hashed_device_id();
    event["timestamp"] = get_timestamp();
    event["snapshot_seq"] = snapshot_seq_;
    event["is_shutdown"] = is_shutdown_snapshot_;
    // The session event usually goes out before the first 3D preview creates a
    // GL context; the hourly snapshot carries the renderer from then on.
    add_gl_renderer(event);

    size_t count = std::min(frame_ring_count_, kFrameRingSize);
    if (count == 0) {
        event["frame_time_p50_ms"] = 0;
        event["frame_time_p95_ms"] = 0;
        event["frame_time_p99_ms"] = 0;
        event["dropped_frame_count"] = 0;
        event["total_frame_count"] = 0;
        event["worst_panel"] = "";
        event["worst_panel_p95_ms"] = 0;
        return event;
    }

    std::vector<uint32_t> times;
    times.reserve(count);
    int dropped = 0;
    std::unordered_map<uint16_t, std::vector<uint32_t>> per_panel;

    size_t start = (frame_ring_count_ > kFrameRingSize) ? (frame_ring_idx_ % kFrameRingSize) : 0;
    for (size_t i = 0; i < count; ++i) {
        size_t idx = (start + i) % kFrameRingSize;
        uint32_t ft = frame_ring_[idx].frame_time_us;
        times.push_back(ft);
        if (ft > kDroppedFrameThresholdUs)
            dropped++;
        per_panel[frame_ring_[idx].panel_id].push_back(ft);
    }

    std::sort(times.begin(), times.end());

    auto percentile = [&](double p) -> int {
        size_t idx = static_cast<size_t>(p * static_cast<double>(times.size() - 1));
        return static_cast<int>(times[idx] / 1000);
    };

    event["frame_time_p50_ms"] = percentile(0.50);
    event["frame_time_p95_ms"] = percentile(0.95);
    event["frame_time_p99_ms"] = percentile(0.99);
    event["dropped_frame_count"] = dropped;
    // Same window as `dropped`: both come from the ring's retained samples, so
    // dropped / total is a true rate even after the ring wraps.
    event["total_frame_count"] = static_cast<int64_t>(count);

    // Per-panel breakdown
    json panels_obj = json::object();
    std::string worst_panel;
    int worst_p95 = 0;

    for (auto& panel_entry : per_panel) {
        uint16_t pid = panel_entry.first;
        auto& ptimes = panel_entry.second;
        if (pid >= panel_names_.size())
            continue;

        std::sort(ptimes.begin(), ptimes.end());
        size_t n = ptimes.size();

        auto panel_pct = [&](double p) -> int {
            size_t idx = static_cast<size_t>(p * static_cast<double>(n - 1));
            return static_cast<int>(ptimes[idx] / 1000);
        };

        int p95_ms = panel_pct(0.95);
        if (p95_ms > worst_p95) {
            worst_p95 = p95_ms;
            worst_panel = panel_names_[pid];
        }

        int over_budget = 0;
        for (auto ft : ptimes) {
            if (ft > kDroppedFrameThresholdUs)
                over_budget++;
        }

        json panel_stats;
        panel_stats["p50_ms"] = panel_pct(0.50);
        panel_stats["p95_ms"] = p95_ms;
        panel_stats["p99_ms"] = panel_pct(0.99);
        panel_stats["max_ms"] = static_cast<int>(ptimes.back() / 1000);
        panel_stats["frames"] = static_cast<int>(n);
        panel_stats["over_budget_pct"] =
            std::round(static_cast<double>(over_budget) / static_cast<double>(n) * 1000.0) / 10.0;

        panels_obj[panel_names_[pid]] = panel_stats;
    }

    event["worst_panel"] = worst_panel;
    event["worst_panel_p95_ms"] = worst_p95;
    event["panels"] = panels_obj;

    return event;
}

void TelemetryManager::record_performance_snapshot() {
    if (shutting_down_.load() || !initialized_.load() || !enabled_.load())
        return;

    // Skip if no active frames were recorded since last snapshot
    if (frame_ring_count_ == 0) {
        spdlog::debug("[TelemetryManager] Skipping frame perf snapshot — no active frames");
        return;
    }

    spdlog::debug("[TelemetryManager] Recording performance snapshot (seq={})", snapshot_seq_);
    auto event = build_performance_snapshot_event();
    enqueue_event(event);

    frame_ring_count_ = 0;
    frame_ring_idx_ = 0;
}

// Settings Changes Event

void TelemetryManager::notify_setting_changed(const std::string& setting_name,
                                              const std::string& old_value,
                                              const std::string& new_value) {
    if (!enabled_.load() || !initialized_.load() || shutting_down_.load())
        return;

    pending_settings_changes_.push_back({setting_name, old_value, new_value});
    spdlog::trace("[TelemetryManager] Setting changed: {}='{}' -> '{}'", setting_name, old_value,
                  new_value);

    start_settings_debounce_timer();
}

void TelemetryManager::flush_settings_changes() {
    if (pending_settings_changes_.empty() || !enabled_.load())
        return;

    auto event = build_settings_changes_event();
    enqueue_event(event);
    pending_settings_changes_.clear();
}

nlohmann::json TelemetryManager::build_settings_changes_event() const {
    json event;
    stamp_envelope(event);
    event["event"] = "settings_changes";
    event["device_id"] = get_hashed_device_id();
    event["timestamp"] = get_timestamp();

    json changes = json::array();
    for (const auto& c : pending_settings_changes_) {
        changes.push_back(
            {{"setting", c.setting}, {"old_value", c.old_value}, {"new_value", c.new_value}});
    }
    event["changes"] = changes;
    return event;
}

void TelemetryManager::start_settings_debounce_timer() {
    if (settings_debounce_timer_) {
        lv_timer_reset(settings_debounce_timer_);
        return;
    }

    settings_debounce_timer_ = lv_timer_create(
        [](lv_timer_t* timer) {
            auto* self = static_cast<TelemetryManager*>(lv_timer_get_user_data(timer));
            if (self && !self->shutting_down_.load()) {
                self->flush_settings_changes();
            }
            lv_timer_delete(timer);
            if (self)
                self->settings_debounce_timer_ = nullptr;
        },
        kSettingsDebounceMs, this);
    lv_timer_set_repeat_count(settings_debounce_timer_, 1);
}

void TelemetryManager::stop_settings_debounce_timer() {
    if (settings_debounce_timer_) {
        lv_timer_delete(settings_debounce_timer_);
        settings_debounce_timer_ = nullptr;
    }
}

// AsyncLifetimeGuard skip-rate telemetry
//
// `helix::async_lifetime::note_skipped` is called from the three skip paths in
// include/async_lifetime_guard.h. The counters accumulate per-tag and are
// drained here on the periodic snapshot timer (and once at shutdown) so each
// event represents the delta window since the previous flush. A hot producer
// in this event is the early signal that an owner is repeatedly dying with
// pending work — the shape of bug 5KNWUEKY before it crashed (#1165).

void TelemetryManager::record_async_lifetime_snapshot() {
    // Drain first, unconditionally. The counters are global and always
    // accumulating, so an early return that skipped the drain would let a
    // telemetry-disabled span pile up and the next opt-in
    // (`set_enabled(true)`) would report a whole-session total as if it were
    // one window.
    auto snap = helix::async_lifetime::take_snapshot();

    if (shutting_down_.load() || !initialized_.load() || !enabled_.load()) {
        return;
    }

    // Skip empty windows: no deferred callbacks were dropped since the last
    // flush, so the event carries no signal and only burns an enqueue slot.
    // The shutdown flush is exempt — a zero-count shutdown event confirms the
    // session ended cleanly with no orphan work.
    if (snap.total == 0 && !is_shutdown_snapshot_) {
        return;
    }

    enqueue_event(build_async_lifetime_snapshot_event(snap));
}

nlohmann::json TelemetryManager::build_async_lifetime_snapshot_event(
    const helix::async_lifetime::SkipSnapshot& snap) const {
    json event;
    stamp_envelope(event);
    event["event"] = "async_lifetime_skips";
    event["device_id"] = get_hashed_device_id();
    event["timestamp"] = get_timestamp();

    auto now = std::chrono::steady_clock::now();
    auto uptime = std::chrono::duration_cast<std::chrono::seconds>(now - init_time_);
    event["uptime_sec"] = static_cast<int>(uptime.count());
    event["is_shutdown"] = is_shutdown_snapshot_;

    event["total_skips"] = snap.total;
    event["other_count"] = snap.other_count;

    json tags = json::array();
    for (const auto& entry : snap.entries) {
        tags.push_back({{"tag", entry.tag}, {"count", entry.count}});
    }
    event["tags"] = std::move(tags);

    if (snap.total > 0) {
        spdlog::info("[TelemetryManager] AsyncLifetime skip snapshot: total={} distinct={}",
                     snap.total, snap.entries.size());
    } else {
        spdlog::debug("[TelemetryManager] AsyncLifetime skip snapshot: zero skips in window");
    }

    return event;
}
