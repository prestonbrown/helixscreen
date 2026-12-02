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
     * With `cpus` (processor numbers, such as a big.LITTLE board's big cores) each worker
     * keeps to those cores. The constructing thread, which runs lane 0, keeps its own: a
     * thread it starts later would inherit a narrowed mask. Where the cores cannot be set,
     * the workers run wherever the scheduler puts them.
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

    friend class SaverWorkersTestAccess;
    /// Lanes from this one on fail to start, as a thread start refused by the system does.
    static inline size_t s_first_failing_lane = SIZE_MAX;
};

} // namespace helix::ui
