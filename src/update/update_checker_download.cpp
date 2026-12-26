// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "app_globals.h"
#include "core/update_queue.h"
#include "helix_thread.h"
#include "lvgl.h"
#include "platform_build.h"
#include "platform_table.h"
#include "print_lifecycle_state.h"
#include "printer_print_state.h"
#include "printer_state.h"
#include "runtime_config.h"
#include "spdlog/spdlog.h"
#include "system/child_process.h"
#include "system/helix_paths.h"
#include "system/sha256_util.h"
#include "system/telemetry_manager.h"
#include "system/tls_trust.h"
#include "system/update_checker.h"
#include "system_power.h"
#include "update_checker_internal.h"

#include <cctype>
#include <chrono>
#include <cstdio>
#include <memory>
#include <thread>
#include <unistd.h>

using namespace helix;
using namespace helix::update_checker_detail;

// Safety floor: even if the remote claims a tiny size, never accept a
// candidate dir below this. Small enough to allow CI fixtures to pass while
// large enough that a near-full embedded device doesn't slip through.
static constexpr uint64_t kDownloadSpaceFloorBytes = 50ULL * 1024 * 1024;

// What install.sh's extract_release asks of the staging directory's
// filesystem with the archive already on disk: this many times the archive,
// plus a margin (scripts/lib/installer/release.sh). The staging
// directory sits beside the download, so both land on one filesystem.
constexpr uint64_t kInstallerExtractFactor = 2;
constexpr uint64_t kInstallerExtractMarginBytes = 20ULL * 1024 * 1024;
// Room on top of that for the installer's whole-megabyte arithmetic, which
// rounds the archive up and the free space down, and for the install.sh it
// extracts beside the archive before its own check.
constexpr uint64_t kInstallerSlackBytes = 8ULL * 1024 * 1024;
// The largest archive a current release ships (x86, 105 MB in 1.2.0-alpha.12), rounded
// up: what an unknown remote size is taken to be. Bump when archives grow.
constexpr uint64_t kLargestReleaseArchiveBytes = 110ULL * 1024 * 1024;
// Used when the caller doesn't know the remote size (a manifest asset that
// lists neither size nor zip_size): the rule below for that largest archive.
static constexpr uint64_t kDownloadSpaceDefaultBytes =
    kLargestReleaseArchiveBytes * (1 + kInstallerExtractFactor) + kInstallerExtractMarginBytes;

// The filename used to stage the downloaded archive, in whichever directory
// get_download_path() picks. The name matches whatever format the release URL
// points at: zips keep a .zip extension so downstream
// extract_installer_from_tarball() can dispatch on the path. get_download_path()
// always returns the tar.gz name; do_download() rewrites the path when the URL
// is a .zip (see below).
// Dot-prefixed so the whole derived family (the .zip twin, the .download
// partial, the .validate and .installer scratch dirs) lands hidden wherever the
// free-space search puts it. On boards whose gcodes root IS the data partition
// (the AD5M symlinks /data whole into it) a plainly named archive shows up in
// the user's print-file picker for the whole update.
static const char* const kDownloadFilename = ".helixscreen-update.tar.gz";
static const char* const kDownloadFilenameZip = ".helixscreen-update.zip";

uint64_t UpdateChecker::required_download_space_bytes(uint64_t download_bytes) {
    if (download_bytes == 0) {
        return kDownloadSpaceDefaultBytes + kInstallerSlackBytes;
    }
    // The archive, then what the installer needs beside it to extract. Asking
    // for less passes the download and fails the install afterwards.
    const uint64_t need = download_bytes * (1 + kInstallerExtractFactor) +
                          kInstallerExtractMarginBytes + kInstallerSlackBytes;
    return need < kDownloadSpaceFloorBytes ? kDownloadSpaceFloorBytes : need;
}

std::string UpdateChecker::telemetry_release_host(const std::string& host) {
    static constexpr const char* kReleaseHosts[] = {
        "releases.helixscreen.org",
        "dl.helixscreen.org",
        "helixscreen.org",
        "github.com",
        "api.github.com",
        "codeload.github.com",
        "objects.githubusercontent.com",
        "release-assets.githubusercontent.com",
        "raw.githubusercontent.com",
    };
    if (host.empty())
        return host;
    std::string lower = host;
    for (auto& c : lower)
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    for (const char* known : kReleaseHosts)
        if (lower == known)
            return lower;
    return "other";
}

std::string UpdateChecker::download_filename_for_url(const std::string& url) {
    return path_is_zip(url) ? kDownloadFilenameZip : kDownloadFilename;
}

std::vector<std::string> UpdateChecker::download_dir_candidates(const ChildEnvironment& env) {
    std::vector<std::string> candidates;

    // Install root partition: on most embedded devices it sits on the largest
    // dedicated user partition, e.g. CC1 /user-resource (~6 GB), Snapmaker U1
    // /userdata, K1 /usr/data, K2 /mnt/UDISK. The standard temp/data
    // fallbacks below routinely miss this because they assume FHS layout.
    // We add both the install dir and its parent: both yield the same
    // f_bavail (same filesystem), but the parent helps when an installer
    // tightens permissions on the install dir itself.
    const std::string install_root = app_get_writable_install_root();
    if (!install_root.empty()) {
        candidates.emplace_back(install_root);
        const auto last_slash = install_root.find_last_of('/');
        if (last_slash != std::string::npos && last_slash > 0) {
            candidates.emplace_back(install_root.substr(0, last_slash));
        }
    }

    // Environment variables next
    for (const char* env_name : {"TMPDIR", "TMP", "TEMP"}) {
        const char* val = env.get(env_name);
        if (val != nullptr && val[0] != '\0') {
            candidates.emplace_back(val);
        }
    }

    const char* home = env.get("HOME");
    if (home != nullptr && home[0] != '\0') {
        candidates.emplace_back(home);
    }

    candidates.emplace_back("/tmp");
    candidates.emplace_back("/var/tmp");
    candidates.emplace_back("/mnt/tmp");

    // Persistent storage (embedded devices often have more room here)
    candidates.emplace_back("/data");
    candidates.emplace_back("/mnt/data");
    candidates.emplace_back("/usr/data");

    // Home variants (embedded devices with root user)
    candidates.emplace_back("/root");
    candidates.emplace_back("/home/root");
    return candidates;
}

std::string UpdateChecker::get_download_path(const ChildEnvironment& env, DownloadPathDiag* diag,
                                             uint64_t threshold_bytes) {
    if (threshold_bytes == 0) {
        threshold_bytes = kDownloadSpaceDefaultBytes;
    } else if (threshold_bytes < kDownloadSpaceFloorBytes) {
        threshold_bytes = kDownloadSpaceFloorBytes;
    }
    // Candidate directories, checked exhaustively — we pick the one with
    // the MOST free space so we don't fill up a tiny tmpfs or crowd out
    // gcode storage on an embedded device.
    const std::vector<std::string> candidates = download_dir_candidates(env);

    // Evaluate all candidates — pick the one with the most free space.
    // Track best across all writable dirs (even those below threshold) so we
    // can produce an actionable error message when no candidate qualifies.
    std::string best_dir; // best dir meeting threshold (used for return)
    uint64_t best_space = 0;
    std::string best_dir_overall; // best writable dir regardless of threshold (for diag)
    uint64_t best_space_overall = 0;

    for (const auto& dir : candidates) {
        if (!helix::paths::is_writable_dir(dir)) {
            spdlog::debug("[UpdateChecker] Skipping {} (not writable)", dir);
            continue;
        }

        auto space = helix::paths::available_space(dir);

        if (space > best_space_overall) {
            best_space_overall = space;
            best_dir_overall = dir;
        }

        if (space < threshold_bytes) {
            // Logged at info: this is the only signal left when an update
            // fails for disk-space reasons, so it is worth the small log cost.
            spdlog::info("[UpdateChecker] Skipping {} ({:.1f} MB free, need {:.0f} MB)", dir,
                         static_cast<double>(space) / (1024.0 * 1024.0),
                         static_cast<double>(threshold_bytes) / (1024.0 * 1024.0));
            continue;
        }

        if (space > best_space) {
            best_space = space;
            best_dir = dir;
        }
    }

    if (diag != nullptr) {
        diag->best_dir = best_dir_overall;
        diag->best_free_bytes = best_space_overall;
        diag->threshold_bytes = threshold_bytes;
    }

    if (best_dir.empty()) {
        spdlog::error("[UpdateChecker] No writable directory with {} MB free space "
                      "(best candidate: {} with {:.1f} MB)",
                      threshold_bytes / (1024 * 1024),
                      best_dir_overall.empty() ? "<none>" : best_dir_overall,
                      static_cast<double>(best_space_overall) / (1024.0 * 1024.0));
        return {}; // Caller must handle empty path
    }

    spdlog::info("[UpdateChecker] Download directory: {} ({:.0f} MB free)", best_dir,
                 static_cast<double>(best_space) / (1024.0 * 1024.0));

    if (best_dir.back() != '/') {
        best_dir += '/';
    }
    return best_dir + kDownloadFilename;
}

void UpdateChecker::report_download_status(DownloadStatus status, int progress,
                                           const std::string& text, const std::string& error) {
    if (shutting_down_.load())
        return;

    {
        std::lock_guard<std::mutex> lock(mutex_);
        download_status_ = status;
        download_progress_ = progress;
        download_error_ = error;
    }

    async_lifetime_.defer("UpdateChecker::set_download_status", [this, status, progress, text]() {
        if (subjects_initialized_) {
            lv_subject_set_int(&download_status_subject_, static_cast<int>(status));
            lv_subject_set_int(&download_progress_subject_, progress);
            lv_subject_set_string(&download_text_subject_, text.c_str());
        }
    });
}

// Download and Install

void UpdateChecker::start_download(InstallOrigin origin) {
    if (shutting_down_.load())
        return;

#ifdef HELIX_PLATFORM_X86_DESKTOP
    // The desktop build never rewrites its own install: Install Update opens the
    // release page (UpdatesSettingsOverlay), and the installer it would run here
    // treats every in-app update as the kiosk flavour.
    spdlog::warn("[UpdateChecker] Download refused: the desktop build updates through its "
                 "installer, not in-app");
    report_download_status(DownloadStatus::Error, 0,
                           lv_tr("Error: This install can't update itself"),
                           "desktop build: install updates with the installer");
    return;
#endif

    // Firmware-managed devices own updates via their own package pipeline, and a
    // read-only / non-writable install tree can't be swapped at all. Never
    // self-download/install in either case — it would fight the firmware's setup
    // or fail the atomic directory rename.
    if (update_install_suppressed()) {
        spdlog::info("[UpdateChecker] Download skipped: installing is suppressed - {}",
                     install_suppression_reason());
        // Must leave a non-Idle status behind. update_download_modal.xml binds
        // every container AND every button row to a NON-ZERO download_status,
        // so returning at Idle leaves the user staring at an empty dialog with
        // no buttons — which reads as "the update prompt froze".
        report_download_status(DownloadStatus::Error, 0,
                               lv_tr("Error: This install can't update itself"),
                               install_suppression_reason());
        return;
    }

    // Safety: refuse download while a job owns the machine. Preparing counts —
    // a user who just committed to a print should not have the CPU and network
    // pulled out from under the pre-start block.
    const auto lifecycle = get_printer_state().print_state().get_print_lifecycle();
    if (job_holds_machine(lifecycle)) {
        spdlog::warn("[UpdateChecker] Cannot download update while printing");
        report_download_status(DownloadStatus::Error, 0,
                               lv_tr("Error: Cannot update while printing"),
                               "Stop the print before installing updates");
        TelemetryManager::instance().record_update_failure("print_in_progress", "",
                                                           helix::platform::current_key());
        return;
    }

    // Fail fast where the installer would refuse anyway: the service
    // definition is the one payload piece that lands on the root filesystem,
    // and on boards whose root overlay is full the installer refuses only
    // AFTER the app has downloaded the whole archive. Only where the update
    // writes it (update_writes_service_dest); install.sh's pre-flight remains
    // the authority. A self-update keeps an init script that is already
    // installed, so with one present a failed probe is only worth a warning.
    {
        auto* rc = get_runtime_config();
        if (update_writes_service_dest(geteuid() == 0, helix::host_runs_systemd()) &&
            !(rc && rc->test_mode)) {
            const std::string init_dir = init_service_dest_dir();
            const std::string failure = service_dest_probe_error(init_dir);
            if (!failure.empty() && service_definition_installed(init_dir)) {
                spdlog::warn("[UpdateChecker] {} is full or read-only; continuing, the "
                             "installed service definition is kept as it is",
                             init_dir);
            } else if (!failure.empty()) {
                spdlog::error("[UpdateChecker] Service destination unwritable, not "
                              "downloading: {}",
                              failure);
                report_download_status(DownloadStatus::Error, 0, failure,
                                       "Service destination unwritable before download");
                TelemetryManager::instance().record_update_failure("service_dest_unwritable", "",
                                                                   helix::platform::current_key());
                return;
            }
        }
    }

    std::unique_lock<std::mutex> lock(mutex_);
    if (!cached_info_ || cached_info_->download_url.empty()) {
        spdlog::error("[UpdateChecker] start_download() called without cached update info");
        // Unlock before report_download_status (it also acquires mutex_)
        lock.unlock();
        report_download_status(DownloadStatus::Error, 0, lv_tr("Error: No update available"),
                               "No update information cached");
        TelemetryManager::instance().record_update_failure("no_cached_update", "",
                                                           helix::platform::current_key());
        return;
    }

    // Only a release from a manifest whose signature verified, with the hash that signature
    // vouches for, is downloaded. A release found through the GitHub fallback carries neither:
    // it can tell the user an update exists, never install it.
    if (!helix::release_is_verified(*cached_info_)) {
        const std::string version = cached_info_->version;
        lock.unlock();
        spdlog::error("[UpdateChecker] Download refused: v{} did not come from a signed manifest",
                      version);
        report_download_status(DownloadStatus::Error, 0, lv_tr("Error: Update can't be verified"),
                               "The release list's signature could not be verified");
        TelemetryManager::instance().record_update_failure("unsigned_manifest", version,
                                                           helix::platform::current_key());
        return;
    }

    // Already busy AND the modal is showing it — a double tap on Install.
    // Leave the in-progress screen alone. Verifying belongs here too: the
    // worker is mid-SHA256 and equally not restartable.
    auto current = download_status_.load();
    if (current == DownloadStatus::Downloading || current == DownloadStatus::Verifying ||
        current == DownloadStatus::Installing) {
        spdlog::warn("[UpdateChecker] Download already in progress");
        return;
    }

    lock.unlock();

    // NEVER join the previous worker here. This runs on the LVGL thread from a
    // button's event callback, and the worker can be parked inside the
    // SYNCHRONOUS helix::tls::trusted_download(), whose req->timeout is 3600 seconds
    // and which only a TransferCancel ends early. A join therefore freezes the
    // touchscreen for up to an hour with no repaint.
    //
    // The status enum checked above cannot answer "is a worker alive":
    // cancel_download() only sets a flag, and the worker cannot act on it
    // before trusted_download() returns, while
    // UpdatesSettingsOverlay::hide_update_download_modal() resets the status to
    // Idle the instant the user taps Cancel. An Install, Cancel, Install
    // sequence passes that enum guard, so only the worker's own `active` below
    // refuses it.
    if (download_in_flight()) {
        spdlog::warn("[UpdateChecker] Previous download worker still running — refusing re-entry "
                     "(cancel is deferred; libhv cannot be interrupted)");
        report_download_status(DownloadStatus::Error, 0,
                               lv_tr("Error: Previous download still finishing"),
                               "A previous download is still finishing. Wait a few seconds "
                               "and try again.");
        return;
    }

    // The worker has returned, so this join is immediate.
    if (download_thread_.joinable()) {
        download_thread_.join();
    }

    report_download_status(DownloadStatus::Downloading, 0, lv_tr("Starting download..."));

    // Wrap — pthread_create EAGAIN under thread exhaustion throws
    // std::system_error; if this is invoked from a UI event-cb frame the
    // throw aborts via std::terminate ([L083]).
    // The worker's state exists before its thread, and `active` is true from
    // the start: it is what every later caller uses to tell "a worker exists"
    // from "the status enum says something", and setting it inside the thread
    // body would leave a window where neither is true. The worker takes the
    // release and the lifetime token with it, on this thread, and from then on
    // reads neither the cached release nor the lifetime guard.
    auto worker = make_download_worker();
    download_worker_ = worker;
    try {
        download_thread_ = helix::make_thread([this, worker, origin]() {
            // Clears on every exit path, including a throw out of do_download()
            // (which would terminate anyway, but leaving the flag set would
            // wedge every future attempt behind the re-entry guard). It goes
            // through the worker's own copy, never through the checker: by the
            // time this runs, the checker may be gone.
            DownloadWorker::ActiveGuard guard{worker};
            do_download(*this, origin, *worker);
        });
    } catch (const std::system_error& e) {
        worker->active.store(false);
        spdlog::error("[UpdateChecker] Failed to spawn download thread: {}", e.what());
        report_download_status(DownloadStatus::Error, 0, lv_tr("System busy — try again"));
    }
}

void UpdateChecker::cancel_download() {
    if (download_worker_) {
        download_worker_->cancelled.store(true);
        if (download_worker_->transfer_cancel)
            download_worker_->transfer_cancel->cancel();
    }
    // Deferred, not immediate. The transfer ends within about a second of the
    // cancel, and the worker observes the flag only then. download_in_flight()
    // stays true until then and start_download() refuses re-entry on it: the
    // caller resets download_status_ to Idle before the worker is gone.
    if (download_in_flight()) {
        spdlog::info("[UpdateChecker] Download cancel requested — the worker stops when the "
                     "current transfer ends");
    }
}

void UpdateChecker::reap_download_thread(std::chrono::milliseconds wait) {
    if (!download_thread_.joinable()) {
        return;
    }
    DownloadWorker& worker = *download_worker_;
    const auto deadline = std::chrono::steady_clock::now() + wait;
    while (worker.active.load()) {
        if (std::chrono::steady_clock::now() >= deadline) {
            // Give up and detach. The worker is inside the synchronous
            // trusted_download() (req->timeout = 3600s),
            // so joining would hang shutdown, and on the destructor path
            // process exit, for up to an hour. This is the same escape hatch
            // HttpExecutor::stop() takes, for the same reason.
            //
            // Safe before the install: from its next check the worker reads
            // only its own state, and the queue drops the reports it queued,
            // because shutdown() and the destructor move the generation its
            // token carries before they return. A worker already inside
            // do_install() goes on from its own copy of the install plan.
            //
            // Not a violation of the "no detach for one-shot work" rule: that
            // rule is about SPAWNING detached (pthread_create EAGAIN then
            // std::terminate, #724/#837). The thread already exists here.
            worker.abandoned.store(true);
            download_thread_.detach();
            return;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    download_thread_.join();
}

void UpdateChecker::report_from_worker(UpdateChecker* checker, const DownloadWorker& worker,
                                       DownloadStatus status, int progress, const std::string& text,
                                       const std::string& error) {
    // defer() drops the callback here, and again when the queue applies it,
    // once the generation has moved on.
    worker.lifetime.defer("UpdateChecker::worker_status",
                          [checker, status, progress, text, error]() {
                              checker->report_download_status(status, progress, text, error);
                          });
}

void UpdateChecker::report_download_failure(UpdateChecker* checker, const DownloadWorker& worker,
                                            const char* telemetry_kind, const std::string& text,
                                            const std::string& error, int http_code,
                                            int64_t file_size, int64_t exit_code,
                                            const std::string& telemetry_error, int telemetry_code,
                                            const std::string& telemetry_host) {
    worker.lifetime.defer(
        "UpdateChecker::download_failed",
        [checker, kind = std::string(telemetry_kind), version = worker.version, text, error,
         http_code, file_size, exit_code, telemetry_error, telemetry_code, telemetry_host]() {
            checker->report_download_status(DownloadStatus::Error, 0, text, error);
            TelemetryManager::UpdateFailureDetail detail;
            detail.transfer_error = telemetry_error;
            detail.transfer_code = telemetry_code;
            detail.host = telemetry_host;
            TelemetryManager::instance().record_update_failure(
                kind, version, helix::platform::current_key(), http_code, file_size, exit_code,
                detail);
        });
}

void UpdateChecker::report_download(UpdateChecker* checker, DownloadWorker* worker,
                                    DownloadStatus status, int progress, const std::string& text,
                                    const std::string& error) {
    if (worker) {
        report_from_worker(checker, *worker, status, progress, text, error);
    } else {
        checker->report_download_status(status, progress, text, error);
    }
}

void UpdateChecker::queue_on_main(DownloadWorker* worker, const char* tag,
                                  helix::ui::UpdateCallback fn) {
    if (worker) {
        worker->lifetime.defer(tag, std::move(fn));
        return;
    }
    helix::ui::queue_update(tag, std::move(fn)); // QUEUE_TAG_OK: callers pass literals
}

void UpdateChecker::do_download(UpdateChecker& checker, InstallOrigin origin,
                                DownloadWorker& worker) {
    // From here to do_install() the worker reads its own state and static
    // functions only. Once a reap marks it abandoned it stops at its next
    // check, and every report it makes is queued through its token, so neither
    // needs the checker to exist.
    if (worker.abandoned.load() || worker.url.empty()) {
        return;
    }
    const std::string& url = worker.url;

    // Installing a zip release needs *some* way to read a zip. `unzip` is the
    // usual one, but the K2's OpenWrt firmware ships no unzip binary and no
    // BusyBox unzip applet — only python3, which can do the job. Fail solely
    // when neither exists, rather than demanding unzip specifically.
    if (path_is_zip(url) && available_zip_tool(worker.plan.environment) == ZipTool::None) {
        spdlog::error("[UpdateChecker] Neither `unzip` nor a python3 with zipfile+zlib is "
                      "available — cannot install zip releases on this system");
        report_download_failure(&checker, worker, "missing_unzip",
                                lv_tr("Error: `unzip` not installed"),
                                "Install unzip (or a python3 with zlib), then retry the update");
        return;
    }

    DownloadPathDiag diag;
    auto download_path = get_download_path(worker.plan.environment, &diag,
                                           required_download_space_bytes(worker.download_bytes));
    if (download_path.empty()) {
        // Build an actionable subtitle that names the dir we tried and the
        // shortfall, so users can see *where* to free up space rather than
        // staring at a generic message.
        const auto need_mb = diag.threshold_bytes / (1024 * 1024);
        std::string detail;
        if (diag.best_dir.empty()) {
            detail = fmt::format("No writable directory found. Need {} MB free.", need_mb);
        } else {
            const auto have_mb = static_cast<double>(diag.best_free_bytes) / (1024.0 * 1024.0);
            detail = fmt::format("Need {} MB free; {} has {:.0f} MB. Free up disk space and retry.",
                                 need_mb, diag.best_dir, have_mb);
        }
        report_download_failure(&checker, worker, "no_disk_space",
                                lv_tr("Error: Not enough disk space"), detail);
        return;
    }

    // Rewrite the staged filename to match the URL's archive format. The
    // extraction path (extract_installer_from_tarball) dispatches on extension,
    // so a .zip URL must land in a .zip file — not the legacy .tar.gz name.
    if (path_is_zip(url)) {
        auto slash = download_path.find_last_of('/');
        std::string dir = (slash == std::string::npos) ? "" : download_path.substr(0, slash + 1);
        download_path = dir + kDownloadFilenameZip;
    }

    // Never start the transfer on a worker the checker has stopped waiting
    // for: the transfer can run for an hour.
    if (worker.abandoned.load()) {
        return;
    }

    spdlog::info("[UpdateChecker] Downloading {} to {}", url, download_path);

    // Progress callback, called on this thread by trusted_download(). It reads
    // only the worker's throttle and queues each report through the token, so
    // a worker that was abandoned or cancelled queues nothing.
    auto progress_cb = [&checker, &worker](size_t received, size_t total) {
        if (worker.abandoned.load() || worker.cancelled.load())
            return;

        int percent = 0;
        if (total > 0) {
            percent = static_cast<int>((100 * received) / total);
        }

        // Throttle UI updates to every 2%
        if (percent - worker.progress_shown >= 2 || percent == 100) {
            worker.progress_shown = percent;
            auto mb_received = static_cast<double>(received) / (1024.0 * 1024.0);
            auto mb_total = static_cast<double>(total) / (1024.0 * 1024.0);
            auto text =
                fmt::format(lv_tr("Downloading... {:.1f}/{:.1f} MB"), mb_received, mb_total);
            report_from_worker(&checker, worker, DownloadStatus::Downloading, percent, text);
        }
    };

    helix::tls::TransferFailure transfer;
    // The primary and its mirror share one CA store load.
    const helix::tls::TrustSession trust;
    const size_t result = helix::download_first_available(
        {url, worker.mirror_url},
        [&](const std::string& source) {
            if (source != url) {
                spdlog::warn("[UpdateChecker] Download from {} failed ({}); trying {}", url,
                             helix::tls::failure_kind_name(transfer.kind), source);
                worker.progress_shown = 0;
            }
            transfer = {};
            return helix::tls::trusted_download(source, download_path, progress_cb, &transfer,
                                                worker.transfer_cancel.get());
        },
        [&worker] { return worker.abandoned.load() || worker.cancelled.load(); });

    if (worker.abandoned.load()) {
        // reap_download_thread() may have detached this thread and the
        // checker may be gone. Clean up the file and touch nothing of it.
        std::remove(download_path.c_str());
        return;
    }

    if (worker.cancelled.load()) {
        spdlog::info("[UpdateChecker] Download cancelled");
        std::remove(download_path.c_str());
        report_from_worker(&checker, worker, DownloadStatus::Idle, 0, "");
        return;
    }

    if (result == 0) {
        const char* kind = helix::tls::failure_kind_name(transfer.kind);
        spdlog::error("[UpdateChecker] Download failed from {}: {} (code {}, HTTP {}, host {})",
                      url, *kind ? kind : "unknown", transfer.code, transfer.http_status,
                      transfer.host);
        std::remove(download_path.c_str()); // Clean up partial download
        report_download_failure(&checker, worker, "download_failed",
                                lv_tr("Error: Download failed"), "Failed to download update file",
                                transfer.http_status, -1, -1, kind, transfer.code,
                                telemetry_release_host(transfer.host));
        return;
    }

    if (result < 1024 * 1024) {
        spdlog::error("[UpdateChecker] Downloaded file too small: {} bytes", result);
        std::remove(download_path.c_str());
        report_download_failure(&checker, worker, "file_too_small",
                                lv_tr("Error: Invalid download"), "Downloaded file is too small",
                                -1, static_cast<int64_t>(result));
        return;
    }
    if (result > 150 * 1024 * 1024) {
        spdlog::error("[UpdateChecker] Downloaded file too large: {} bytes", result);
        std::remove(download_path.c_str());
        report_download_failure(&checker, worker, "file_too_large",
                                lv_tr("Error: Invalid download"), "Downloaded file is too large",
                                -1, static_cast<int64_t>(result));
        return;
    }

    spdlog::info("[UpdateChecker] Download complete: {} bytes", result);
    report_from_worker(&checker, worker, DownloadStatus::Verifying, 100,
                       lv_tr("Verifying download..."));

    // Verify archive integrity (fork/exec to avoid shell injection)
    bool corrupt = false;
    if (path_is_zip(download_path)) {
        switch (verify_zip_integrity(download_path, worker.plan.environment)) {
        case ZipIntegrity::Ok:
            break;
        case ZipIntegrity::Corrupt:
            corrupt = true;
            break;
        case ZipIntegrity::Unverifiable:
            // Nothing on this system can test the archive. Don't fail the
            // update on a missing tool — the SHA256 check below is the real
            // integrity gate whenever the manifest supplies a hash.
            spdlog::warn("[UpdateChecker] No tool available to test zip integrity; "
                         "relying on SHA256 verification");
            break;
        }
    } else {
        corrupt = UpdateChecker::safe_exec({resolve_tool("gunzip"), "-t", download_path},
                                           worker.plan.environment) != 0;
    }
    // Testing the archive took long enough for a reap to give up waiting.
    // From here the worker checks after every slow step, before it logs or
    // reports: at process exit the loggers are gone while a detached worker
    // still runs.
    if (worker.abandoned.load()) {
        std::remove(download_path.c_str());
        return;
    }
    if (corrupt) {
        spdlog::error("[UpdateChecker] Archive verification failed");
        std::remove(download_path.c_str());
        report_download_failure(
            &checker, worker, "corrupt_download", lv_tr("Error: Corrupt download"),
            "Downloaded file failed integrity check", -1, static_cast<int64_t>(result));
        return;
    }

    spdlog::info("[UpdateChecker] Archive verified OK");

    const bool right_architecture =
        validate_elf_architecture(download_path, worker.plan.environment);
    if (worker.abandoned.load()) {
        std::remove(download_path.c_str());
        return;
    }
    if (!right_architecture) {
        spdlog::error("[UpdateChecker] Downloaded update is for wrong architecture!");
        std::remove(download_path.c_str());
        report_download_failure(&checker, worker, "wrong_architecture",
                                lv_tr("Error: Wrong architecture"),
                                "Downloaded binary doesn't match this device's architecture");
        return;
    }

    // Verify the SHA-256 the signed manifest gave for this download
    if (worker.sha256.empty()) {
        spdlog::error("[UpdateChecker] No SHA256 hash for {}, refusing to install", download_path);
        std::remove(download_path.c_str());
        report_download_failure(&checker, worker, "sha256_missing",
                                lv_tr("Error: Verification failed"),
                                "No checksum to verify the download against");
        return;
    }
    report_from_worker(&checker, worker, DownloadStatus::Verifying, 100,
                       lv_tr("Verifying SHA256 checksum..."));
    const auto actual_sha256 = helix::compute_file_sha256(download_path);
    // Hashing takes seconds on a small board, so this is where a reap's wait
    // most often runs out.
    if (worker.abandoned.load()) {
        std::remove(download_path.c_str());
        return;
    }

    if (actual_sha256.empty()) {
        spdlog::error("[UpdateChecker] Failed to compute SHA256 of {}", download_path);
        std::remove(download_path.c_str());
        report_download_failure(&checker, worker, "sha256_compute_failed",
                                lv_tr("Error: Verification failed"),
                                "Could not compute checksum of downloaded file");
        return;
    }

    if (actual_sha256 != worker.sha256) {
        spdlog::error("[UpdateChecker] SHA256 mismatch! expected={} actual={}", worker.sha256,
                      actual_sha256);
        std::remove(download_path.c_str());
        report_download_failure(&checker, worker, "sha256_mismatch",
                                lv_tr("Error: Checksum mismatch"),
                                "Downloaded file does not match expected checksum");
        return;
    }

    spdlog::info("[UpdateChecker] SHA256 verified OK: {}", actual_sha256);

    // do_install() refuses a worker whose download was cancelled, which is
    // every worker a reap abandoned: shutdown() and the destructor set
    // `cancelled` before they wait.
    do_install(&checker, worker.plan, download_path, origin, &worker);
}

std::shared_ptr<UpdateChecker::DownloadWorker> UpdateChecker::make_download_worker() {
    // Main thread only, before the worker's thread exists: everything the
    // worker reads from then on is copied here.
    std::lock_guard<std::mutex> lock(mutex_);
    InstallPlan plan = make_install_plan(cached_version_locked());
    auto worker = std::make_shared<DownloadWorker>(async_lifetime_.token(), std::move(plan));
    worker->transfer_cancel = std::make_shared<helix::tls::TransferCancel>();
    if (cached_info_) {
        worker->url = cached_info_->download_url;
        worker->mirror_url = helix::release_mirror_url(
            cached_info_->download_url, effective_r2_base_url(), cached_info_->tag_name);
        worker->version = cached_info_->version;
        worker->sha256 = cached_info_->sha256;
        worker->download_bytes = cached_info_->download_bytes;
    }
    return worker;
}
