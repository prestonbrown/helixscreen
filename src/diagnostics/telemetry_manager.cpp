// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "system/telemetry_manager.h"

#include "app_globals.h"
#include "board_identity.h"
#include "config.h"
#include "core/file_io.h"
#include "helix_thread.h"
#include "host_identity.h"
#include "json_utils.h"
#include "panel_widget_registry.h"
#include "platform_table.h"
#include "printer_detector.h"
#include "printer_profile_state.h"
#include "printer_state.h"
#include "random_bytes.h"
#include "runtime_config.h"
#include "system/device_identity.h"
#include "system/ingest_client.h"
#include "system/sha256_util.h"
#include "system/telemetry_outcomes.h"
#include "system/usage_history.h"
#include "telemetry_manager_internal.h"
#include "version.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <optional>
#include <utility>

using json = nlohmann::json;
namespace fs = std::filesystem;
using namespace helix;
using namespace telemetry_manager_detail;

namespace {

/// Delta fields that add when two windows merge, and the one that takes the max.
constexpr const char* kDeltaSummedFields[] = {"session_duration_sec", "overlay_open_count",
                                              "connect_count",        "disconnect_count",
                                              "total_connected_sec",  "total_disconnected_sec",
                                              "klippy_error_count",   "klippy_shutdown_count",
                                              "screen_idle_sec",      "tap_count"};
constexpr const char* kDeltaSummedMaps[] = {
    "panel_time_sec",         "panel_visits",        "widget_interactions", "overlay_visits",
    "panel_active_sec",       "overlay_time_sec",    "modal_opens",         "feature_actions",
    "feature_first_use_days", "overlay_bounces",     "modal_bounces",       "saver_shown_sec",
    "saver_starts",           "saver_woke_by_touch", "saver_stopped_other", "saver_too_heavy",
    "saver_settled_levels",   "disabled_taps",       "touch_misses",        "alert_outcomes",
    "camera_streams"};

constexpr const char* kDeltaMaxField = "longest_disconnect_sec";

bool is_delta_event(const json& event) {
    const std::string kind = helix::json_util::safe_string(event, "event");
    return std::any_of(std::begin(kDeltaKinds), std::end(kDeltaKinds),
                       [&](const char* k) { return kind == k; });
}

/// Fold an older window of the same kind into @p newer, which keeps its own
/// identity (boot_id, snapshot_seq, timestamp) so the merged row is the newer
/// row with the older one's activity added.
void merge_older_delta(json& newer, const json& older) {
    using helix::json_util::as_int64;
    for (const char* field : kDeltaSummedFields) {
        auto it = older.find(field);
        if (it != older.end()) {
            newer[field] = as_int64(newer[field]) + as_int64(*it);
        }
    }
    for (const char* map : kDeltaSummedMaps) {
        auto* it = helix::json_util::find_object(older, map);
        if (it == nullptr) {
            continue;
        }
        json& into = newer[map];
        if (!into.is_object()) {
            into = json::object();
        }
        for (const auto& [name, value] : it->items()) {
            into[name] = as_int64(into[name]) + as_int64(value);
        }
    }
    auto it = older.find(kDeltaMaxField);
    if (it != older.end()) {
        newer[kDeltaMaxField] = std::max(as_int64(newer[kDeltaMaxField]), as_int64(*it));
    }
}

} // namespace

namespace helix::telemetry_manager_detail {

bool set_aside_unreadable(const std::string& path) {
    const auto stamp = std::chrono::duration_cast<std::chrono::seconds>(
                           std::chrono::system_clock::now().time_since_epoch())
                           .count();
    const std::string aside = fmt::format("{}.unreadable-{}", path, stamp);
    std::error_code ec;
    fs::rename(path, aside, ec);
    if (ec) {
        spdlog::error("[TelemetryManager] Could not set unreadable {} aside: {}", path,
                      ec.message());
        return false;
    }
    spdlog::warn("[TelemetryManager] Set unreadable {} aside as {}", path, aside);
    return true;
}

bool mock_printer_in_use() {
    const RuntimeConfig* rc = get_runtime_config();
    return rc != nullptr && rc->should_mock_moonraker();
}

/// Strip instance suffix for aggregation (e.g., "favorite_macro:2" -> "favorite_macro")
std::string strip_instance_suffix(const std::string& id) {
    auto colon = id.find(':');
    return (colon != std::string::npos) ? id.substr(0, colon) : id;
}

/// [a-z0-9_]{1,max_len}: a value sent as-is that can carry no free text.
bool is_telemetry_identifier(const std::string& value, size_t max_len) {
    return !value.empty() && value.size() <= max_len &&
           std::all_of(value.begin(), value.end(), [](char c) {
               return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_';
           });
}

/// Sets printer["detected_model"] to the saved printer type, "user_defined" for a
/// model name the user typed; leaves it unset when no type is known.
void add_detected_model(json& printer) {
    const auto& ptype = get_printer_state().profile_state().printer_type();
    if (!ptype.empty()) {
        printer["detected_model"] = PrinterDetector::telemetry_name(ptype);
    }
}

/// @p id when it is a plain identifier, else "other": a screen, dialog or
/// widget id never carries free text.
std::string screen_key(const std::string& id) {
    return is_telemetry_identifier(id, kMaxScreenIdLen) ? id : std::string("other");
}

/// The id a home widget is reported under. A plugin's widget is "plugin_widget"
/// (its id is the plugin author's text); an id no built-in widget has is "other".
std::string home_widget_key(const std::string& base_id) {
    const helix::PanelWidgetDef* def = helix::find_widget_def(base_id);
    if (def == nullptr) {
        return "other";
    }
    if (def->category == helix::WidgetCategory::Plugins) {
        return "plugin_widget";
    }
    return screen_key(base_id);
}

} // namespace helix::telemetry_manager_detail

// Singleton

TelemetryManager& TelemetryManager::instance() {
    static TelemetryManager inst;
    return inst;
}

std::optional<bool>
TelemetryManager::classify_moonraker_locality(const std::string& websocket_url) {
    if (websocket_url.empty()) {
        return std::nullopt;
    }

    const std::string host = helix::extract_host_from_websocket_url(websocket_url);
    if (host.empty()) {
        return std::nullopt;
    }

    return helix::is_moonraker_on_same_host(host);
}

TelemetryManager::~TelemetryManager() {
    if (initialized_.load()) {
        shutdown();
    }
}

// Lifecycle

void TelemetryManager::init(const std::string& config_dir, const std::string& identity_dir) {
    if (initialized_.load()) {
        spdlog::debug("[TelemetryManager] Already initialized, skipping");
        return;
    }

    spdlog::debug("[TelemetryManager] Initializing with config dir: {}", config_dir);

    config_dir_ = config_dir;
    helix::telemetry_context::load_persisted_gl_renderer();
    identity_dir_ = identity_dir.empty() ? config_dir : identity_dir;

    // Reset in-memory state for clean initialization
    enabled_.store(false);
    shutting_down_.store(false);
    had_update_restart_ = false;
    crash_event_queued_ = false;
    init_time_ = std::chrono::steady_clock::now();
    {
        std::lock_guard<std::mutex> lock(mutex_);
        queue_.clear();
        in_flight_ = 0;
        attempted_ = 0;
        retired_ids_.clear();
    }
    deletion_sending_ = false;
    deletion_done_.store(false);
    identity_unsaved_ = false;
    deletion_backoff_hours_ = 0;
    deletion_attempted_at_ = {};
    if (!post_) {
        post_ = [](const std::string& url, const std::string& body, int timeout_sec) {
            return helix::ingest::post(url, body, timeout_sec);
        };
    }

    // Reset session trackers
    current_panel_.clear();
    top_overlay_.clear();
    screen_idle_ = false;
    discard_usage_counts(tracker_now());
    connect_count_ = 0;
    disconnect_count_ = 0;
    total_connected_sec_ = 0;
    total_disconnected_sec_ = 0;
    longest_disconnect_sec_ = 0;
    klippy_error_count_ = 0;
    klippy_shutdown_count_ = 0;
    connection_tracking_connected_ = false;
    connection_state_start_time_ = {};
    outage_start_time_ = {};
    connection_window_start_ = panel_window_start_;
    error_rate_limit_.clear();
    filament_op_failures_ = 0;
    filament_op_last_failure_.clear();
    filament_op_pool_.clear();
    snapshot_seq_ = 0;
    frame_ring_count_ = 0;
    frame_ring_idx_ = 0;
    panel_names_.clear();
    current_panel_id_ = 0;
    pending_settings_changes_.clear();
    is_shutdown_snapshot_ = false;

    try {
        fs::create_directories(config_dir_);
    } catch (const fs::filesystem_error& e) {
        spdlog::error("[TelemetryManager] Failed to create config dir '{}': {}", config_dir_,
                      e.what());
    }

    if (identity_dir_ != config_dir_) {
        std::error_code ec;
        fs::create_directories(identity_dir_, ec);
        if (ec) {
            spdlog::error("[TelemetryManager] Failed to create identity dir '{}': {}",
                          identity_dir_, ec.message());
        }
    }

    ensure_device_id();

    // One id per init(); never persisted, so a restart is a new boot.
    boot_id_ = generate_boot_id();

    load_queue();

    usage_history_ = std::make_unique<helix::telemetry::UsageHistory>(
        identity_dir_ + "/" + helix::telemetry::kUsageHistoryFile);
    usage_history_->load();

    // Before the enabled state is read and anything is recorded or sent.
    resume_unfinished_deletion();

    // Load enabled state from settings.json via Config singleton (the single
    // source of truth shared with SystemSettingsManager). A telemetry_config.json
    // left by older installs is folded in by migrate_v13_to_v14() in
    // config_migrations.cpp, which runs before Config finishes loading, so by
    // now /telemetry_enabled is already authoritative. Nothing else may sync
    // this value at startup: a second writer would disable telemetry for
    // anyone whose settings.json lacks the key.
    {
        Config* cfg = Config::get_instance();
        const bool user_enabled = cfg->get<bool>("/telemetry_enabled", false);
        enabled_.store(user_enabled && !mock_printer_in_use());
        spdlog::debug("[TelemetryManager] Loaded enabled state: {}{}",
                      user_enabled ? "true" : "false",
                      user_enabled && !enabled_.load() ? " (inactive: mock printer)" : "");
    }

    // A wizard run the last process left open was abandoned there. With
    // telemetry off it waits for a later run that ends with an opt-in, unless
    // setup is already done and no such run is coming.
    const bool had_wizard_state = usage_history_->has_wizard_state();
    usage_history_->wizard_abandon_open();
    if (enabled_.load()) {
        for (const auto& report : usage_history_->take_wizard_reports()) {
            enqueue_event(build_wizard_run_event(report));
        }
    } else if (Config::get_instance()->get<bool>("/wizard_completed", false)) {
        usage_history_->take_wizard_reports();
    }
    if (had_wizard_state) {
        persist_usage_history();
    }

    // Send what an unclean exit left unsent (respects opt-in)
    recover_accumulator();

    // Check for crash file from a previous session (respects opt-in)
    check_previous_crash();

    // Check for update success flag from a previous session
    check_previous_update();

    initialized_.store(true);
    spdlog::info("[TelemetryManager] Initialization complete (enabled={}, queue={})",
                 enabled_.load() ? "true" : "false", queue_size());
}

void TelemetryManager::shutdown() {
    if (!initialized_.load()) {
        spdlog::debug("[TelemetryManager] Not initialized, skipping shutdown");
        return;
    }

    spdlog::debug("[TelemetryManager] Shutting down...");

    is_shutdown_snapshot_ = true;

    flush_settings_changes();

    // Record session-summary events before shutting down
    record_panel_usage();
    record_connection_stability();
    record_screensaver_usage();
    record_performance_snapshot();
    // Drain the final AsyncLifetime skip window. is_shutdown_snapshot_ is true
    // so record_async_lifetime_snapshot emits even if this window's count is
    // zero — that zero confirms no orphan work survived to shutdown.
    record_async_lifetime_snapshot();
    flush_filament_ops();

    shutting_down_.store(true);

    // Stop auto-send timer first (LVGL call — skip if LVGL already torn down)
    if (lv_is_initialized()) {
        stop_auto_send();
        if (deletion_timer_) {
            lv_timer_delete(deletion_timer_);
            deletion_timer_ = nullptr;
        }
    } else {
        deletion_timer_ = nullptr;
        auto_send_timer_ = nullptr;
        snapshot_timer_ = nullptr;
        settings_debounce_timer_ = nullptr;
    }

    save_queue();

    // The shutdown deltas above hold everything; nothing is left to recover.
    std::error_code ec;
    fs::remove(fs::path(config_dir_) / kAccumulatorFile, ec);

    if (send_thread_.joinable()) {
        spdlog::debug("[TelemetryManager] Joining send thread...");
        send_thread_.join();
    }
    if (deletion_thread_.joinable()) {
        deletion_thread_.join();
    }
    deletion_listener_ = nullptr;

    initialized_.store(false);
    shutting_down_.store(false);
    spdlog::debug("[TelemetryManager] Shutdown complete");
}

// Enable / Disable

void TelemetryManager::set_enabled(bool enabled) {
    const bool active = enabled && !mock_printer_in_use();
    const bool was_active = enabled_.exchange(active);
    // Startup re-asserts the loaded value; only a change is news.
    spdlog::log(active != was_active ? spdlog::level::info : spdlog::level::debug,
                "[TelemetryManager] Telemetry {}{}", enabled ? "enabled" : "disabled",
                enabled && !active ? " (inactive: mock printer)" : "");

    // Start/stop auto-send timer based on enabled state.
    // The timer triggers DNS resolution (HTTP request to telemetry.helixscreen.org)
    // which crashes on statically-linked platforms (AD5M/CC1) where glibc NSS
    // modules are dynamically loaded with ABI mismatches. Only run when enabled.
    if (active && discovery_complete_) {
        start_auto_send();
    } else if (!active) {
        stop_auto_send();
        // Operations counted while it was on are not sent once it is off.
        std::lock_guard<std::mutex> lock(mutex_);
        filament_op_pool_.clear();
    }
    // Turning telemetry off forgets the dates it kept; the startup re-assert
    // of an already-off setting is no turn-off.
    if (was_active && !active && usage_history_) {
        usage_history_->erase();
    }
    // Nothing done while telemetry is off is reported: what was counted before
    // either edge is dropped, so a window starts at the turn-on.
    if (was_active != active) {
        discard_usage_counts(tracker_now());
    }

    // NOTE: set_enabled() must be called from the LVGL thread since it
    // creates/deletes LVGL timers above. enabled_ is atomic for safe reads
    // from any thread, but the function itself is LVGL-thread-only.

    // Persist to settings.json via Config (single source of truth).
    // SystemSettingsManager::set_telemetry_enabled() also calls this path,
    // so this is the one writer of /telemetry_enabled.
    Config* cfg = Config::get_instance();
    cfg->set<bool>("/telemetry_enabled", enabled);
    cfg->save();
    spdlog::debug("[TelemetryManager] Persisted enabled state to settings.json");
}

bool TelemetryManager::is_enabled() const {
    return enabled_.load();
}

// Queue Management

size_t TelemetryManager::queue_size() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return queue_.size();
}

nlohmann::json TelemetryManager::get_queue_snapshot() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return json(queue_);
}

void TelemetryManager::keep_only_newest_crash() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto crash = std::find_if(queue_.rbegin(), queue_.rend(), [](const json& queued) {
            return helix::json_util::safe_string(queued, "event") == "crash";
        });
        std::remove_reference_t<decltype(queue_)> kept;
        if (crash != queue_.rend()) {
            kept.push_back(std::move(*crash));
        }
        spdlog::info("[TelemetryManager] Usage sharing is off: {} queued events dropped unsent",
                     queue_.size() - kept.size());
        queue_ = std::move(kept);
        attempted_ = 0;
        events_dropped_since_send_ = 0;
    }
    save_queue();
}

void TelemetryManager::clear_queue() {
    std::lock_guard<std::mutex> lock(mutex_);
    queue_.clear();
    filament_op_pool_.clear();
    attempted_ = 0;
    in_flight_ = 0;
    ++queue_generation_;
    // A purge ends the window the count describes. Carrying it forward would
    // mark the first batch after the next opt-in as incomplete when nothing
    // from that window was ever discarded.
    events_dropped_since_send_ = 0;
    spdlog::info("[TelemetryManager] Queue cleared");
}

void TelemetryManager::clear_all_data() {
    clear_queue();
    if (usage_history_) {
        usage_history_->erase();
    }
}

// Transmission

nlohmann::json TelemetryManager::build_batch() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return front_batch_locked();
}

nlohmann::json TelemetryManager::front_batch_locked() const {
    size_t batch_size = std::min(queue_.size(), kMaxBatchSize);
    return json(std::vector<json>(queue_.begin(), queue_.begin() + static_cast<long>(batch_size)));
}

bool TelemetryManager::remove_sent_events(size_t count, std::optional<uint64_t> generation) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (generation && *generation != queue_generation_) {
        return false;
    }
    size_t to_remove = std::min(count, queue_.size());
    queue_.erase(queue_.begin(), queue_.begin() + static_cast<long>(to_remove));
    in_flight_ = 0;
    attempted_ -= std::min(attempted_, to_remove);
    spdlog::debug("[TelemetryManager] Removed {} sent events, {} remaining", to_remove,
                  queue_.size());

    // The server has no way to tell a quiet window from a lossy one, so a
    // batch that follows a discard is an incomplete record of the span it
    // covers. Reporting it here rather than in enqueue_event() costs one line
    // per send window instead of one per discarded event.
    if (events_dropped_since_send_ > 0) {
        spdlog::warn("[TelemetryManager] {} events were discarded unsent before this batch — "
                     "the window it covers is incomplete",
                     events_dropped_since_send_);
        events_dropped_since_send_ = 0;
    }
    return true;
}

nlohmann::json TelemetryManager::claim_batch() {
    std::lock_guard<std::mutex> lock(mutex_);
    json batch = front_batch_locked();
    in_flight_ = batch.size();
    claimed_generation_ = queue_generation_;
    attempted_ = std::max(attempted_, in_flight_);
    return batch;
}

void TelemetryManager::release_in_flight() {
    std::lock_guard<std::mutex> lock(mutex_);
    in_flight_ = 0;
}

void TelemetryManager::try_send(bool force) {
    // `force` (crash-bundle consent path) bypasses the opt-in gate and the
    // send-interval backoff, but never the initialized/shutting-down guards.
    if ((!enabled_.load() && !force) || !initialized_.load() || shutting_down_.load()) {
        return;
    }

    if (queue_size() == 0) {
        spdlog::debug("[TelemetryManager] try_send: queue empty, nothing to send");
        return;
    }

    auto now = std::chrono::steady_clock::now();
    int backoff = backoff_multiplier_.load();
    auto interval = next_attempt_delay(backoff);

    if (!force && send_attempted_ && now - last_send_time_ < interval) {
        spdlog::debug("[TelemetryManager] try_send: too soon (backoff={}x), skipping", backoff);
        return;
    }

    // Join the previous send thread if one was started. Reassigning a thread
    // that is still joinable is std::terminate, so this waits for its POST.
    if (send_thread_.joinable()) {
        send_thread_.join();
    }

    // Sharing is off, so this is a consented crash report: nothing else may go.
    // After the join above, no send holds rows by their position.
    if (!enabled_.load()) {
        keep_only_newest_crash();
    }

    auto batch = claim_batch();
    if (batch.empty()) {
        return;
    }

    last_send_time_ = now;
    send_attempted_ = true;

    spdlog::debug("[TelemetryManager] Sending batch of {} events", batch.size());

    // Send on background thread; joined on next try_send() call or shutdown().
    // Wrap — EAGAIN under thread exhaustion throws std::system_error ([L083]).
    // claim_batch() above copies the front of queue_ and marks it in flight;
    // events leave only through remove_sent_events() inside do_send on
    // success. If the thread never starts, nothing will release the claim, so
    // it is released here and the next try_send tick retries the same events.
    try {
        send_thread_ = helix::make_thread([this, batch = std::move(batch)]() { do_send(batch); });
    } catch (const std::system_error& e) {
        release_in_flight();
        spdlog::error("[TelemetryManager] Failed to spawn send thread: {} — events remain "
                      "queued for next try_send",
                      e.what());
    }
}

void TelemetryManager::do_send(const nlohmann::json& batch) {
    // However the send ends, its batch stops being in flight.
    struct InFlightRelease {
        TelemetryManager* self;
        ~InFlightRelease() {
            self->release_in_flight();
        }
    } in_flight_release{this};

    try {
        // transport_available() makes no request of its own: off Android it
        // only asks whether a CA bundle exists. It is checked before any HTTPS
        // request because on devices without one (e.g., AD5M stock firmware),
        // glibc's NSS resolver can crash with SIGSEGV during SSL handshake.
        if (!ssl_verified_) {
            if (!helix::ingest::transport_available()) {
                spdlog::warn("[TelemetryManager] No CA certificate bundle found — telemetry "
                             "sends disabled. Set SSL_CERT_FILE or install ca-certificates.");
                // Don't crash — just disable telemetry sends
                send_disabled_ = true;
            }
            ssl_verified_ = true;
        }
        if (send_disabled_) {
            return;
        }

        // One send window drains the whole queue. Sending a single batch per
        // window caps throughput at kMaxBatchSize per kSendInterval, which is
        // below the rate the periodic producers enqueue at, so the queue sits
        // saturated and enqueue_event() discards the oldest events for good
        // (prestonbrown/helixscreen#1476). The bound stops a producer that
        // outruns the drain from spinning this thread.
        nlohmann::json pending = batch;

        for (size_t attempt = 0; attempt < kMaxBatchesPerSend; ++attempt) {
            uint64_t generation = 0;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                generation = claimed_generation_;
            }
            auto [status_code, resp_body] =
                post_(kEndpointUrl, helix::json_util::safe_dump(pending), 30);

            if (shutting_down_.load()) {
                spdlog::debug("[TelemetryManager] Shutting down, aborting send result processing");
                return;
            }

            if (status_code < 200 || status_code >= 300) {
                // Failure: keep events, increase backoff
                int new_backoff = std::min(backoff_multiplier_.load() * 2, kMaxBackoffMultiplier);
                spdlog::warn(
                    "[TelemetryManager] Send failed (HTTP {}), will retry with backoff={}x",
                    status_code, new_backoff);
                backoff_multiplier_.store(new_backoff);
                return;
            }

            // Success: remove sent events from queue and persist
            spdlog::info("[TelemetryManager] Successfully sent {} events (HTTP {})", pending.size(),
                         status_code);
            backoff_multiplier_.store(1);
            if (!remove_sent_events(pending.size(), generation)) {
                return; // the queue was cleared while this batch was being sent
            }
            save_queue();

            // Sharing turned off while this ran: the rest stays unsent.
            if (!enabled_.load()) {
                return;
            }

            pending = claim_batch();
            if (pending.empty()) {
                return;
            }
        }

        spdlog::debug("[TelemetryManager] Drain bound reached, {} events left for the next send",
                      queue_size());
    } catch (const std::exception& e) {
        spdlog::error("[TelemetryManager] Send exception: {}", e.what());
        backoff_multiplier_.store(std::min(backoff_multiplier_.load() * 2, kMaxBackoffMultiplier));
    }
}

// Auto-send Scheduler

void TelemetryManager::start_auto_send() {
    discovery_complete_ = true;

    if (!is_enabled()) {
        spdlog::debug("[TelemetryManager] Telemetry disabled, skipping auto-send timer");
        return;
    }

    if (auto_send_timer_) {
        spdlog::debug("[TelemetryManager] Auto-send timer already running");
        return;
    }

    auto_send_initial_fired_ = false;

    auto_send_timer_ = lv_timer_create(
        [](lv_timer_t* timer) {
            auto* self = static_cast<TelemetryManager*>(lv_timer_get_user_data(timer));
            if (!self)
                return;

            // After the initial delay fires, switch to the normal hourly interval
            if (!self->auto_send_initial_fired_) {
                self->auto_send_initial_fired_ = true;
                lv_timer_set_period(timer, kAutoSendIntervalMs);
            }

            if (self->is_enabled()) {
                self->on_auto_send_tick();
            }
        },
        kInitialSendDelayMs, this);

    spdlog::debug("[TelemetryManager] Auto-send timer started (initial delay: {}s, interval: {}s)",
                  kInitialSendDelayMs / 1000, kAutoSendIntervalMs / 1000);

    start_snapshot_timer();
    start_frame_perf_timer();
}

void TelemetryManager::on_auto_send_tick() {
    spdlog::debug("[TelemetryManager] Auto-send timer fired");
    try_send();
    record_memory_snapshot("hourly");
    // Events are not saved as they are enqueued, and the unsent window lives
    // only in memory: both are persisted here.
    save_queue();
    save_accumulator();
}

std::chrono::steady_clock::time_point TelemetryManager::tracker_now() const {
    return manual_clock_ ? *manual_clock_ : std::chrono::steady_clock::now();
}

int64_t TelemetryManager::wall_now_sec() const {
    return manual_wall_sec_ ? *manual_wall_sec_ : static_cast<int64_t>(std::time(nullptr));
}

int64_t TelemetryManager::today_day() const {
    return manual_day_ ? *manual_day_
                       : helix::telemetry::utc_day(static_cast<std::time_t>(wall_now_sec()));
}

void TelemetryManager::stop_auto_send() {
    if (auto_send_timer_) {
        lv_timer_delete(auto_send_timer_);
        auto_send_timer_ = nullptr;
        spdlog::info("[TelemetryManager] Auto-send timer stopped");
    }
    stop_snapshot_timer();
    stop_frame_perf_timer();
    stop_settings_debounce_timer();
}

// Device ID Utilities

std::string TelemetryManager::generate_boot_id() {
    unsigned char bytes[8];
    fill_random_bytes(bytes, sizeof(bytes));
    char hex[17];
    std::snprintf(hex, sizeof(hex), "%02x%02x%02x%02x%02x%02x%02x%02x", bytes[0], bytes[1],
                  bytes[2], bytes[3], bytes[4], bytes[5], bytes[6], bytes[7]);
    return std::string(hex);
}

void TelemetryManager::stamp_envelope(json& event) const {
    event["schema_version"] = kSchemaVersion;
    event["app_version"] = HELIX_VERSION;
    event["app_platform"] = helix::platform::current_key();
    event["app_board"] = helix::board::current_info().key;
    event["boot_id"] = boot_id_;
}

std::string TelemetryManager::generate_uuid_v4() {
    unsigned char bytes[16];
    fill_random_bytes(bytes, sizeof(bytes));

    // Set version 4 (bits 12-15 of time_hi_and_version)
    bytes[6] = (bytes[6] & 0x0F) | 0x40;

    // Set variant RFC 4122 (bits 6-7 of clock_seq_hi_and_reserved)
    bytes[8] = (bytes[8] & 0x3F) | 0x80;

    // Format as 8-4-4-4-12
    char uuid[37];
    std::snprintf(uuid, sizeof(uuid),
                  "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x", bytes[0],
                  bytes[1], bytes[2], bytes[3], bytes[4], bytes[5], bytes[6], bytes[7], bytes[8],
                  bytes[9], bytes[10], bytes[11], bytes[12], bytes[13], bytes[14], bytes[15]);

    return std::string(uuid);
}

std::string TelemetryManager::hash_device_id(const std::string& uuid, const std::string& salt) {
    // Double-hash: SHA-256(SHA-256(uuid) + salt)
    std::string first_hash = helix::sha256_hex(uuid);
    std::string combined = first_hash + salt;
    return helix::sha256_hex(combined);
}

// Persistence

void TelemetryManager::save_queue() const {
    std::lock_guard<std::mutex> lock(mutex_);
    try {
        std::string path = get_queue_path();
        if (helix::text_io::write_file_atomic(path, helix::json_util::safe_dump(json(queue_), 2))) {
            spdlog::trace("[TelemetryManager] Saved {} events to {}", queue_.size(), path);
        } else {
            spdlog::warn("[TelemetryManager] Failed to write queue file {}: {}", path,
                         strerror(errno));
        }
    } catch (const std::exception& e) {
        spdlog::error("[TelemetryManager] Failed to save queue: {}", e.what());
    }
}

void TelemetryManager::load_queue() {
    std::lock_guard<std::mutex> lock(mutex_);
    try {
        std::string path = get_queue_path();
        std::ifstream file(path);
        if (!file.good()) {
            spdlog::debug("[TelemetryManager] No queue file at {}, starting with empty queue",
                          path);
            return;
        }

        // An empty file is not a corrupt queue: start fresh rather than let
        // json::parse() report it as one.
        if (file.peek() == std::ifstream::traits_type::eof()) {
            spdlog::debug("[TelemetryManager] Queue file is empty, starting fresh");
            return;
        }

        json arr = json::parse(file);
        if (!arr.is_array()) {
            spdlog::warn("[TelemetryManager] Queue file is not a JSON array, ignoring");
            return;
        }

        queue_.clear();
        for (auto& event : arr) {
            queue_.push_back(std::move(event));
        }

        while (queue_.size() > kMaxQueueSize) {
            queue_.erase(queue_.begin());
        }

        // A previous process may have delivered any of these without living to
        // remove them, so none is a merge target.
        attempted_ = queue_.size();

        spdlog::info("[TelemetryManager] Loaded {} events from queue", queue_.size());
    } catch (const json::exception& e) {
        spdlog::warn("[TelemetryManager] Failed to parse queue file (corrupt?): {}", e.what());
        queue_.clear();
    } catch (const std::exception& e) {
        spdlog::warn("[TelemetryManager] Failed to load queue: {}", e.what());
    }
}

// Internal Helpers

void TelemetryManager::enqueue_event(nlohmann::json event) {
    std::lock_guard<std::mutex> lock(mutex_);

    if (!retired_ids_.empty() &&
        std::find(retired_ids_.begin(), retired_ids_.end(),
                  helix::json_util::safe_string(event, "device_id")) != retired_ids_.end()) {
        return;
    }

    if (queue_.size() >= kMaxQueueSize) {
        const size_t first_free = std::min(in_flight_, queue_.size());
        const std::string kind = helix::json_util::safe_string(event, "event");
        const bool delta = is_delta_event(event);

        if (delta) {
            // A row a send has attempted may already be stored. It may only be
            // resent as it is, where its key dedups; merging would report its
            // window again under the new seq. Rows of another boot stay apart
            // so per-boot and per-version attribution holds.
            const size_t first_mergeable =
                std::min(std::max(in_flight_, attempted_), queue_.size());
            const std::string boot = helix::json_util::safe_string(event, "boot_id");
            for (size_t i = queue_.size(); i-- > first_mergeable;) {
                if (helix::json_util::safe_string(queue_[i], "event") == kind &&
                    helix::json_util::safe_string(queue_[i], "boot_id") == boot) {
                    merge_older_delta(event, queue_[i]);
                    queue_[i] = std::move(event);
                    spdlog::debug("[TelemetryManager] Queue at capacity ({}), merged {} delta",
                                  kMaxQueueSize, kind);
                    return;
                }
            }
        }

        events_dropped_since_send_++;
        auto victim = std::find_if(queue_.begin() + static_cast<long>(first_free), queue_.end(),
                                   [](const json& queued) { return !is_delta_event(queued); });
        if (victim == queue_.end()) {
            if (delta) {
                spdlog::warn("[TelemetryManager] Queue at capacity ({}) with nothing evictable, "
                             "dropping incoming {} delta: its window is lost",
                             kMaxQueueSize, kind);
            } else {
                spdlog::debug("[TelemetryManager] Queue at capacity ({}) with nothing evictable, "
                              "dropping incoming {} event",
                              kMaxQueueSize, kind);
            }
            return;
        }
        spdlog::debug("[TelemetryManager] Queue at capacity ({}), dropping oldest {} event",
                      kMaxQueueSize, helix::json_util::safe_string(*victim, "event"));
        if (static_cast<size_t>(victim - queue_.begin()) < attempted_) {
            --attempted_;
        }
        queue_.erase(victim);
    }

    queue_.push_back(std::move(event));
    spdlog::trace("[TelemetryManager] Event enqueued, queue size: {}", queue_.size());
}

std::string TelemetryManager::get_hashed_device_id() const {
    std::lock_guard<std::mutex> lock(identity_mutex_);
    return hash_device_id(device_uuid_, device_salt_);
}

std::string TelemetryManager::get_timestamp() const {
    auto now = std::chrono::system_clock::now();
    auto time_t_now = std::chrono::system_clock::to_time_t(now);

    struct tm utc_tm;
#ifdef _WIN32
    gmtime_s(&utc_tm, &time_t_now);
#else
    gmtime_r(&time_t_now, &utc_tm);
#endif

    char buf[32];
    std::strftime(buf, sizeof(buf), "%Y-%m-%dT%H:%M:%SZ", &utc_tm);
    return std::string(buf);
}

namespace helix::telemetry_manager_detail {

std::optional<std::pair<std::string, std::string>> read_device_identity(const std::string& path) {
    const json data = json::parse(helix::text_io::read_file(path).value_or(""), nullptr, false);
    if (!data.is_object()) {
        return std::nullopt;
    }
    std::string uuid = helix::json_util::safe_string(data, "uuid", "");
    std::string salt = helix::json_util::safe_string(data, "salt", "");
    if (uuid.empty() || salt.empty()) {
        return std::nullopt;
    }
    return std::make_pair(std::move(uuid), std::move(salt));
}

} // namespace helix::telemetry_manager_detail

void helix::telemetry::move_device_identity(const std::string& from, const std::string& to) {
    std::error_code ec;
    if (from == to || !fs::exists(from, ec)) {
        return;
    }
    const auto old_identity = read_device_identity(from);
    if (old_identity && fs::exists(to, ec) && !read_device_identity(to)) {
        if (!set_aside_unreadable(to)) {
            spdlog::error("[TelemetryManager] Keeping {}: {} is in the way", from, to);
            return;
        }
    }
    if (fs::exists(to, ec)) {
        if (old_identity && read_device_identity(to) == old_identity) {
            fs::remove(from, ec);
            spdlog::info("[TelemetryManager] Removed duplicate device identity {}", from);
        } else {
            spdlog::warn("[TelemetryManager] Keeping {}: {} already holds a different identity",
                         from, to);
        }
        return;
    }
    if (!old_identity) {
        spdlog::warn("[TelemetryManager] Not moving unreadable device identity {}", from);
        return;
    }
    const auto bytes = helix::text_io::read_file(from);
    if (!bytes ||
        !helix::text_io::write_file_atomic(to, *bytes, helix::text_io::Durability::Fsync)) {
        spdlog::error("[TelemetryManager] Could not move device identity {} -> {}", from, to);
        return;
    }
    fs::remove(from, ec);
    spdlog::info("[TelemetryManager] Moved device identity {} -> {}", from, to);
}

void TelemetryManager::ensure_device_id() {
    std::lock_guard<std::mutex> lock(identity_mutex_);

    const std::string device_path = get_device_id_path();
    helix::telemetry::move_device_identity(
        config_dir_ + "/" + helix::telemetry::kDeviceIdentityFile, device_path);

    if (const auto identity = read_device_identity(device_path)) {
        device_uuid_ = identity->first;
        device_salt_ = identity->second;
        spdlog::debug("[TelemetryManager] Loaded device identity from {}", device_path);
        return;
    }
    if (std::error_code ec; fs::exists(device_path, ec)) {
        spdlog::warn("[TelemetryManager] Device file missing uuid/salt, regenerating");
    }

    device_uuid_ = generate_uuid_v4();
    device_salt_ = generate_uuid_v4(); // Salt is also a random UUID for simplicity

    spdlog::info("[TelemetryManager] Generated new device identity");

    json data;
    data["uuid"] = device_uuid_;
    data["salt"] = device_salt_;
    if (helix::text_io::write_file_atomic(device_path, helix::json_util::safe_dump(data, 2),
                                          helix::text_io::Durability::Fsync)) {
        spdlog::debug("[TelemetryManager] Saved device identity to {}", device_path);
    } else {
        spdlog::error("[TelemetryManager] Failed to write device identity to {}", device_path);
    }
}

// Persistence Paths

std::string TelemetryManager::get_queue_path() const {
    return config_dir_ + "/telemetry_queue.json";
}

std::string TelemetryManager::get_device_id_path() const {
    return identity_dir_ + "/" + helix::telemetry::kDeviceIdentityFile;
}

// Periodic Snapshot

void TelemetryManager::fire_periodic_snapshot() {
    if (shutting_down_.load() || !initialized_.load() || !enabled_.load())
        return;

    spdlog::info("[TelemetryManager] Firing periodic snapshot (seq={})", snapshot_seq_);

    record_panel_usage();
    record_connection_stability();
    record_screensaver_usage();
    record_async_lifetime_snapshot();
    flush_filament_ops();

    snapshot_seq_++;
    // Queue first: if power is lost before the accumulator is rewritten, the
    // stale accumulator carries this window's key and recovery skips it.
    save_queue();
    save_accumulator();
}

void TelemetryManager::start_snapshot_timer() {
    if (snapshot_timer_)
        return;

    spdlog::debug("[TelemetryManager] Starting snapshot timer (interval={}ms)",
                  kSnapshotIntervalMs);

    snapshot_timer_ = lv_timer_create(
        [](lv_timer_t* timer) {
            auto* self = static_cast<TelemetryManager*>(lv_timer_get_user_data(timer));
            if (self && !self->shutting_down_.load()) {
                self->fire_periodic_snapshot();
            }
        },
        kSnapshotIntervalMs, this);
}

void TelemetryManager::stop_snapshot_timer() {
    if (snapshot_timer_) {
        lv_timer_delete(snapshot_timer_);
        snapshot_timer_ = nullptr;
    }
}

void TelemetryManager::start_frame_perf_timer() {
    if (frame_perf_timer_)
        return;

    spdlog::debug("[TelemetryManager] Starting frame perf timer (interval={}ms)",
                  kFramePerfIntervalMs);

    frame_perf_timer_ = lv_timer_create(
        [](lv_timer_t* timer) {
            auto* self = static_cast<TelemetryManager*>(lv_timer_get_user_data(timer));
            if (self && !self->shutting_down_.load()) {
                self->record_performance_snapshot();
            }
        },
        kFramePerfIntervalMs, this);
}

void TelemetryManager::stop_frame_perf_timer() {
    if (frame_perf_timer_) {
        lv_timer_delete(frame_perf_timer_);
        frame_perf_timer_ = nullptr;
    }
}
