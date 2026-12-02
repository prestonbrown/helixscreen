// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <mutex>
#include <thread>
#include <vector>

namespace helix::ui {

/**
 * @brief A saver's own worker threads, parked between frames
 *
 * run() hands one job to every lane at once: lane 0 runs on the caller, the rest on the
 * workers, and run() returns once every lane has returned, so nothing a job wrote is touched
 * by a worker afterwards. A job touches only saver-owned buffers: never LVGL, a subject or the
 * UpdateQueue. The destructor stops and joins every worker.
 */
class SaverWorkers {
  public:
    /**
     * @brief Starts `wanted` - 1 workers; lanes() is fewer when a thread could not start
     *
     * With `cpus` (processor numbers, such as a big.LITTLE board's big cores) the workers and
     * the constructing thread run on those cores only, until the destructor, which must run
     * on the constructing thread, puts that thread's cores back. Where the cores cannot be
     * set, everything runs wherever the scheduler puts it.
     */
    explicit SaverWorkers(size_t wanted, const std::vector<int>& cpus = {});
    ~SaverWorkers();
    SaverWorkers(const SaverWorkers&) = delete;
    SaverWorkers& operator=(const SaverWorkers&) = delete;

    size_t lanes() const {
        return threads_.size() + 1;
    }
    /// Runs `job(lane)` for each lane in [0, min(lanes, lanes())) and waits for all of them.
    void run(size_t lanes, const std::function<void(size_t)>& job);

  private:
    void work(size_t lane);

    std::mutex mutex_;
    std::condition_variable start_;
    std::condition_variable done_;
    const std::function<void(size_t)>* job_ = nullptr;
    size_t job_lanes_ = 0;
    size_t pending_ = 0;
    uint64_t generation_ = 0;
    bool stopping_ = false;
    std::vector<std::thread> threads_;
    std::vector<int> cpus_;
    /// The constructing thread's cores before they were set, to put back; empty when unset.
    std::vector<unsigned char> caller_mask_;
};

} // namespace helix::ui
