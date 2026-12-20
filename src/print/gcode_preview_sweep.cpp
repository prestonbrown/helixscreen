// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "gcode_preview_sweep.h"

#include "helix_fs.h"
#include "helix_thread.h"

#include <spdlog/spdlog.h>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace helix::gcode {

namespace {

constexpr std::string_view kStaleMarker = ".stale-";

/// Shrinks @p path a slice at a time, pausing between slices, then unlinks it.
/// Returns the bytes freed; false in @p go_on once @p wait says to stop.
std::uint64_t delete_file_paced(const std::string& path, const SweepPace& pace,
                                const std::function<bool(std::chrono::milliseconds)>& wait,
                                bool& go_on) {
    std::uint64_t size = 0;
    const int fd = ::open(path.c_str(), O_WRONLY | O_CLOEXEC);
    if (fd >= 0) {
        struct stat st {};
        if (::fstat(fd, &st) == 0 && st.st_size > 0) {
            size = static_cast<std::uint64_t>(st.st_size);
        }
        std::uint64_t left = size;
        while (go_on && pace.slice_bytes > 0 && left > pace.slice_bytes) {
            left -= pace.slice_bytes;
            if (::ftruncate(fd, static_cast<off_t>(left)) != 0) {
                break;
            }
            go_on = wait(pace.pause);
        }
        ::close(fd);
    }
    if (!go_on) {
        return 0;
    }
    if (!helix::fs::remove(path)) {
        return 0;
    }
    go_on = wait(pace.pause);
    return size;
}

} // namespace

std::string set_aside_stale_previews(const std::string& cache_dir) {
    if (cache_dir.empty()) {
        return {};
    }
    const auto entries = helix::fs::list_dir(cache_dir);
    if (!entries || entries->empty()) {
        return {};
    }
    const auto stamp = std::chrono::duration_cast<std::chrono::nanoseconds>(
                           std::chrono::system_clock::now().time_since_epoch())
                           .count();
    std::string stale = cache_dir + std::string(kStaleMarker) + std::to_string(stamp);
    if (!helix::fs::rename(cache_dir, stale)) {
        spdlog::warn("[PreviewSweep] Could not set aside {}: errno {}", cache_dir, errno);
        return {};
    }
    spdlog::info("[PreviewSweep] Set aside {} stale preview file(s) in {}", entries->size(), stale);
    return stale;
}

std::vector<std::string> stale_preview_dirs(const std::string& cache_dir) {
    std::vector<std::string> out;
    if (cache_dir.empty()) {
        return out;
    }
    const std::string parent(helix::fs::parent_path(cache_dir));
    const std::string prefix =
        std::string(helix::fs::filename(cache_dir)) + std::string(kStaleMarker);
    const auto entries = helix::fs::list_dir(parent.empty() ? "." : parent);
    if (!entries) {
        return out;
    }
    for (const auto& e : *entries) {
        if (e.is_dir && e.name.rfind(prefix, 0) == 0) {
            out.push_back(e.path);
        }
    }
    return out;
}

std::uint64_t delete_paced(const std::vector<std::string>& dirs, const SweepPace& pace,
                           const std::function<bool(std::chrono::milliseconds)>& wait) {
    std::uint64_t freed = 0;
    bool go_on = true;
    for (const auto& dir : dirs) {
        const auto entries = helix::fs::list_dir(dir);
        if (entries) {
            for (const auto& e : *entries) {
                if (!go_on) {
                    return freed;
                }
                if (e.is_regular) {
                    freed += delete_file_paced(e.path, pace, wait, go_on);
                } else {
                    helix::fs::remove_all(e.path);
                }
            }
        }
        if (!go_on) {
            return freed;
        }
        helix::fs::remove(dir);
    }
    return freed;
}

StalePreviewSweeper::~StalePreviewSweeper() {
    stop();
}

void StalePreviewSweeper::start(const std::string& cache_dir, SweepPace pace) {
    if (thread_.joinable()) {
        return;
    }
    auto dirs = stale_preview_dirs(cache_dir);
    if (dirs.empty()) {
        return;
    }
    stopping_ = false;
    thread_ = helix::make_background_thread([this, dirs = std::move(dirs), pace]() {
        helix::lower_current_thread_io_priority();
        const auto t0 = std::chrono::steady_clock::now();
        const std::uint64_t freed = delete_paced(dirs, pace, [this](std::chrono::milliseconds d) {
            std::unique_lock<std::mutex> lock(mutex_);
            return !wake_.wait_for(lock, d, [this] { return stopping_; });
        });
        spdlog::info("[PreviewSweep] Freed {} bytes of stale preview copies in {} ms", freed,
                     std::chrono::duration_cast<std::chrono::milliseconds>(
                         std::chrono::steady_clock::now() - t0)
                         .count());
    });
}

void StalePreviewSweeper::stop() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        stopping_ = true;
    }
    wake_.notify_all();
    if (thread_.joinable()) {
        thread_.join();
    }
}

} // namespace helix::gcode
