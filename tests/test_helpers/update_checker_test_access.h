// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "core/update_queue.h"
#include "helix_thread.h"
#include "system/update_checker.h"

#include <chrono>
#include <cstdint>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <utility>

// Test-only seam. UpdateChecker declares this class as a friend, so a test can
// put the singleton into the "an update is waiting" state without a manifest
// fetch. has_update_available() is `status_ == UpdateAvailable && cached_info_`,
// and both halves are private — every consumer of "is there an update" (the
// About row, the upgrade nudge, start_download) is unreachable in a test until
// they are seeded together.
//
// Kept out of the production header so no shipped code path can manufacture a
// fake release (the "no _for_testing methods in headers" lint, L065/L088).
class UpdateCheckerTestAccess {
  public:
    /// Seed a cached release and flip the status so has_update_available()
    /// answers true. The default URL is deliberately unroutable: most tests
    /// must never reach the download thread, and a bogus host makes it obvious
    /// if something does. Pass @p download_url only when the test genuinely
    /// wants the worker to run (the download-worker lifetime tests point it at
    /// a local socket that never answers). @p signed_release false seeds a
    /// release as the GitHub fallback finds it: no signature, no hash.
    static void seed_available_update(UpdateChecker& c, const std::string& version = "9.9.9",
                                      const std::string& download_url = "",
                                      bool signed_release = true) {
        std::lock_guard<std::mutex> lock(c.mutex_);
        UpdateChecker::ReleaseInfo info;
        info.version = version;
        info.tag_name = "v" + version;
        info.download_url =
            download_url.empty() ? "https://invalid.test/helixscreen-pi.zip" : download_url;
        info.download_bytes = 1024;
        // As a signed manifest delivers it: start_download() refuses anything else.
        if (signed_release) {
            info.sha256 = std::string(64, '0');
            info.signature_verified = true;
        }
        c.cached_info_ = std::move(info);
        c.status_ = UpdateChecker::Status::UpdateAvailable;
    }

    /// Forget the last check, so the next check_for_updates() on Stable or Beta goes out
    /// instead of returning the rate-limited answer.
    static void reset_rate_limit(UpdateChecker& c) {
        std::lock_guard<std::mutex> lock(c.mutex_);
        c.last_check_time_ = {};
    }

    /// What the channel sync asks instead of updates_externally_managed(); nullptr
    /// restores the real one.
    static void set_externally_managed_probe(UpdateChecker& c, bool (*probe)()) {
        c.externally_managed_ = probe;
    }

    /// Replace start_download() for auto_update_tick(); nullptr restores it.
    static void set_auto_install_hook(UpdateChecker& c, std::function<void()> hook) {
        c.auto_install_hook_ = std::move(hook);
        c.auto_install_attempted_version_.clear();
    }

    /// sync_moonraker_channel() against @p install_root: the test link has no
    /// resolvable install directory, so the public entry point always skips.
    static void sync_moonraker_channel_for(UpdateChecker& c, const std::string& install_root) {
        c.sync_moonraker_channel_for(install_root);
    }

    /// The version the channel sync takes this build to run as.
    static std::string running_version(const UpdateChecker& c) {
        return c.running_version_;
    }
    static void set_running_version(UpdateChecker& c, const std::string& version) {
        c.running_version_ = version;
    }

    /// Whether check_for_updates() refuses to start, as it does during shutdown. A
    /// channel sync that adopts a channel starts a re-check, which would otherwise
    /// reach the network.
    static bool checks_blocked(const UpdateChecker& c) {
        return c.shutting_down_.load();
    }
    static void set_checks_blocked(UpdateChecker& c, bool blocked) {
        c.shutting_down_ = blocked;
    }

    // ------------------------------------------------------------------
    // Post-install restart sequence
    //
    // The real terminal step is ::_exit(0), so the ordering it depends on --
    // the Complete/Restarting frames reaching the screen BEFORE the process
    // leaves -- cannot be observed without standing in for the exit. These
    // three seams do exactly that and nothing else; production never sets
    // the restart action, so the shipped path is unchanged.
    // ------------------------------------------------------------------

    /// Replace ::_exit(0) (and the fork+exec that precedes it on unsupervised
    /// installs) with @p action. Pass nullptr to restore the real behaviour.
    /// Set it before anything can reach the restart; it is not synchronised.
    static void set_restart_action(UpdateChecker& c, std::function<void()> action) {
        c.install_state_->restart_action = std::move(action);
    }

    /// Mark an install as running (or not) without running install.sh.
    static void set_installing(UpdateChecker& c, bool installing) {
        c.install_state_->installing.store(installing);
    }

    /// True while a recheck of a fresh self-restart sentinel is scheduled.
    static bool sentinel_cleanup_pending(const UpdateChecker& c) {
        return c.sentinel_cleanup_timer_ != nullptr;
    }

    /// Point install.sh's output at @p path instead of the system install log.
    static void set_install_log(UpdateChecker& c, const std::string& path) {
        c.install_log_override_ = path;
    }

    /// Shorten (or restore) how long do_install() waits for install.sh.
    static void set_install_timeout(UpdateChecker& c, std::chrono::milliseconds timeout) {
        c.install_timeout_ = timeout;
    }

    /// How often do_install() checks whether install.sh has exited.
    static void set_install_poll_interval(UpdateChecker& c, std::chrono::milliseconds interval) {
        c.install_poll_interval_ = interval;
    }

    /// Run the install step as the automatic scheduler would.
    static void do_install_automatic(UpdateChecker& c, const std::string& tarball_path) {
        UpdateChecker::do_install(&c, c.make_install_plan(), tarball_path,
                                  UpdateChecker::InstallOrigin::Automatic);
    }

    /// Answer machine_busy() without the main thread; nullptr restores it.
    static void set_machine_busy_hook(UpdateChecker& c, std::function<bool()> hook) {
        c.machine_busy_hook_ = std::move(hook);
    }

    /// The main-thread question machine_busy() asks; call on the test thread.
    static bool machine_busy_on_main() {
        return UpdateChecker::machine_busy_on_main();
    }

    /// Install into @p root instead of the running binary's install root.
    static void set_install_root(UpdateChecker& c, const std::string& root) {
        c.install_root_override_ = root;
    }

    /// Make do_install() return right after arming the guard, before the restart.
    static void set_stop_after_arm(UpdateChecker& c, bool stop) {
        c.stop_after_arm_for_test_ = stop;
    }

    /// Stand in for a download worker that is past its transfer and still busy
    /// in @p body, which receives the worker's state. The real worker reaches
    /// that state only after a download, which a test cannot park there.
    static void arm_tail_worker(
        UpdateChecker& c,
        std::function<void(const std::shared_ptr<UpdateChecker::DownloadWorker>&)> body) {
        // Assigning over a joinable thread terminates the process, so a
        // worker an earlier case left finished but unjoined is joined here.
        if (c.download_thread_.joinable()) {
            c.download_thread_.join();
        }
        c.download_worker_ = c.make_download_worker();
        c.download_thread_ =
            helix::make_thread([worker = c.download_worker_, body = std::move(body)]() {
                UpdateChecker::DownloadWorker::ActiveGuard guard{worker};
                body(worker);
            });
    }

    /// Queue a main-thread call the way do_install() does for that worker.
    static void queue_as_worker(const UpdateChecker::DownloadWorker& worker, const char* tag,
                                helix::ui::UpdateCallback fn) {
        UpdateChecker::queue_on_main(const_cast<UpdateChecker::DownloadWorker*>(&worker), tag,
                                     std::move(fn));
    }

    /// Run do_install() the way the download worker reaches it, on @p worker's state.
    static void do_install_as(UpdateChecker& c,
                              const std::shared_ptr<UpdateChecker::DownloadWorker>& worker,
                              const std::string& tarball_path) {
        UpdateChecker::do_install(&c, worker->plan, tarball_path,
                                  UpdateChecker::InstallOrigin::User, worker.get());
    }

    /// Take the cached release out of the checker, to put back with
    /// put_cached_release() when the case ends.
    static std::optional<UpdateChecker::ReleaseInfo> take_cached_release(UpdateChecker& c) {
        std::lock_guard<std::mutex> lock(c.mutex_);
        return std::exchange(c.cached_info_, std::nullopt);
    }

    static void put_cached_release(UpdateChecker& c,
                                   std::optional<UpdateChecker::ReleaseInfo> info) {
        std::lock_guard<std::mutex> lock(c.mutex_);
        c.cached_info_ = std::move(info);
    }

    /// The plan do_install() runs when it is asked for on the main thread.
    static UpdateChecker::InstallPlan plan_for_main_thread(UpdateChecker& c) {
        return c.make_install_plan();
    }

    /// Where the release-list GitHub fallbacks ask; empty restores GitHub's API.
    static void set_github_releases_url(UpdateChecker& c, const std::string& url) {
        c.github_releases_url_ = url;
    }

    /// The worker start_download() hands its thread, without starting one.
    static std::shared_ptr<UpdateChecker::DownloadWorker> make_download_worker(UpdateChecker& c) {
        return c.make_download_worker();
    }

    /// True while a download worker is told to stop.
    static bool cancelled(const UpdateChecker::DownloadWorker& worker) {
        return worker.cancelled.load();
    }

    /// True while an install holds the self-restart sentinel.
    static bool installing(const UpdateChecker& c) {
        return c.install_state_->installing.load();
    }

    /// The install suppression reason for the environment as it stands.
    static const char* install_suppression_reason() {
        return UpdateChecker::install_suppression_reason();
    }

    /// The state of the last download worker started, if one was.
    static std::shared_ptr<UpdateChecker::DownloadWorker> live_worker(const UpdateChecker& c) {
        return c.download_worker_;
    }

    /// Queue a status report the way the download worker does.
    static void report_as_worker(UpdateChecker& c, const UpdateChecker::DownloadWorker& worker,
                                 UpdateChecker::DownloadStatus status) {
        UpdateChecker::report_from_worker(&c, worker, status, 0, "");
    }

    /// Shrink the two "let the frame paint" holds so a test does not wait the
    /// production 2s + 1s.
    static void set_status_hold_ms(UpdateChecker& c, uint32_t complete_ms, uint32_t restart_ms) {
        c.complete_hold_ms_ = complete_ms;
        c.restart_hold_ms_ = restart_ms;
    }

    /// How long the worker waits for the main loop to run the queued restart
    /// before restarting itself. A test with no main loop sets it short.
    static void set_restart_marshal_timeout_ms(UpdateChecker& c, uint32_t ms) {
        c.restart_marshal_timeout_ms_ = ms;
    }

    /// perform_update_restart() is once-only (the worker's backstop races the
    /// marshalled main-thread call). Reset it so a second test can run the
    /// sequence again.
    static void reset_restart_state(UpdateChecker& c) {
        c.install_state_->restart_initiated.store(false);
    }

    /// Every install setting a case may change through the seams above, and the
    /// download state an install reports, as they stood when this was made, and
    /// put back when it ends. The checker is a process-wide singleton, so an
    /// install a case runs in its own process leaves the next case these.
    class ScopedInstallSettings {
      public:
        explicit ScopedInstallSettings(UpdateChecker& c)
            : c_(c), install_log_(c.install_log_override_), timeout_(c.install_timeout_),
              poll_interval_(c.install_poll_interval_), complete_hold_ms_(c.complete_hold_ms_),
              restart_hold_ms_(c.restart_hold_ms_),
              restart_marshal_timeout_ms_(c.restart_marshal_timeout_ms_),
              stop_after_arm_(c.stop_after_arm_for_test_), install_root_(c.install_root_override_),
              machine_busy_hook_(c.machine_busy_hook_),
              restart_action_(c.install_state_->restart_action),
              installing_(c.install_state_->installing.load()), status_(c.download_status_.load()),
              progress_(c.download_progress_.load()) {
            std::lock_guard<std::mutex> lock(c.mutex_);
            error_ = c.download_error_;
        }
        ~ScopedInstallSettings() {
            c_.install_log_override_ = install_log_;
            c_.install_timeout_ = timeout_;
            c_.install_poll_interval_ = poll_interval_;
            c_.complete_hold_ms_ = complete_hold_ms_;
            c_.restart_hold_ms_ = restart_hold_ms_;
            c_.restart_marshal_timeout_ms_ = restart_marshal_timeout_ms_;
            c_.stop_after_arm_for_test_ = stop_after_arm_;
            c_.install_root_override_ = install_root_;
            c_.machine_busy_hook_ = machine_busy_hook_;
            c_.install_state_->restart_action = restart_action_;
            c_.install_state_->installing.store(installing_);
            // Its subject writes are deferred: drained here, inside this case.
            c_.report_download_status(status_, progress_, "", error_);
            helix::ui::UpdateQueue::instance().drain_until_empty();
        }
        ScopedInstallSettings(const ScopedInstallSettings&) = delete;
        ScopedInstallSettings& operator=(const ScopedInstallSettings&) = delete;

      private:
        UpdateChecker& c_;
        std::string install_log_;
        std::chrono::milliseconds timeout_;
        std::chrono::milliseconds poll_interval_;
        uint32_t complete_hold_ms_;
        uint32_t restart_hold_ms_;
        uint32_t restart_marshal_timeout_ms_;
        bool stop_after_arm_;
        std::string install_root_;
        std::function<bool()> machine_busy_hook_;
        std::function<void()> restart_action_;
        bool installing_;
        UpdateChecker::DownloadStatus status_;
        int progress_;
        std::string error_;
    };

    /// Run the install step on @p tarball_path. Outside test mode this runs
    /// the tarball's install.sh against the host, so a caller sets
    /// RuntimeConfig::test_mode first.
    static void do_install(UpdateChecker& c, const std::string& tarball_path) {
        UpdateChecker::do_install(&c, c.make_install_plan(), tarball_path);
    }

    /// The download worker's question to the main thread before an automatic
    /// install runs install.sh.
    static bool machine_busy_from_worker(UpdateChecker& c) {
        return UpdateChecker::machine_busy(c.machine_busy_hook_);
    }

    /// What do_install() records once an automatic install has succeeded.
    static void remember_auto_installed(UpdateChecker& c, const std::string& version) {
        c.remember_auto_installed(version);
    }

    /// Forget a night the scheduler skipped and a version it already tried.
    static void reset_auto_schedule(UpdateChecker& c) {
        c.auto_skip_day_ = -1;
        c.auto_install_attempted_version_.clear();
    }

    /// Drive the worker-thread half of the post-install sequence directly.
    static void finish_install_and_restart(UpdateChecker& c, const std::string& install_root,
                                           const std::string& version) {
        UpdateChecker::finish_install_and_restart(&c, c.make_install_plan(version), install_root);
    }

    /// Land a check result the way the worker does; its subject writes are
    /// deferred, so drain the UpdateQueue before reading them.
    static void report_result(UpdateChecker& c, UpdateChecker::Status status,
                              std::optional<UpdateChecker::ReleaseInfo> info,
                              const std::string& error = "") {
        c.report_result(status, std::move(info), error);
    }

    /// The worker's mapping from a fetched release to the reported result.
    static void report_fetched_release(UpdateChecker& c, UpdateChecker::ReleaseInfo info,
                                       const std::string& current_version) {
        c.report_fetched_release(std::move(info), current_version);
    }
};
