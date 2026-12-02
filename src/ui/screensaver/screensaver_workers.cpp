// SPDX-License-Identifier: GPL-3.0-or-later

#if HELIX_ENABLE_SCREENSAVER

#include "screensaver_workers.h"

#include "exception_policy.h"
#include "helix_thread.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <string>

#if defined(__linux__)
#include <cstring>
#include <pthread.h>
#include <sched.h>
#endif

namespace helix::ui {

namespace {

/// Runs the calling thread on `cpus` only. False where that is not possible.
bool pin_calling_thread([[maybe_unused]] const std::vector<int>& cpus) {
#if defined(__linux__)
    cpu_set_t set;
    CPU_ZERO(&set);
    for (int cpu : cpus) {
        if (cpu >= 0 && cpu < CPU_SETSIZE) {
            CPU_SET(cpu, &set);
        }
    }
    return CPU_COUNT(&set) > 0 && sched_setaffinity(0, sizeof(set), &set) == 0;
#else
    return false;
#endif
}

} // namespace

SaverWorkers::SaverWorkers(size_t wanted, const std::vector<int>& cpus) : cpus_(cpus) {
#if defined(__linux__)
    if (!cpus_.empty()) {
        cpu_set_t before;
        CPU_ZERO(&before);
        if (sched_getaffinity(0, sizeof(before), &before) == 0 && pin_calling_thread(cpus_)) {
            caller_mask_.resize(sizeof(before));
            std::memcpy(caller_mask_.data(), &before, sizeof(before));
        } else {
            spdlog::debug("[SaverWorkers] could not keep the caller on its {} fast cores",
                          cpus_.size());
        }
    }
#endif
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
#if defined(__linux__)
    if (!caller_mask_.empty()) {
        cpu_set_t before;
        std::memcpy(&before, caller_mask_.data(), sizeof(before));
        sched_setaffinity(0, sizeof(before), &before);
    }
#endif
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
    if (!cpus_.empty() && !pin_calling_thread(cpus_)) {
        spdlog::debug("[SaverWorkers] lane {} could not keep to its {} fast cores", lane,
                      cpus_.size());
    }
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
