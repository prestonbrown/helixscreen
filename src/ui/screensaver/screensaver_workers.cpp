// SPDX-License-Identifier: GPL-3.0-or-later

#if HELIX_ENABLE_SCREENSAVER

#include "screensaver_workers.h"

#include "exception_policy.h"
#include "helix_thread.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <string>

#if defined(__linux__)
#include <pthread.h>
#endif

namespace helix::ui {

SaverWorkers::SaverWorkers(size_t wanted) {
    for (size_t lane = 1; lane < wanted; lane++) {
        const bool started = helix::contain_exceptions("[SaverWorkers] thread start", [&] {
            threads_.push_back(helix::make_thread(&SaverWorkers::work, this, lane));
        });
        if (!started) {
            spdlog::warn("[SaverWorkers] {} of {} lanes started", lanes(), wanted);
            break;
        }
    }
}

SaverWorkers::~SaverWorkers() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        stopping_ = true;
    }
    start_.notify_all();
    for (std::thread& t : threads_) {
        t.join();
    }
}

void SaverWorkers::run(size_t lanes, const std::function<void(size_t)>& job) {
    const size_t n = std::min(lanes, this->lanes());
    if (n <= 1) {
        job(0);
        return;
    }
    {
        std::lock_guard<std::mutex> lock(mutex_);
        job_ = &job;
        job_lanes_ = n;
        pending_ = n - 1;
        generation_++;
    }
    start_.notify_all();
    job(0);
    std::unique_lock<std::mutex> lock(mutex_);
    done_.wait(lock, [this] { return pending_ == 0; });
    job_ = nullptr;
}

void SaverWorkers::work(size_t lane) {
#if defined(__linux__)
    const std::string name = "helix-saver-" + std::to_string(lane);
    pthread_setname_np(pthread_self(), name.c_str());
#endif
    uint64_t seen = 0;
    std::unique_lock<std::mutex> lock(mutex_);
    for (;;) {
        start_.wait(lock, [&] { return stopping_ || generation_ != seen; });
        if (stopping_) {
            return;
        }
        seen = generation_;
        if (lane >= job_lanes_) {
            continue;
        }
        const std::function<void(size_t)>* job = job_;
        lock.unlock();
        (*job)(lane);
        lock.lock();
        if (--pending_ == 0) {
            done_.notify_one();
        }
    }
}

} // namespace helix::ui

#endif // HELIX_ENABLE_SCREENSAVER
