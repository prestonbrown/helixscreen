// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

/**
 * @file gcode_preview_sweep.h
 * @brief Removing the preview copies an earlier run left in gcode_temp.
 *
 * A preview copy is deleted when the view holding it lets go. One still held
 * when the app stops (a finished print's status screen left up at power-off,
 * an update, a crash) has no owner after the restart and would stay on the
 * card forever. At startup nothing can hold a copy yet, so every file in
 * gcode_temp is stale.
 *
 * The directory is set aside with one rename on the main thread, so no preview
 * can open a file the sweep is deleting, and a background thread deletes it at
 * the lowest CPU and disk priority, a slice at a time, so freeing hundreds of
 * megabytes never stalls the disk Klipper and Moonraker share.
 */

namespace helix::gcode {

/// Renames @p cache_dir to a sibling "<cache_dir>.stale-<n>" when it holds any
/// entry, so a fresh gcode_temp is created on next use. Returns the new path,
/// or "" when there was nothing to set aside or the rename failed; a failed
/// rename still removes the partial downloads in place.
std::string set_aside_stale_previews(const std::string& cache_dir);

/// Every set-aside directory beside @p cache_dir: this run's, and any an earlier
/// run did not finish deleting.
std::vector<std::string> stale_preview_dirs(const std::string& cache_dir);

/// How the deletion spreads its disk work out.
struct SweepPace {
    /// A file is shrunk by this much at a time before it is unlinked.
    std::uint64_t slice_bytes = 8ull * 1024 * 1024;
    /// The wait after each slice and after each file.
    std::chrono::milliseconds pause{100};
};

/// Deletes every file in each of @p dirs, then the directories. Returns the
/// bytes freed. @p wait sleeps for a pause and returns false once the sweep
/// should stop, which ends it at the next pause.
std::uint64_t delete_paced(const std::vector<std::string>& dirs, const SweepPace& pace,
                           const std::function<bool(std::chrono::milliseconds)>& wait);

/// Owns the startup sweep: holds an exclusive lock beside the cache for its
/// lifetime, sets the stale copies aside, and runs delete_paced() over
/// stale_preview_dirs() on a background thread at background CPU and idle disk
/// priority. stop() (and the destructor) ends the sweep at its next pause and
/// joins the thread.
class StalePreviewSweeper {
  public:
    StalePreviewSweeper() = default;
    ~StalePreviewSweeper();
    StalePreviewSweeper(const StalePreviewSweeper&) = delete;
    StalePreviewSweeper& operator=(const StalePreviewSweeper&) = delete;

    /// Takes the lock "<cache_dir>.lock", sets the cache aside and starts the
    /// deletion. Returns false, touching nothing, when another instance holds
    /// the lock (its copies are live) or this sweeper already started.
    bool start(const std::string& cache_dir, SweepPace pace = {});
    void stop();

  private:
    std::mutex mutex_;
    std::condition_variable wake_;
    bool stopping_ = false;
    std::thread thread_;
    int lock_fd_ = -1;
};

} // namespace helix::gcode
