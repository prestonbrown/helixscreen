// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "board_identity.h"
#include "core/breakpoint.h"
#include "core/file_io.h"
#include "json_utils.h"
#include "platform_table.h"
#include "screensaver_registry.h"
#include "system/alert_outcomes.h"
#include "system/camera_stream_telemetry.h"
#include "system/tap_telemetry_keys.h"
#include "system/telemetry_manager.h"
#include "system/usage_actions.h"
#include "system/usage_history.h"
#include "telemetry_manager_internal.h"
#include "version.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <string_view>
#include <utility>

using json = nlohmann::json;
namespace fs = std::filesystem;
using namespace helix;
using namespace telemetry_manager_detail;

namespace {

/// panel_usage maps keyed by a screen, dialog or widget id.
constexpr const char* kPanelUsageIdMaps[] = {
    "panel_time_sec",   "panel_visits", "widget_interactions", "overlay_visits", "panel_active_sec",
    "overlay_time_sec", "modal_opens",  "overlay_bounces",     "modal_bounces"};

/// True when a delta payload holds any time or count. A window that has just
/// been reset holds none and is not worth a row.
bool delta_has_activity(const json& payload) {
    for (const auto& [key, value] : payload.items()) {
        if (value.is_number() && helix::json_util::as_int64(value) > 0) {
            return true;
        }
        if (value.is_object() && !value.empty()) {
            return true;
        }
    }
    return false;
}

/// Whole seconds from @p from to @p to; zero when @p to is not later.
int whole_seconds(std::chrono::steady_clock::time_point from,
                  std::chrono::steady_clock::time_point to) {
    if (to <= from) {
        return 0;
    }
    return static_cast<int>(std::chrono::duration_cast<std::chrono::seconds>(to - from).count());
}

/// Move @p start forward by the whole seconds a window just reported, so the
/// sub-second remainder lands in the next window instead of being lost.
void advance_by_reported(std::chrono::steady_clock::time_point& start,
                         std::chrono::steady_clock::time_point now) {
    start += std::chrono::seconds(whole_seconds(start, now));
}

/// Splits @p key at ':' into exactly @p n parts; empty when the count differs.
std::vector<std::string> split_key(const std::string& key, size_t n) {
    std::vector<std::string> parts;
    size_t start = 0;
    for (size_t colon; (colon = key.find(':', start)) != std::string::npos; start = colon + 1) {
        parts.push_back(key.substr(start, colon - start));
    }
    parts.push_back(key.substr(start));
    return parts.size() == n ? parts : std::vector<std::string>{};
}

/// "<screen>:<control>", both plain identifiers.
bool is_disabled_tap_key(const std::string& key) {
    const auto parts = split_key(key, 2);
    return !parts.empty() && is_telemetry_identifier(parts[0], kMaxScreenIdLen) &&
           is_telemetry_identifier(parts[1], kMaxScreenIdLen);
}

/// "<breakpoint>:<scale>:<bucket>" with every part from its fixed set.
bool is_touch_miss_key(const std::string& key) {
    const auto parts = split_key(key, 3);
    if (parts.empty() || helix::breakpoint_from_name(parts[0].c_str()) < 0) {
        return false;
    }
    const std::string& scale = parts[1];
    const bool scale_ok =
        scale == "auto" ||
        (!scale.empty() && scale.size() <= 3 &&
         std::all_of(scale.begin(), scale.end(), [](char c) { return c >= '0' && c <= '9'; }));
    return scale_ok && std::any_of(std::begin(helix::tap_audit::kMissBuckets),
                                   std::end(helix::tap_audit::kMissBuckets),
                                   [&](const char* b) { return parts[2] == b; });
}

/// A wizard event's time: wall seconds, monotonic seconds and this process's boot id.
helix::telemetry::UsageHistory::WizardTime
wizard_time(int64_t wall_sec, std::chrono::steady_clock::time_point mono, const std::string& boot) {
    return {wall_sec,
            std::chrono::duration_cast<std::chrono::seconds>(mono.time_since_epoch()).count(),
            boot};
}

/// "<service>:<field>": a plain identifier and a field from camera_telemetry::kFieldKeys.
bool is_camera_stream_key(const std::string& key) {
    const auto parts = split_key(key, 2);
    return !parts.empty() && is_telemetry_identifier(parts[0], kMaxScreenIdLen) &&
           std::any_of(std::begin(helix::camera_telemetry::kFieldKeys),
                       std::end(helix::camera_telemetry::kFieldKeys),
                       [&](const char* f) { return parts[1] == f; });
}

/// The unreported alert outcome counts, nonzero ones only, keyed "<alert>:<outcome>".
json alert_outcomes_json() {
    json out = json::object();
    for (size_t a = 0; a < helix::alerts::kAlertCount; ++a) {
        for (size_t o = 0; o < helix::alerts::kOutcomeCount; ++o) {
            const auto alert = static_cast<helix::alerts::Alert>(a);
            const auto outcome = static_cast<helix::alerts::Outcome>(o);
            if (const uint32_t n = helix::alerts::pending(alert, outcome); n > 0) {
                out[std::string(helix::alerts::key(alert)) + ":" +
                    std::string(helix::alerts::key(outcome))] = n;
            }
        }
    }
    return out;
}

/// The unreported feature-use counts, nonzero ones only.
json feature_actions_json() {
    json out = json::object();
    for (size_t i = 0; i < helix::usage::kActionCount; ++i) {
        const auto action = static_cast<helix::usage::Action>(i);
        if (const uint32_t n = helix::usage::pending(action); n > 0) {
            out[std::string(helix::usage::key(action))] = n;
        }
    }
    return out;
}

/// Keeps the keys of @p payload[@p map] that @p valid accepts.
template <typename Valid> void keep_valid_keys(json& payload, const char* map, Valid valid) {
    if (auto* ids = helix::json_util::find_object(payload, map)) {
        json kept = json::object();
        for (const auto& [k, v] : ids->items()) {
            if (valid(k)) {
                kept[k] = v;
            }
        }
        payload[map] = std::move(kept);
    }
}

/// Drop from a panel_usage payload every feature_actions or alert_outcomes key not on its fixed
/// list and every id-map key that is not a plain identifier. The payload read
/// back from disk is the one place such keys can come from.
void sanitize_panel_usage(json& payload) {
    if (auto* actions = helix::json_util::find_object(payload, "feature_actions")) {
        json kept = json::object();
        for (const auto& [k, v] : actions->items()) {
            if (helix::usage::action_for_key(k).has_value()) {
                kept[k] = v;
            }
        }
        payload["feature_actions"] = std::move(kept);
    }
    for (const char* map : kPanelUsageIdMaps) {
        keep_valid_keys(payload, map, [](const std::string& k) {
            return is_telemetry_identifier(k, kMaxScreenIdLen);
        });
    }
    keep_valid_keys(payload, "disabled_taps", is_disabled_tap_key);
    keep_valid_keys(payload, "touch_misses", is_touch_miss_key);
    keep_valid_keys(payload, "camera_streams", is_camera_stream_key);
    keep_valid_keys(payload, "alert_outcomes",
                    [](const std::string& k) { return helix::alerts::parse_key(k).has_value(); });
}

} // namespace

void TelemetryManager::notify_panel_changed(const std::string& panel_name) {
    auto now = tracker_now();
    flush_screen_time(now);

    // Flush time for the previous panel
    if (!current_panel_.empty()) {
        auto elapsed =
            std::chrono::duration_cast<std::chrono::seconds>(now - panel_start_time_).count();
        panel_time_sec_[current_panel_] += static_cast<int>(elapsed);
    }

    current_panel_ = panel_name;
    panel_start_time_ = now;
    panel_visits_[panel_name]++;

    // Maintain panel ID for frame time ring buffer
    auto it = std::find(panel_names_.begin(), panel_names_.end(), panel_name);
    if (it != panel_names_.end()) {
        current_panel_id_ = static_cast<uint16_t>(std::distance(panel_names_.begin(), it));
    } else {
        panel_names_.push_back(panel_name);
        current_panel_id_ = static_cast<uint16_t>(panel_names_.size() - 1);
    }

    spdlog::trace("[TelemetryManager] Panel changed to '{}' (visits={})", panel_name,
                  panel_visits_[panel_name]);
}

void TelemetryManager::notify_overlay_opened(const std::string& overlay_name) {
    if (shutting_down_.load() || !initialized_.load()) {
        return;
    }
    overlay_open_count_++;
    const std::string key = screen_key(overlay_name);
    const int visits = ++overlay_visits_[key];
    overlay_opened_at_[key] = tracker_now();
    spdlog::trace("[TelemetryManager] Overlay '{}' opened (total={}, visits={})", key,
                  overlay_open_count_, visits);
}

void TelemetryManager::notify_widget_interaction(const std::string& widget_id) {
    if (!enabled_.load() || !initialized_.load())
        return;
    // Aggregation is by widget, so "favorite_macro:2" counts as "favorite_macro".
    const std::string base_id = home_widget_key(strip_instance_suffix(widget_id));
    const int count = ++widget_interactions_[base_id];
    spdlog::trace("[TelemetryManager] Widget interaction '{}' (count={})", base_id, count);
}

void TelemetryManager::notify_top_overlay_changed(const std::string& overlay_id) {
    if (shutting_down_.load() || !initialized_.load()) {
        return;
    }
    const std::string key = overlay_id.empty() ? std::string() : screen_key(overlay_id);
    if (key == top_overlay_) {
        return;
    }
    flush_screen_time(tracker_now());
    top_overlay_ = key;
}

void TelemetryManager::notify_screen_idle(bool idle) {
    if (shutting_down_.load() || !initialized_.load()) {
        return;
    }
    if (idle == screen_idle_) {
        return;
    }
    flush_screen_time(tracker_now());
    screen_idle_ = idle;
}

void TelemetryManager::notify_modal_opened(const std::string& component_name) {
    if (shutting_down_.load() || !initialized_.load()) {
        return;
    }
    const std::string key = screen_key(component_name);
    modal_opens_[key]++;
    modal_opened_at_[key] = tracker_now();
}

void TelemetryManager::note_close(
    std::unordered_map<std::string, std::chrono::steady_clock::time_point>& opened_at,
    std::unordered_map<std::string, int>& bounces, const std::string& key, bool by_user) {
    auto it = opened_at.find(key);
    if (it == opened_at.end()) {
        return;
    }
    if (by_user && tracker_now() - it->second < kBounceTime) {
        bounces[key]++;
    }
    opened_at.erase(it);
}

void TelemetryManager::notify_tap() {
    if (enabled_.load() && initialized_.load()) {
        tap_count_++;
    }
}

void TelemetryManager::notify_disabled_tap(const std::string& control) {
    if (!enabled_.load() || !initialized_.load()) {
        return;
    }
    const std::string& screen = top_overlay_.empty() ? current_panel_ : top_overlay_;
    disabled_taps_[screen_key(screen) + ":" + screen_key(control)]++;
}

void TelemetryManager::notify_touch_miss(const std::string& key) {
    if (enabled_.load() && initialized_.load() && is_touch_miss_key(key)) {
        touch_misses_[key]++;
    }
}

void TelemetryManager::notify_camera_session(const std::string& service,
                                             const helix::camera_telemetry::Summary& summary) {
    if (!enabled_.load() || !initialized_.load()) {
        return;
    }
    const std::string prefix = screen_key(service) + ":";
    camera_streams_[prefix + "starts"]++;
    if (summary.failed) {
        camera_streams_[prefix + "start_failures"]++;
    }
    if (summary.fps_bucket) {
        camera_streams_[prefix + helix::camera_telemetry::kFpsBucketKeys[*summary.fps_bucket]]++;
    }
    if (summary.fallback_sec > 0) {
        camera_streams_[prefix + "fallback_sec"] += static_cast<int>(summary.fallback_sec);
    }
}

void TelemetryManager::notify_overlay_closed(const std::string& overlay_name, bool by_user) {
    if (shutting_down_.load() || !initialized_.load()) {
        return;
    }
    note_close(overlay_opened_at_, overlay_bounces_, screen_key(overlay_name), by_user);
}

void TelemetryManager::notify_modal_closed(const std::string& component_name, bool by_user) {
    if (shutting_down_.load() || !initialized_.load()) {
        return;
    }
    note_close(modal_opened_at_, modal_bounces_, screen_key(component_name), by_user);
}

int* TelemetryManager::screen_time_bucket(std::unordered_map<std::string, int>& panel_active,
                                          std::unordered_map<std::string, int>& overlay_time,
                                          int& idle) const {
    if (screen_idle_) {
        return &idle;
    }
    if (!top_overlay_.empty()) {
        return &overlay_time[top_overlay_];
    }
    if (!current_panel_.empty()) {
        return &panel_active[current_panel_];
    }
    return nullptr;
}

void TelemetryManager::flush_screen_time(std::chrono::steady_clock::time_point now) {
    const int secs = whole_seconds(screen_segment_start_, now);
    if (secs <= 0) {
        return;
    }
    if (int* bucket = screen_time_bucket(panel_active_sec_, overlay_time_sec_, screen_idle_sec_)) {
        *bucket += secs;
    }
    screen_segment_start_ += std::chrono::seconds(secs);
}

void TelemetryManager::record_panel_usage() {
    if (shutting_down_.load() || !initialized_.load() || !enabled_.load()) {
        return;
    }

    // One instant for the event and the reset, so no second is reported twice
    // or dropped between them.
    const auto now = tracker_now();
    spdlog::debug("[TelemetryManager] Recording panel usage delta (seq={})", snapshot_seq_);
    json delta = panel_usage_delta(now);
    add_first_use_days(delta);
    json event = build_delta_event("panel_usage", delta);
    // The model lets usage split by printer; it is the hardware profile's own value.
    json printer = json::object();
    add_detected_model(printer);
    if (!printer.empty()) {
        event["printer"] = std::move(printer);
    }
    enqueue_event(std::move(event));
    reset_panel_usage_window(now, delta);
}

nlohmann::json
TelemetryManager::panel_usage_delta(std::chrono::steady_clock::time_point now) const {
    json delta;
    delta["session_duration_sec"] = whole_seconds(panel_window_start_, now);

    auto panel_time = panel_time_sec_;
    if (!current_panel_.empty()) {
        const int open = whole_seconds(panel_start_time_, now);
        if (open > 0) {
            panel_time[current_panel_] += open;
        }
    }
    delta["panel_time_sec"] = json(panel_time);
    delta["panel_visits"] = json(panel_visits_);
    delta["widget_interactions"] = json(widget_interactions_);
    delta["overlay_open_count"] = overlay_open_count_;
    delta["overlay_visits"] = json(overlay_visits_);

    auto panel_active = panel_active_sec_;
    auto overlay_time = overlay_time_sec_;
    int idle = screen_idle_sec_;
    if (const int open = whole_seconds(screen_segment_start_, now); open > 0) {
        if (int* bucket = screen_time_bucket(panel_active, overlay_time, idle)) {
            *bucket += open;
        }
    }
    delta["panel_active_sec"] = json(panel_active);
    delta["overlay_time_sec"] = json(overlay_time);
    delta["screen_idle_sec"] = idle;
    delta["modal_opens"] = json(modal_opens_);
    delta["overlay_bounces"] = json(overlay_bounces_);
    delta["modal_bounces"] = json(modal_bounces_);
    delta["disabled_taps"] = json(disabled_taps_);
    delta["touch_misses"] = json(touch_misses_);
    delta["camera_streams"] = json(camera_streams_);
    delta["tap_count"] = tap_count_;
    delta["feature_actions"] = feature_actions_json();
    delta["alert_outcomes"] = alert_outcomes_json();
    return delta;
}

void TelemetryManager::reset_panel_usage_window(std::chrono::steady_clock::time_point now,
                                                const nlohmann::json& reported) {
    if (!current_panel_.empty()) {
        advance_by_reported(panel_start_time_, now);
    }
    advance_by_reported(panel_window_start_, now);
    advance_by_reported(screen_segment_start_, now);
    clear_panel_accumulators();
    // Only what the report carried comes off: a use counted since stays.
    if (const auto* actions = helix::json_util::find_object(reported, "feature_actions")) {
        for (const auto& [k, v] : actions->items()) {
            if (const auto action = helix::usage::action_for_key(k)) {
                helix::usage::consume(*action,
                                      static_cast<uint32_t>(helix::json_util::as_int64(v)));
            }
        }
    }
    if (const auto* alerts = helix::json_util::find_object(reported, "alert_outcomes")) {
        for (const auto& [k, v] : alerts->items()) {
            if (const auto parsed = helix::alerts::parse_key(k)) {
                helix::alerts::consume(parsed->first, parsed->second,
                                       static_cast<uint32_t>(helix::json_util::as_int64(v)));
            }
        }
    }
}

void TelemetryManager::clear_panel_accumulators() {
    panel_time_sec_.clear();
    panel_visits_.clear();
    widget_interactions_.clear();
    overlay_open_count_ = 0;
    overlay_visits_.clear();
    panel_active_sec_.clear();
    overlay_time_sec_.clear();
    screen_idle_sec_ = 0;
    modal_opens_.clear();
    overlay_bounces_.clear();
    modal_bounces_.clear();
    disabled_taps_.clear();
    touch_misses_.clear();
    camera_streams_.clear();
    tap_count_ = 0;
}

void TelemetryManager::discard_usage_counts(std::chrono::steady_clock::time_point now) {
    clear_panel_accumulators();
    overlay_opened_at_.clear();
    modal_opened_at_.clear();
    for (auto& counter : helix::usage::counters()) {
        counter.store(0, std::memory_order_relaxed);
    }
    for (auto& per_alert : helix::alerts::counters()) {
        for (auto& counter : per_alert) {
            counter.store(0, std::memory_order_relaxed);
        }
    }
    panel_start_time_ = now;
    panel_window_start_ = now;
    screen_segment_start_ = now;
}

void TelemetryManager::set_screensaver_usage(helix::SaverUsage* usage) {
    saver_usage_ = usage;
}

void TelemetryManager::record_screensaver_usage() {
    if (shutting_down_.load() || !initialized_.load() || !enabled_.load() || !saver_usage_) {
        return;
    }

    const auto now = tracker_now();
    json delta = screensaver_usage_delta(now);
    if (delta_has_activity(delta)) {
        spdlog::debug("[TelemetryManager] Recording screensaver usage delta (seq={})",
                      snapshot_seq_);
        enqueue_event(build_delta_event("screensaver_usage", delta));
    }
    saver_usage_->reset_window(now);
}

nlohmann::json
TelemetryManager::screensaver_usage_delta(std::chrono::steady_clock::time_point now) const {
    json delta = json::object();
    if (!saver_usage_) {
        return delta;
    }
    const helix::SaverUsageWindow w = saver_usage_->window(now);
    delta["saver_shown_sec"] = json(w.shown_sec);
    delta["saver_starts"] = json(w.starts);
    delta["saver_woke_by_touch"] = json(w.woke_by_touch);
    delta["saver_stopped_other"] = json(w.stopped_other);
    delta["saver_too_heavy"] = json(w.too_heavy);
    delta["saver_settled_levels"] = json(w.settled_levels);
    return delta;
}

void TelemetryManager::notify_connection_state_changed(int state) {
    auto now = tracker_now();

    if (state == 2 && !connection_tracking_connected_) {
        // Transitioning to connected from disconnected. The window gets the
        // part of the outage it spans; the longest is the whole outage.
        if (connection_state_start_time_.time_since_epoch().count() > 0) {
            total_disconnected_sec_ += whole_seconds(connection_state_start_time_, now);
            longest_disconnect_sec_ =
                std::max(longest_disconnect_sec_, whole_seconds(outage_start_time_, now));
        }
        connect_count_++;
        connection_tracking_connected_ = true;
        connection_state_start_time_ = now;

        spdlog::trace("[TelemetryManager] Connection state: connected (count={})", connect_count_);
    } else if (state != 2 && connection_tracking_connected_) {
        // Transitioning from connected to disconnected
        if (connection_state_start_time_.time_since_epoch().count() > 0) {
            total_connected_sec_ += whole_seconds(connection_state_start_time_, now);
        }
        disconnect_count_++;
        connection_tracking_connected_ = false;
        connection_state_start_time_ = now;
        outage_start_time_ = now;

        spdlog::trace("[TelemetryManager] Connection state: disconnected (count={})",
                      disconnect_count_);
    } else if (connection_state_start_time_.time_since_epoch().count() == 0) {
        // First state notification — initialize tracking
        connection_tracking_connected_ = (state == 2);
        connection_state_start_time_ = now;
        outage_start_time_ = now;
        if (state == 2) {
            connect_count_++;
        }
        spdlog::trace("[TelemetryManager] Connection tracking initialized (connected={})",
                      connection_tracking_connected_);
    }
}

void TelemetryManager::notify_klippy_state_changed(int state) {
    if (state == 2) {
        klippy_shutdown_count_++;
        spdlog::trace("[TelemetryManager] Klippy shutdown (count={})", klippy_shutdown_count_);
    } else if (state == 3) {
        klippy_error_count_++;
        spdlog::trace("[TelemetryManager] Klippy error (count={})", klippy_error_count_);
    }
}

void TelemetryManager::record_connection_stability() {
    if (shutting_down_.load() || !initialized_.load() || !enabled_.load()) {
        return;
    }

    const auto now = tracker_now();
    spdlog::debug("[TelemetryManager] Recording connection stability delta (seq={})",
                  snapshot_seq_);
    enqueue_event(build_delta_event("connection_stability", connection_stability_delta(now)));
    reset_connection_window(now);
}

nlohmann::json
TelemetryManager::connection_stability_delta(std::chrono::steady_clock::time_point now) const {
    int connected_sec = total_connected_sec_;
    int disconnected_sec = total_disconnected_sec_;
    int longest_sec = longest_disconnect_sec_;
    if (connection_state_start_time_.time_since_epoch().count() > 0) {
        const int open = whole_seconds(connection_state_start_time_, now);
        if (connection_tracking_connected_) {
            connected_sec += open;
        } else {
            disconnected_sec += open;
            longest_sec = std::max(longest_sec, whole_seconds(outage_start_time_, now));
        }
    }

    json delta;
    delta["session_duration_sec"] = whole_seconds(connection_window_start_, now);
    delta["connect_count"] = connect_count_;
    delta["disconnect_count"] = disconnect_count_;
    delta["total_connected_sec"] = connected_sec;
    delta["total_disconnected_sec"] = disconnected_sec;
    delta["longest_disconnect_sec"] = longest_sec;
    delta["klippy_error_count"] = klippy_error_count_;
    delta["klippy_shutdown_count"] = klippy_shutdown_count_;
    return delta;
}

void TelemetryManager::reset_connection_window(std::chrono::steady_clock::time_point now) {
    if (connection_state_start_time_.time_since_epoch().count() > 0) {
        advance_by_reported(connection_state_start_time_, now);
    }
    advance_by_reported(connection_window_start_, now);
    connect_count_ = 0;
    disconnect_count_ = 0;
    total_connected_sec_ = 0;
    total_disconnected_sec_ = 0;
    longest_disconnect_sec_ = 0;
    klippy_error_count_ = 0;
    klippy_shutdown_count_ = 0;
}

void TelemetryManager::persist_usage_history() {
    if (!usage_history_) {
        return;
    }
    if (enabled_.load()) {
        usage_history_->save();
    } else if (usage_history_->has_wizard_state()) {
        usage_history_->save();
    } else {
        usage_history_->erase();
    }
}

void TelemetryManager::notify_wizard_step(const std::string& step, int order) {
    if (shutting_down_.load() || !initialized_.load() || !usage_history_ ||
        !is_telemetry_identifier(step)) {
        return;
    }
    usage_history_->wizard_step(step, order, wizard_time(wall_now_sec(), tracker_now(), boot_id_));
    persist_usage_history();
}

void TelemetryManager::notify_wizard_finished() {
    if (shutting_down_.load() || !initialized_.load() || !usage_history_) {
        return;
    }
    auto reports =
        usage_history_->wizard_finish(wizard_time(wall_now_sec(), tracker_now(), boot_id_));
    if (!enabled_.load()) {
        // Declined: nothing about this setup leaves the device or stays on it.
        usage_history_->erase();
        return;
    }
    for (const auto& report : reports) {
        enqueue_event(build_wizard_run_event(report));
    }
    persist_usage_history();
}

nlohmann::json TelemetryManager::build_wizard_run_event(const nlohmann::json& report) const {
    json event;
    stamp_envelope(event);
    event["event"] = "wizard_run";
    event["device_id"] = get_hashed_device_id();
    event["timestamp"] = get_timestamp();
    for (const char* key :
         {"furthest_step", "abandoned_step", "completed", "duration_sec", "attempt"}) {
        if (const auto* v = helix::json_util::find_member(report, key)) {
            event[key] = *v;
        }
    }
    return event;
}

namespace {

/// The feature_actions key that marks a run of @p run.
helix::usage::Action run_action(helix::telemetry::TrackedRun run) {
    switch (run) {
    case helix::telemetry::TrackedRun::Coach:
        return helix::usage::Action::CoachRunStarted;
    case helix::telemetry::TrackedRun::PaTower:
        return helix::usage::Action::PaTowerStarted;
    case helix::telemetry::TrackedRun::Calibration:
        return helix::usage::Action::CalibrationRunStarted;
    }
    return helix::usage::Action::CoachRunStarted;
}

constexpr helix::telemetry::TrackedRun kTrackedRuns[] = {helix::telemetry::TrackedRun::Coach,
                                                         helix::telemetry::TrackedRun::PaTower,
                                                         helix::telemetry::TrackedRun::Calibration};

} // namespace

int TelemetryManager::days_since_run(helix::telemetry::TrackedRun run) const {
    // A run counted since the last report ran today; the history has not seen it yet.
    if (helix::usage::pending(run_action(run)) > 0) {
        return 0;
    }
    if (!usage_history_) {
        return helix::kRunAgeCapDays;
    }
    return usage_history_->days_since(run, today_day(), helix::kRunAgeCapDays);
}

void TelemetryManager::add_first_use_days(nlohmann::json& delta) {
    if (!usage_history_) {
        return;
    }
    const int64_t today = today_day();
    usage_history_->first_seen_day(today);
    json first_use = json::object();
    if (const auto* actions = helix::json_util::find_object(delta, "feature_actions")) {
        for (const auto& [k, v] : actions->items()) {
            if (const auto days = usage_history_->mark_first_use(k, today)) {
                first_use[k] = *days;
            }
        }
        for (const auto run : kTrackedRuns) {
            if (actions->contains(std::string(helix::usage::key(run_action(run))))) {
                usage_history_->mark_run(run, today);
            }
        }
    }
    delta["feature_first_use_days"] = std::move(first_use);
    usage_history_->save();
}

nlohmann::json TelemetryManager::build_delta_event(const char* kind,
                                                   const nlohmann::json& payload) const {
    json event;
    stamp_envelope(event);
    event["event"] = kind;
    event["device_id"] = get_hashed_device_id();
    event["timestamp"] = get_timestamp();
    for (const auto& [key, value] : payload.items()) {
        event[key] = value;
    }
    event["snapshot_seq"] = snapshot_seq_;
    event["is_shutdown"] = is_shutdown_snapshot_;
    return event;
}

void TelemetryManager::save_accumulator() const {
    if (config_dir_.empty())
        return;

    const auto now = tracker_now();
    json state;
    state["boot_id"] = boot_id_;
    state["snapshot_seq"] = snapshot_seq_;
    state["app_version"] = HELIX_VERSION;
    state["app_platform"] = helix::platform::current_key();
    state["app_board"] = helix::board::current_info().key;
    state["persisted_at"] = get_timestamp();
    state["panel_usage"] = panel_usage_delta(now);
    state["connection_stability"] = connection_stability_delta(now);
    state["screensaver_usage"] = screensaver_usage_delta(now);

    const std::string path = (fs::path(config_dir_) / kAccumulatorFile).string();
    if (helix::text_io::write_file_atomic(path, helix::json_util::safe_dump(state, 2))) {
        spdlog::debug("[TelemetryManager] Accumulator saved to {} (seq={})", path, snapshot_seq_);
    } else {
        spdlog::warn("[TelemetryManager] Failed to save accumulator to {}: {}", path,
                     strerror(errno));
    }
}

void TelemetryManager::recover_accumulator() {
    const auto path = fs::path(config_dir_) / kAccumulatorFile;
    std::error_code ec;
    if (!fs::exists(path, ec)) {
        return;
    }

    json state;
    {
        std::ifstream ifs(path);
        state = json::parse(ifs, nullptr, false);
    }

    const std::string boot =
        state.is_object() ? helix::json_util::safe_string(state, "boot_id") : std::string();
    const int seq = state.is_object() ? helix::json_util::safe_int(state, "snapshot_seq", -1) : -1;
    if (boot.empty() || seq < 0) {
        // Not a delta accumulator (unparseable, or cumulative totals with no
        // boot to attribute them to). Sending it would double count.
        spdlog::info("[TelemetryManager] Discarding unrecoverable accumulator file {}",
                     path.string());
        fs::remove(path, ec);
        return;
    }

    if (!enabled_.load()) {
        spdlog::debug("[TelemetryManager] Accumulator discarded (telemetry disabled)");
        fs::remove(path, ec);
        return;
    }

    int recovered = 0;
    for (const char* kind : kDeltaKinds) {
        const auto* payload = helix::json_util::find_object(state, kind);
        if (payload == nullptr || !delta_has_activity(*payload)) {
            continue;
        }

        bool already_queued = false;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            already_queued = std::any_of(queue_.begin(), queue_.end(), [&](const json& e) {
                return helix::json_util::safe_string(e, "event") == kind &&
                       helix::json_util::safe_string(e, "boot_id") == boot &&
                       helix::json_util::safe_int(e, "snapshot_seq", -1) == seq;
            });
        }
        if (already_queued) {
            spdlog::debug("[TelemetryManager] Recovered {} seq={} is already queued", kind, seq);
            continue;
        }

        // Stamp, then restore the identity of the boot that accumulated it: its build,
        // platform and board, not the running binary's.
        json recovered_payload = *payload;
        if (std::string_view(kind) == "panel_usage") {
            sanitize_panel_usage(recovered_payload);
        }
        json event = build_delta_event(kind, recovered_payload);
        event["boot_id"] = boot;
        event["snapshot_seq"] = seq;
        event["is_shutdown"] = false;
        // A file written by a build that did not record its platform and board leaves
        // them "unknown": the current binary may be a different build of the device.
        event["app_version"] = helix::json_util::safe_string(state, "app_version", "unknown");
        event["app_platform"] = helix::json_util::safe_string(state, "app_platform", "unknown");
        event["app_board"] = helix::json_util::safe_string(state, "app_board", "unknown");
        event["timestamp"] = helix::json_util::safe_string(state, "persisted_at", get_timestamp());
        enqueue_event(std::move(event));
        ++recovered;
    }

    // The queue must hold the recovered deltas before the file goes, or a
    // second power cut loses them.
    if (recovered > 0) {
        save_queue();
    }
    fs::remove(path, ec);
    spdlog::info("[TelemetryManager] Recovered {} delta(s) from boot {} (seq={})", recovered, boot,
                 seq);
}
