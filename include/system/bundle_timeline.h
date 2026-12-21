// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <spdlog/spdlog.h>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <string>
#include <utility>
#include <vector>

namespace helix {

/// Times the steps of one debug-bundle run on a steady clock. mark() closes the
/// step that began at the previous mark (or at construction), logs it at debug
/// level, and keeps it for summary().
class BundleTimeline {
  public:
    struct Step {
        std::string name;
        long long ms = 0;
        size_t bytes = 0;
    };

    using Clock = std::chrono::steady_clock;

    BundleTimeline() : start_(Clock::now()), last_(start_) {}

    void mark(const char* name, size_t bytes = 0) {
        const auto now = Clock::now();
        record(name, std::chrono::duration_cast<std::chrono::milliseconds>(now - last_).count(),
               bytes);
        last_ = now;
    }

    /// Records a step whose duration the caller measured.
    void record(const char* name, long long ms, size_t bytes = 0) {
        steps_.push_back({name, ms, bytes});
        if (bytes > 0) {
            spdlog::debug("[DebugBundle] {} {:.2f} MB in {} ms", name,
                          static_cast<double>(bytes) / 1e6, ms);
        } else {
            spdlog::debug("[DebugBundle] {} in {} ms", name, ms);
        }
    }

    const std::vector<Step>& steps() const {
        return steps_;
    }

    long long total_ms() const {
        return std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - start_).count();
    }

    /// "total 4210 ms; largest: klipper_log 3210 ms, moonraker_log 640 ms, ..."
    std::string summary(long long total) const {
        std::vector<Step> sorted = steps_;
        std::stable_sort(sorted.begin(), sorted.end(),
                         [](const Step& a, const Step& b) { return a.ms > b.ms; });
        std::string out = "total " + std::to_string(total) + " ms; largest:";
        const size_t n = std::min<size_t>(3, sorted.size());
        for (size_t i = 0; i < n; ++i) {
            out += (i ? ", " : " ") + sorted[i].name + " " + std::to_string(sorted[i].ms) + " ms";
        }
        return out;
    }

    void log_summary() const {
        spdlog::info("[DebugBundle] {}", summary(total_ms()));
    }

  private:
    Clock::time_point start_;
    Clock::time_point last_;
    std::vector<Step> steps_;
};

} // namespace helix
