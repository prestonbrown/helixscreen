// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "system/update_checker.h"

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
    /// a local socket that never answers).
    static void seed_available_update(UpdateChecker& c, const std::string& version = "9.9.9",
                                      const std::string& download_url = "") {
        std::lock_guard<std::mutex> lock(c.mutex_);
        UpdateChecker::ReleaseInfo info;
        info.version = version;
        info.tag_name = "v" + version;
        info.download_url =
            download_url.empty() ? "https://invalid.test/helixscreen-pi.zip" : download_url;
        info.download_bytes = 1024;
        c.cached_info_ = std::move(info);
        c.status_ = UpdateChecker::Status::UpdateAvailable;
    }

    /// The SHA-256 the seeded release's manifest vouches for.
    static void set_cached_sha256(UpdateChecker& c, const std::string& sha256) {
        std::lock_guard<std::mutex> lock(c.mutex_);
        if (c.cached_info_)
            c.cached_info_->sha256 = sha256;
    }

    /// Runs the download worker's body on this thread.
    static void run_download(UpdateChecker& c) {
        c.do_download(helix::ChildEnvironment::snapshot());
    }

    /// Undo seed_available_update(). The checker is a process singleton, so a
    /// seeded release outlives the test that made it unless this runs.
    static void clear(UpdateChecker& c) {
        c.clear_cache();
    }

    /// Forget the last check, so check_for_updates() is not rate-limited by an
    /// earlier test's check.
    static void reset_rate_limit(UpdateChecker& c) {
        std::lock_guard<std::mutex> lock(c.mutex_);
        c.last_check_time_ = {};
    }

    /// What the channel sync asks instead of updates_externally_managed(); nullptr
    /// restores the real one.
    static void set_externally_managed_probe(UpdateChecker& c, bool (*probe)()) {
        c.externally_managed_ = probe;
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
    // restart_action_, so the shipped path is unchanged.
    // ------------------------------------------------------------------

    /// Replace ::_exit(0) (and the fork+exec that precedes it on unsupervised
    /// installs) with @p action. Pass nullptr to restore the real behaviour.
    /// Set it before anything can reach the restart; it is not synchronised.
    static void set_restart_action(UpdateChecker& c, std::function<void()> action) {
        c.restart_action_ = std::move(action);
    }

    /// Mark an install as running (or not) without running install.sh.
    static void set_installing(UpdateChecker& c, bool installing) {
        c.installing_ = installing;
    }

    /// Point install.sh's output at @p path instead of the system install log.
    static void set_install_log(UpdateChecker& c, const std::string& path) {
        c.install_log_override_ = path;
    }

    /// Shorten (or restore) how long do_install() waits for install.sh.
    static void set_install_timeout(UpdateChecker& c, int seconds) {
        c.install_timeout_seconds_ = seconds;
    }

    /// A cancel left by an earlier case makes do_install() return before the installer.
    static void clear_download_cancelled(UpdateChecker& c) {
        c.download_cancelled_ = false;
    }

    /// Puts the download state every case may assume back to a fresh process's: Idle,
    /// no progress, no error, nothing cancelled, no restart under way. The singleton
    /// outlives each case, and a case that ends in Error (or cancels, or restarts)
    /// would otherwise hand that state to whatever runs next.
    static void reset_download_state(UpdateChecker& c) {
        {
            std::lock_guard<std::mutex> lock(c.mutex_);
            c.download_status_ = UpdateChecker::DownloadStatus::Idle;
            c.download_progress_ = 0;
            c.download_error_.clear();
        }
        c.download_cancelled_ = false;
        c.restart_initiated_.store(false);
        if (c.subjects_initialized_ && lv_is_initialized()) {
            lv_subject_set_int(&c.download_status_subject_, 0);
            lv_subject_set_int(&c.download_progress_subject_, 0);
            lv_subject_copy_string(&c.download_text_subject_, "");
        }
    }

    /// Shrink the two "let the frame paint" holds so a test does not wait the
    /// production 2s + 1s.
    static void set_status_hold_ms(UpdateChecker& c, uint32_t complete_ms, uint32_t restart_ms) {
        c.complete_hold_ms_ = complete_ms;
        c.restart_hold_ms_ = restart_ms;
    }

    /// perform_update_restart() is once-only (the worker's backstop races the
    /// marshalled main-thread call). Reset it so a second test can run the
    /// sequence again.
    static void reset_restart_state(UpdateChecker& c) {
        c.restart_initiated_.store(false);
    }

    /// Run the install step on @p tarball_path. Outside test mode this runs
    /// the tarball's install.sh against the host, so a caller sets
    /// RuntimeConfig::test_mode first. @p env stands for the environment the
    /// main thread snapshotted when the download started.
    static void
    do_install(UpdateChecker& c, const std::string& tarball_path,
               const helix::ChildEnvironment& env = helix::ChildEnvironment::snapshot()) {
        c.do_install(tarball_path, env);
    }

    /// Drive the worker-thread half of the post-install sequence directly.
    static void finish_install_and_restart(UpdateChecker& c, const std::string& install_root,
                                           const std::string& version, bool supervised = true) {
        c.finish_install_and_restart(install_root, version, supervised);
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
