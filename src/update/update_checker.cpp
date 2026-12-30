// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file update_checker.cpp
 * @brief Async update checker implementation
 *
 * SAFETY:
 * - A download started from the UI follows the user's confirmation; the
 *   Automatic updates scheduler (auto_update_tick()) starts its own when that
 *   setting is on
 * - Downloads are blocked while a print is in progress
 * - All errors are caught and logged, never thrown
 * - Network failures are gracefully handled
 * - Rate limited to avoid hammering GitHub API
 */

#include "system/update_checker.h"

#include "app_constants.h"
#include "app_globals.h"
#include "config.h"
#include "core/timer_guard.h"
#include "core/update_queue.h"
#include "env_knobs.h"
#include "firmware_update_check.h"
#include "helix_thread.h"
#include "helix_version.h"
#include "lvgl.h"
#include "notice.h"
#include "platform_info.h"
#include "platform_table.h"
#include "print_lifecycle_state.h"
#include "printer_network_state.h"
#include "printer_print_state.h"
#include "printer_state.h"
#include "spdlog/spdlog.h"
#include "system/config_trust.h"
#include "system/helix_paths.h"
#include "system/release_signature.h"
#include "system/telemetry_manager.h"
#include "system/update_rollback.h"
#include "system_settings_manager.h"
#include "update_checker_internal.h"
#include "version.h"

#include <chrono>
#include <cstdio>
#include <ctime>
#include <thread>

using namespace helix;
using namespace helix::update_checker_detail;

namespace {

/// Where the "Update Rolled Back" notice waits until it has been seen.
constexpr const char* kRollbackNoticeKey = "/update/rollback_notice";

/// How long the notice must be on screen before it is forgotten.
constexpr int kRollbackNoticeSeconds = 120;

} // namespace

const char* UpdateChecker::suppression_reason(bool disable_flag_truthy, bool externally_managed) {
    if (disable_flag_truthy) {
        return "firmware-managed (HELIX_DISABLE_AUTO_UPDATES is set)";
    }
    if (externally_managed) {
        return "firmware-managed (this platform's default; "
               "HELIX_DISABLE_AUTO_UPDATES=0 turns self-update back on)";
    }
    return "install tree not writable and root not obtainable";
}

const char* UpdateChecker::install_suppression_reason() {
    return suppression_reason(helix::env_flag("HELIX_DISABLE_AUTO_UPDATES"),
                              updates_externally_managed());
}

// Singleton Instance

UpdateChecker& UpdateChecker::instance() {
    static UpdateChecker instance;
    return instance;
}

UpdateChecker::~UpdateChecker() {
    // NOTE: Don't use spdlog here - during exit(), spdlog may already be destroyed
    // which causes a crash. Just silently clean up.

    // Signal cancellation to any running threads
    cancelled_ = true;
    if (download_worker_) {
        download_worker_->cancelled.store(true);
    }
    shutting_down_ = true;

    // Application shutdown calls stop_auto_check() explicitly, so this only
    // matters on a path that skips it. Silent (no spdlog) and self-guarding on
    // lv_is_initialized(), which is what makes it safe from a static's destructor.
    cancel_auto_check_timer();

    // MUST join threads if joinable, regardless of status.
    // A completed check still has a joinable thread.
    // Destroying a joinable std::thread without join() calls std::terminate()!
    if (worker_thread_.joinable()) {
        worker_thread_.join();
    }
    // Bounded, then detach — see reap_download_thread(). shutdown() normally
    // got here first; this only matters on a path that skipped it, where an
    // unconditional join would stall process exit for up to an hour.
    reap_download_thread(std::chrono::milliseconds(250));
}

// Lifecycle

void UpdateChecker::init() {
    if (initialized_) {
        return;
    }

    // Reset cancellation flags from any previous shutdown
    shutting_down_ = false;
    cancelled_ = false;

    init_subjects();

    // Snapshot the Config-derived settings while we are provably on the main
    // thread, so the debug bundle can report channel/manifest URL from its
    // worker thread even when no check has ever run.
    refresh_config_snapshot();

    // Clean up stale .old backup from a previous in-app update that may have
    // failed to remove it (e.g., NoNewPrivileges blocked sudo rm).
    cleanup_stale_old_install(app_get_writable_install_root());

    // Repair a stale/missing asset_name in release_info.json before anything can
    // ask Moonraker to update us. Self-healing is the point: an install with a
    // bad asset_name cannot receive the fix through the channel it breaks
    // (prestonbrown/helixscreen#993).
    repair_release_info(app_get_writable_install_root());

    spdlog::debug("[UpdateChecker] Initialized");
    initialized_ = true;
}

void UpdateChecker::shutdown() {
    if (!initialized_) {
        return;
    }

    spdlog::debug("[UpdateChecker] Shutting down");

    stop_auto_check();

    cancelled_ = true;
    if (download_worker_) {
        download_worker_->cancelled.store(true);
    }
    shutting_down_ = true;

    if (worker_thread_.joinable()) {
        spdlog::debug("[UpdateChecker] Joining worker thread");
        worker_thread_.join();
    }

    // Bounded, then detach: the worker may still be inside trusted_download(),
    // whose timeout is 3600 seconds, and a plain join would hold Quit/Restart
    // that long.
    if (download_thread_.joinable()) {
        spdlog::debug("[UpdateChecker] Reaping download thread");
        reap_download_thread(std::chrono::seconds(1));
    }

    // Clear callback to prevent stale references, and drop the diagnostics
    // snapshot — once the checker is down, a stale channel/URL would read as
    // live config in a debug bundle. init() takes a fresh one.
    {
        std::lock_guard<std::mutex> lock(mutex_);
        pending_callback_ = nullptr;
        config_snapshot_ = {};
        // The download state describes the run that just ended; the next init()
        // starts at Idle like the subjects it recreates.
        download_status_ = DownloadStatus::Idle;
        download_progress_ = 0;
        download_error_.clear();
    }

    // A sync waiting for a job to end must not start after shutdown.
    moonraker_sync_after_job_.reset();

    if (subjects_initialized_) {
        // Expire any worker-thread callback still queued on the UpdateQueue
        // before the subjects it writes are torn down (#1165, #1146).
        async_lifetime_.invalidate();

        subjects_.deinit_all();
        subjects_initialized_ = false;
    }

    initialized_ = false;
    spdlog::debug("[UpdateChecker] Shutdown complete");
}

// Subject Accessors

lv_subject_t* UpdateChecker::status_subject() {
    return &status_subject_;
}
lv_subject_t* UpdateChecker::version_text_subject() {
    return &version_text_subject_;
}

void UpdateChecker::render_version_text() {
    switch (shown_.status) {
    case Status::Checking:
        lv_subject_set_string(&version_text_subject_, lv_tr("Checking..."));
        return;
    case Status::UpdateAvailable:
        // A downgrade is not "available" in the usual sense: say what it
        // actually does, so the row does not read as a routine update when the
        // channel is behind this install.
        snprintf(version_text_buf_, sizeof(version_text_buf_),
                 shown_.is_downgrade ? lv_tr("Switch to v%s") : lv_tr("v%s available"),
                 shown_.version.c_str());
        break;
    case Status::UpToDate:
        lv_subject_set_string(&version_text_subject_, lv_tr("Up to date"));
        return;
    case Status::Error: {
        std::string reason;
        switch (shown_.refusal) {
        case helix::CheckRefusal::NoBuild:
            reason = no_build_message(shown_.version, this_board_display_name());
            break;
        case helix::CheckRefusal::Unverified:
            reason = unverified_release_message(shown_.version);
            break;
        case helix::CheckRefusal::None:
            reason = shown_.error;
            break;
        }
        snprintf(version_text_buf_, sizeof(version_text_buf_), lv_tr("Error: %s"), reason.c_str());
        break;
    }
    case Status::Idle:
        lv_subject_set_string(&version_text_subject_,
                              fmt::format(lv_tr("Version {}"), HELIX_VERSION).c_str());
        return;
    }
    lv_subject_set_string(&version_text_subject_, version_text_buf_);
}

void UpdateChecker::on_language_changed() {
    if (subjects_initialized_) {
        render_version_text();
    }
}
lv_subject_t* UpdateChecker::new_version_subject() {
    return &new_version_subject_;
}
lv_subject_t* UpdateChecker::download_status_subject() {
    return &download_status_subject_;
}
lv_subject_t* UpdateChecker::download_progress_subject() {
    return &download_progress_subject_;
}
lv_subject_t* UpdateChecker::download_text_subject() {
    return &download_text_subject_;
}
lv_subject_t* UpdateChecker::release_notes_subject() {
    return &release_notes_subject_;
}
lv_subject_t* UpdateChecker::changelog_visible_subject() {
    return &changelog_visible_subject_;
}

// Download Getters

bool UpdateChecker::download_in_flight() const {
    return download_worker_ && download_worker_->active.load();
}

UpdateChecker::DownloadStatus UpdateChecker::get_download_status() const {
    return download_status_.load();
}

int UpdateChecker::get_download_progress() const {
    return download_progress_.load();
}

std::string UpdateChecker::get_download_error() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return download_error_;
}

// Public API

namespace {

// settings.json is web-writable, so the updater URLs it lists are ignored in
// favour of the root-owned state file; say so once per process for installs
// that still carry the keys.
void warn_legacy_update_url_keys(Config* config) {
    static bool warned = false;
    if (warned || config == nullptr) {
        return;
    }
    if (config->exists("/update/dev_url") || config->exists("/update/r2_url")) {
        warned = true;
        spdlog::warn("[UpdateChecker] ignoring /update/dev_url and /update/r2_url in settings.json"
                     " - set r2_url/dev_url in {} instead (owned by root, mode 0644)",
                     app_constants::update::state_dir() + "/update_urls.json");
    }
}

} // namespace

void UpdateChecker::check_for_updates(Callback callback) {
    if (shutting_down_) {
        spdlog::debug("[UpdateChecker] Ignoring check_for_updates during shutdown");
        return;
    }

    // Firmware-managed devices own updates externally, so looking is pointless
    // there. Everything else checks, INCLUDING a tree we cannot write: the check
    // is a manifest fetch and touches no files, and reporting the available
    // version is what lets a user on a non-updatable install know to re-run the
    // installer. start_download() is where applying is refused.
    if (update_checks_suppressed()) {
        spdlog::info("[UpdateChecker] Check skipped: updates are firmware-managed");
        return;
    }

    // Hold the mutex while reading and changing the check state. It is
    // released around the join below, because the worker thread's
    // report_result() takes the same mutex.
    std::unique_lock<std::mutex> lock(mutex_);

    if (status_ == Status::Checking) {
        spdlog::debug("[UpdateChecker] Check already in progress, ignoring");
        return;
    }

    // Rate limiting: return cached result if checked recently.
    // Skipped for dev channel (local server) — no risk of hammering remote APIs.
    auto now = std::chrono::steady_clock::now();
    auto time_since_last = now - last_check_time_;
    bool dev_channel = (get_channel() == UpdateChannel::Dev);

    if (!dev_channel && last_check_time_.time_since_epoch().count() > 0 &&
        time_since_last < kMinCheckInterval) {
        auto minutes_remaining =
            std::chrono::duration_cast<std::chrono::minutes>(kMinCheckInterval - time_since_last)
                .count();
        spdlog::debug("[UpdateChecker] Rate limited, {} minutes until next check allowed",
                      minutes_remaining);

        if (callback) {
            auto cached = cached_info_;
            auto status = status_.load();
            // Release lock before dispatching (callback may call back into UpdateChecker)
            lock.unlock();
            helix::ui::queue_update("UpdateChecker::check_for_updates",
                                    [callback, status, cached]() { callback(status, cached); });
        }
        return;
    }

    spdlog::debug("[UpdateChecker] Starting update check");

    // CRITICAL: Join any previous thread before starting new one.
    // If a previous check completed naturally, the thread is still joinable
    // even though status is not Checking. Assigning to a joinable std::thread
    // causes std::terminate()!
    //
    // We must release the lock before joining to prevent deadlock - the worker
    // thread's report_result() also acquires this mutex.
    lock.unlock();
    if (worker_thread_.joinable()) {
        spdlog::debug("[UpdateChecker] Joining previous worker thread");
        worker_thread_.join();
    }
    lock.lock();

    // Re-check state after reacquiring lock (another thread may have started)
    if (status_ == Status::Checking || shutting_down_) {
        spdlog::debug("[UpdateChecker] State changed while joining, aborting");
        return;
    }

    pending_callback_ = callback;
    error_message_.clear();
    status_ = Status::Checking;
    cancelled_ = false;

    // Cache channel config on main thread (Config is NOT thread-safe)
    cached_channel_ = get_channel();
    auto* config = Config::get_instance();
    warn_legacy_update_url_keys(config);
    const auto update_urls = helix::config_trust::read_update_urls();
    cached_dev_url_ = update_urls.dev_url;
    // Keys named in update_urls.json replace every compiled-in key on every channel; naming
    // only one of the two leaves the other empty, so nothing verifies.
    if (update_urls.release_pubkey.empty() && update_urls.release_pq_pubkeys.empty()) {
        const auto& trusted = helix::release_signature::kTrustedKeys;
        cached_release_pubkey_ = std::string(trusted.release);
        cached_dev_pubkey_ = std::string(trusted.dev);
        cached_release_pq_pubkeys_ = std::string(trusted.release_pq);
        cached_dev_pq_pubkeys_ = std::string(trusted.dev_pq);
    } else {
        cached_release_pubkey_ = update_urls.release_pubkey;
        cached_release_pq_pubkeys_ = update_urls.release_pq_pubkeys;
        cached_dev_pubkey_.clear();
        cached_dev_pq_pubkeys_.clear();
        spdlog::warn("[UpdateChecker] release manifests are checked against the keys in "
                     "update_urls.json, not the release keys");
    }
    cached_r2_base_url_ = effective_r2_base_url();

    spdlog::debug("[UpdateChecker] check_for_updates: channel={} dev_url='{}' r2_base_url='{}'",
                  channel_name(cached_channel_),
                  cached_dev_url_.empty() ? "(none)" : cached_dev_url_, cached_r2_base_url_);

    // Update subjects on LVGL thread (check_for_updates is public, could be called from any thread)
    if (subjects_initialized_) {
        async_lifetime_.defer("UpdateChecker::check_for_updates", [this]() {
            lv_subject_set_int(&status_subject_, static_cast<int>(Status::Checking));
            shown_.status = Status::Checking;
            render_version_text();
        });
    }

    // Spawn worker thread. Wrap — pthread_create EAGAIN under thread
    // exhaustion throws std::system_error; would abort via std::terminate
    // if this is invoked from an event-cb frame ([L083]).
    try {
        worker_thread_ = helix::make_thread(&UpdateChecker::do_check, this);
    } catch (const std::system_error& e) {
        spdlog::error("[UpdateChecker] Failed to spawn check thread: {}", e.what());
        // Roll back state we set above so the next check_for_updates() call
        // can run, and notify the caller's callback with an Error result so
        // it doesn't hang waiting for a do_check() that never started.
        Callback cb_to_fire = std::move(pending_callback_);
        pending_callback_ = nullptr;
        status_ = Status::Error;
        error_message_ = "system busy";
        if (subjects_initialized_) {
            async_lifetime_.defer("UpdateChecker::check_for_updates_spawn_failed", [this]() {
                lv_subject_set_int(&status_subject_, static_cast<int>(Status::Error));
            });
        }
        if (cb_to_fire) {
            helix::ui::queue_update("UpdateChecker::check_for_updates",
                                    [cb_to_fire]() { cb_to_fire(Status::Error, std::nullopt); });
        }
    }
}

UpdateChecker::Status UpdateChecker::get_status() const {
    return status_.load();
}

std::optional<UpdateChecker::ReleaseInfo> UpdateChecker::get_cached_update() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return cached_info_;
}

bool UpdateChecker::has_update_available() const {
    return status_ == Status::UpdateAvailable && get_cached_update().has_value();
}

std::string UpdateChecker::get_error_message() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return error_message_;
}

void UpdateChecker::clear_cache() {
    std::lock_guard<std::mutex> lock(mutex_);
    cached_info_.reset();
    error_message_.clear();
    status_ = Status::Idle;
    spdlog::debug("[UpdateChecker] Cache cleared");
}

void UpdateChecker::on_channel_changed() {
    recheck_for_channel();
    sync_moonraker_channel();
}

void UpdateChecker::sync_moonraker_channel_for(const std::string& install_root) {
    sync_moonraker_channel_with(get_moonraker_api(), install_root);
}

void UpdateChecker::recheck_for_channel() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        cached_info_.reset();
        error_message_.clear();
        status_ = Status::Idle;
        // Clearing the rate-limit clock is what makes the check below actually
        // go out. "Checked recently" only implies "the answer is still valid"
        // while the question is unchanged, and the channel IS the question.
        last_check_time_ = {};
    }

    // Off-thread readers (the debug bundle's update section) cannot consult
    // Config themselves; re-snapshot before the worker starts.
    refresh_config_snapshot();

    spdlog::info("[UpdateChecker] Update channel changed, re-checking");
    check_for_updates();
}

UpdateChecker::UpdateChannel UpdateChecker::effective_channel(int stored) {
    switch (stored) {
    case 1:
        return UpdateChannel::Beta;
    case 2:
        return UpdateChannel::Dev;
    default:
        return UpdateChannel::Stable;
    }
}

UpdateChecker::UpdateChannel UpdateChecker::get_channel() const {
    if (!helix::platform_update_channels_supported()) {
        return UpdateChannel::Stable;
    }
    auto* config = Config::get_instance();
    return effective_channel(config->get<int>("/update/channel", 0));
}

const char* UpdateChecker::channel_name(UpdateChannel channel) {
    switch (channel) {
    case UpdateChannel::Beta:
        return "beta";
    case UpdateChannel::Dev:
        return "dev";
    case UpdateChannel::Stable:
        break;
    }
    return "stable";
}

void UpdateChecker::refresh_config_snapshot() {
    // Read Config on the caller's (main) thread, then publish under mutex_.
    ConfigSnapshot snap;
    snap.channel = channel_name(get_channel());
    snap.r2_base_url = effective_r2_base_url();

    std::lock_guard<std::mutex> lock(mutex_);
    config_snapshot_ = std::move(snap);
}

UpdateChecker::ConfigSnapshot UpdateChecker::config_snapshot() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return config_snapshot_;
}

std::string UpdateChecker::effective_r2_base_url() {
    // Root-owned authority (state_dir/update_urls.json), never settings.json:
    // the updater downloads a payload and runs its install.sh from wherever
    // this points, and settings.json sits where the web UI can write it.
    std::string url = helix::config_trust::read_update_urls().r2_url;
    if (url.empty()) {
        url = kDefaultR2BaseUrl;
    }
    // Normalize: strip trailing slashes so callers can join with "/<path>".
    while (url.size() > 1 && url.back() == '/') {
        url.pop_back();
    }
    return url;
}

// Dismissed Version

bool UpdateChecker::is_version_dismissed(const std::string& version) const {
    auto* config = Config::get_instance();

    auto dismissed_str = config->get<std::string>("/update/dismissed_version", "");
    if (dismissed_str.empty()) {
        return false;
    }

    auto dismissed = helix::version::parse_version(dismissed_str);
    auto check = helix::version::parse_version(version);

    if (!dismissed || !check) {
        return false;
    }

    // Dismissed if the version is <= the dismissed version
    // (i.e., only a NEWER version than what was dismissed should trigger notification)
    return *check <= *dismissed;
}

void UpdateChecker::dismiss_current_version() {
    std::string version;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (cached_info_) {
            version = cached_info_->version;
        }
    }

    if (version.empty()) {
        spdlog::warn("[UpdateChecker] dismiss_current_version called without cached update");
        return;
    }

    auto* config = Config::get_instance();

    config->set<std::string>("/update/dismissed_version", version);
    config->save();
    spdlog::info("[UpdateChecker] Dismissed version: {}", version);

    // Add history-only notification so user can find the update later
    std::string msg = fmt::format(lv_tr("v{} is available. Tap to update."), version);
    publish_history_entry(NoticeSeverity::INFO, lv_tr("Update Available"), msg,
                          "show_update_modal");
}

void UpdateChecker::report_rollback(const helix::update::RollbackResult& result) {
    spdlog::warn("[UpdateChecker] v{} did not start properly ({}); v{} was restored",
                 result.to_version, result.reason, result.from_version);

    auto* config = Config::get_instance();
    config->set<std::string>("/update/dismissed_version", result.to_version);
    config->save();

    TelemetryManager::UpdateFailureDetail detail;
    detail.install_detail = result.reason;
    TelemetryManager::instance().record_update_failure(
        "rollback", result.to_version, helix::platform::current_key(), -1, -1, -1, detail);

    config->set<std::string>(kRollbackNoticeKey, helix::update::format_rollback_notice(result));
    config->save();
}

void UpdateChecker::show_pending_rollback_notice() {
    auto* config = Config::get_instance();
    const auto notice =
        helix::update::parse_rollback_notice(config->get<std::string>(kRollbackNoticeKey, ""));
    if (!notice) {
        return;
    }
    const std::string msg = fmt::format(lv_tr("v{} did not start properly, so v{} was put back."),
                                        notice->to_version, notice->from_version);
    publish_notification(NoticeSeverity::WARNING, msg, lv_tr("Update Rolled Back"));

    // TIMER_DTOR_OK: one-shot, no owner, captures nothing; freed with LVGL
    lv_timer_t* timer = lv_timer_create(
        [](lv_timer_t*) {
            auto* cfg = Config::get_instance();
            cfg->set<std::string>(kRollbackNoticeKey, "");
            cfg->save();
        },
        static_cast<uint32_t>(kRollbackNoticeSeconds) * 1000U, nullptr);
    lv_timer_set_repeat_count(timer, 1);
}

// Auto-Check Timer

namespace {
constexpr uint32_t kAutoInstallTickMs = 5u * 60u * 1000u;
}

void UpdateChecker::start_auto_check() {
    // Firmware-managed devices own updates externally — nothing to schedule. A
    // non-writable install tree still auto-checks: the notification tells the user
    // a newer version exists, which on that layout is the only prompt they will
    // ever get to go re-run the installer.
    if (update_checks_suppressed()) {
        spdlog::info("[UpdateChecker] Auto-check disabled: updates are firmware-managed");
        return;
    }

    if (auto_check_timer_) {
        spdlog::debug("[UpdateChecker] Auto-check timer already running");
        return;
    }

    // A machine that can check but cannot install. Report it: in aggregate it shows as a cohort of
    // installs that never once fetched a manifest. Emitted here rather than from init()
    // (src/application/application_startup.cpp#init_process_services), because
    // TelemetryManager::init() runs after UpdateChecker::init(), and after the
    // auto_check_timer_ guard so a Moonraker reconnect does not re-send it.
    // Firmware-managed installs returned above and are not reported: that is a
    // deliberate configuration, not a fault.
    //
    // The context is a SHAPE, not a path. install_root embeds a username and
    // record_error()'s contract is pre-defined strings only; which of the two
    // writability terms was missing is the whole diagnostic value anyway.
    if (update_install_suppressed()) {
        const std::string root = app_get_install_root();
        const std::string parent = root.empty() ? std::string() : helix::paths::dirname(root);
        TelemetryManager::instance().record_error(
            "updates", "install_suppressed",
            fmt::format("parent_writable={},root_writable={},escalate={}",
                        !parent.empty() && helix::paths::probe_writable(parent) ? 1 : 0,
                        !root.empty() && helix::paths::probe_writable(root) ? 1 : 0,
                        root_escalation_available() ? 1 : 0));
        spdlog::warn("[UpdateChecker] Install is not self-updatable ({}); checking anyway so the "
                     "user can be told to re-run the installer",
                     install_suppression_reason());
    }

    spdlog::debug("[UpdateChecker] Starting auto-check (15s initial delay, 24h periodic)");

    // 15s before the first check; the callback then makes it repeat every 24h.
    auto_check_timer_ = lv_timer_create(
        [](lv_timer_t* timer) {
            auto* self = static_cast<UpdateChecker*>(lv_timer_get_user_data(timer));
            if (self->shutting_down_.load())
                return;

            spdlog::debug("[UpdateChecker] Auto-check: performing initial check");
            // Printer firmware checks share this cadence rather than a timer of their own.
            helix::fwupdate::on_update_check_tick();

            self->check_for_updates([self](Status status, std::optional<ReleaseInfo> info) {
                if (status != Status::UpdateAvailable || !info) {
                    return;
                }

                // Never raise a downgrade unprompted. It is only actionable
                // because the user chose this channel; interrupting them with
                // "go back to an older build" is noise at best, and a transient
                // bad manifest would push it to the whole fleet at once.
                if (info->is_downgrade) {
                    spdlog::info("[UpdateChecker] Auto-check: {} is a downgrade, not notifying",
                                 info->version);
                    return;
                }

                if (SystemSettingsManager::instance().get_auto_update_mode() ==
                    static_cast<int>(helix::update::AutoUpdateMode::Off)) {
                    spdlog::info("[UpdateChecker] Auto-check: automatic updates are off, not "
                                 "notifying about {}",
                                 info->version);
                    return;
                }

                if (self->is_version_dismissed(info->version)) {
                    spdlog::info("[UpdateChecker] Auto-check: version {} is dismissed",
                                 info->version);
                    return;
                }

                // Skip while a job owns the machine, Preparing included.
                const auto lifecycle = get_printer_state().print_state().get_print_lifecycle();
                if (job_holds_machine(lifecycle)) {
                    spdlog::info("[UpdateChecker] Auto-check: skipping notification during print");
                    return;
                }

                // Guard against shutdown race (callback queued before shutdown)
                if (self->shutting_down_.load()) {
                    return;
                }

                if (self->subjects_initialized_) {
                    lv_subject_set_string(&self->release_notes_subject_,
                                          info->release_notes.c_str());
                    lv_subject_set_int(&self->changelog_visible_subject_, 0);
                }

                helix::publish_ui_request({helix::UiRequestKind::ShowUpdateNotification});
            });

            lv_timer_set_period(timer, 24u * 60u * 60u * 1000u);
            lv_timer_reset(timer);
        },
        15000, this);

    lv_timer_set_repeat_count(auto_check_timer_, -1); // infinite repeats

    // The overnight installer looks every few minutes so a window that opens while
    // someone is at the screen still installs once they leave. An install that
    // cannot update itself has nothing to schedule.
    if (update_install_suppressed()) {
        return;
    }
    auto_install_timer_ = lv_timer_create(
        [](lv_timer_t* timer) {
            auto* self = static_cast<UpdateChecker*>(lv_timer_get_user_data(timer));
            if (self->shutting_down_.load())
                return;
            self->auto_update_tick(auto_update_now_from_system());
        },
        kAutoInstallTickMs, this);
    lv_timer_set_repeat_count(auto_install_timer_, -1);
}

void UpdateChecker::cancel_auto_check_timer() {
    // Neuter rather than delete: the timer's own callback runs inside
    // lv_timer_handler, where deleting a timer can corrupt the list (#750, #751).
    // lv_timer_cancel_safe() also no-ops once LVGL is gone, which is what makes
    // this callable from the destructor.
    if (auto_check_timer_ && lv_is_initialized()) {
        helix::ui::lv_timer_cancel_safe(auto_check_timer_);
    }
    auto_check_timer_ = nullptr;
    if (auto_install_timer_ && lv_is_initialized()) {
        helix::ui::lv_timer_cancel_safe(auto_install_timer_);
    }
    auto_install_timer_ = nullptr;
    cancel_sentinel_cleanup_timer();
}

void UpdateChecker::cancel_sentinel_cleanup_timer() {
    if (sentinel_cleanup_timer_ && lv_is_initialized()) {
        helix::ui::lv_timer_cancel_safe(sentinel_cleanup_timer_);
    }
    sentinel_cleanup_timer_ = nullptr;
}

UpdateChecker::AutoUpdateNow UpdateChecker::auto_update_now_from_system() {
    AutoUpdateNow now;
    const std::time_t t = std::time(nullptr);
    std::tm local{};
    if (localtime_r(&t, &local) != nullptr) {
        now.local_minute_of_day = local.tm_hour * 60 + local.tm_min;
        now.local_day = (local.tm_year + 1900) * 1000 + local.tm_yday;
    }
    now.seconds_since_touch =
        lv_is_initialized() ? static_cast<int64_t>(lv_display_get_inactive_time(nullptr) / 1000)
                            : 0;
    return now;
}

helix::update::AutoUpdateDecision UpdateChecker::auto_update_tick(const AutoUpdateNow& now) {
    using helix::update::AutoUpdateDecision;
    helix::update::AutoUpdateInputs in;
    in.mode = helix::update::effective_auto_update_mode(
        SystemSettingsManager::instance().get_auto_update_mode(),
        helix::update::auto_rollback_supported());
    in.local_minute_of_day = now.local_minute_of_day;
    in.seconds_since_touch = now.seconds_since_touch;
    auto& print_state = get_printer_state().print_state();
    in.lifecycle = print_state.get_print_lifecycle();
    in.plr_pending = print_state.is_plr_snapshot_valid();
    in.klippy_ready =
        lv_subject_get_int(get_printer_state().network_state().get_klippy_state_subject()) ==
        static_cast<int>(KlippyState::READY);

    std::string version;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (status_ == Status::UpdateAvailable && cached_info_ && !cached_info_->is_downgrade &&
            helix::release_is_verified(*cached_info_)) {
            version = cached_info_->version;
        }
    }
    const bool installed_before_restart =
        !version.empty() &&
        Config::get_instance()->get<std::string>(kAutoInstalledVersionKey, "") == version;
    if (installed_before_restart) {
        spdlog::debug("[UpdateChecker] Auto-update: v{} was already installed and the running "
                      "build still differs from it; not installing it again",
                      version);
    }
    // A version still on trial under the launcher's rollback guard settles first.
    in.update_available = !version.empty() && !is_version_dismissed(version) &&
                          version != auto_install_attempted_version_ && !installed_before_restart &&
                          !download_in_flight() && !helix::update::rollback_guard_armed();

    if (now.local_day == auto_skip_day_) {
        return AutoUpdateDecision::Wait;
    }
    const AutoUpdateDecision decision = helix::update::decide_auto_update(in);
    if (decision == AutoUpdateDecision::RetryTomorrow) {
        auto_skip_day_ = now.local_day;
        spdlog::info("[UpdateChecker] Auto-update: v{} waits for tomorrow night (print or "
                     "power-loss resume pending)",
                     version);
    } else if (decision == AutoUpdateDecision::InstallNow) {
        spdlog::info("[UpdateChecker] Auto-update: installing v{} overnight", version);
        auto_install_attempted_version_ = version;
        if (auto_install_hook_) {
            auto_install_hook_();
        } else {
            start_download(InstallOrigin::Automatic);
        }
    }
    return decision;
}

void UpdateChecker::stop_auto_check() {
    if (auto_check_timer_) {
        cancel_auto_check_timer();
        spdlog::debug("[UpdateChecker] Auto-check timer stopped");
    }
}

void UpdateChecker::report_result(Status status, std::optional<ReleaseInfo> info,
                                  const std::string& error) {
    if (cancelled_ || shutting_down_) {
        spdlog::debug("[UpdateChecker] Skipping result report (cancelled/shutting down)");
        return;
    }

    Callback callback;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        status_ = status;
        error_message_ = error;

        if (status == Status::UpdateAvailable && info) {
            cached_info_ = info;
        } else if (status == Status::UpToDate) {
            cached_info_.reset();
        }
        // On Error, keep previous cached_info_ in case it was valid

        callback = pending_callback_;
    }

    spdlog::debug("[UpdateChecker] Dispatching to LVGL thread");
    async_lifetime_.defer("UpdateChecker::do_check_complete", [this, callback, status, info,
                                                               error]() {
        spdlog::debug("[UpdateChecker] Executing on LVGL thread");

        if (subjects_initialized_) {
            lv_subject_set_int(&status_subject_, static_cast<int>(status));

            if (status == Status::UpdateAvailable && info) {
                shown_ = {status, info->version, info->is_downgrade, ""};
                render_version_text();
                lv_subject_set_string(&new_version_subject_, info->version.c_str());
            } else if (status == Status::UpToDate) {
                shown_ = {status, "", false, ""};
                render_version_text();
                lv_subject_set_string(&new_version_subject_, "");
            } else if (status == Status::Error) {
                // An Error carrying a release means the release is the problem: the
                // check refused it.
                const auto refusal = info ? check_refusal(*info, this_build_release_asset_keys())
                                          : CheckRefusal::None;
                const bool refused = refusal != CheckRefusal::None;
                shown_ = {status, refused ? info->version : "", false, refused ? "" : error,
                          refusal};
                render_version_text();
                lv_subject_set_string(&new_version_subject_, "");
            }
        }

        if (callback) {
            callback(status, info);
        }
    });
}
