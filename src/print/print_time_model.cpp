// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "print_time_model.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <map>
#include <set>

namespace helix {

namespace {

/// A weight halves every this many jobs: slicer profiles and firmware change.
constexpr double kHalfLifeJobs = 15.0;
/// Reprints of one file the fit reads, so a part printed fifty times does not
/// stand for the whole printer.
constexpr int kMaxPerFile = 3;
/// Shorter jobs are tests and false starts.
constexpr double kMinPrintSeconds = 60.0;
/// Two jobs closer than this in slicer time say nothing about the slope.
constexpr double kMinEstimateGapSeconds = 300.0;
/// Weight of the belief that the slicer is right, in jobs.
constexpr double kPriorJobs = 1.0;
/// Distinct estimates needed before the slope gets its full weight.
constexpr double kFullSpreadEstimates = 8.0;
/// The offset shows in short prints and drowns in long ones, so a job counts
/// for it by one over its length, down to this one.
constexpr double kShortJobSeconds = 600.0;
constexpr double kMinScale = 0.75;
constexpr double kMaxScale = 1.35;

constexpr double kRoomC = 25.0;
/// Time constant of a bed cooling after a job.
constexpr double kBedCoolingSeconds = 1500.0;
/// Similar starts averaged, and how climb and age trade off in "similar".
constexpr size_t kSimilarStarts = 5;
constexpr double kClimbScaleC = 25.0;
constexpr double kAgeScaleJobs = 25.0;

/// More than this on the print clock is a pause or a mismatched job.
constexpr double kMaxPrepOnPrintClock = 300.0;

using Weighted = std::vector<std::pair<double, double>>; // value, weight

double weighted_median(Weighted v) {
    std::sort(v.begin(), v.end());
    double half = 0.0;
    for (const auto& [_, w] : v) {
        half += w;
    }
    half /= 2.0;
    double seen = 0.0;
    for (const auto& [value, w] : v) {
        seen += w;
        if (seen >= half) {
            return value;
        }
    }
    return v.empty() ? 0.0 : v.back().first;
}

/// Seconds of preparation that ran after the first extrusion, where this app
/// timed the same start Moonraker recorded.
double prep_on_print_clock(const std::vector<const PrintTimeModel::Job*>& jobs,
                           const std::vector<PrintTimeModel::TimedStart>& starts) {
    Weighted overlaps;
    for (const auto& s : starts) {
        for (const auto* j : jobs) {
            const auto at = static_cast<double>(s.ended_at);
            if (at < j->start_time || at > j->start_time + j->total_duration) {
                continue;
            }
            const double overlap = s.seconds - (j->total_duration - j->print_duration);
            if (std::abs(overlap) <= kMaxPrepOnPrintClock) {
                overlaps.emplace_back(std::max(0.0, overlap), 1.0);
            }
            break;
        }
    }
    return weighted_median(std::move(overlaps));
}

} // namespace

PrintTimeModel PrintTimeModel::fit(std::vector<Job> jobs, const std::vector<TimedStart>& starts) {
    std::sort(jobs.begin(), jobs.end(),
              [](const Job& a, const Job& b) { return a.start_time > b.start_time; });

    PrintTimeModel model;
    std::vector<const Job*> used; // newest first
    std::map<std::string, int> per_file;
    for (size_t i = 0; i < jobs.size() && used.size() < kMaxJobs; ++i) {
        const Job& j = jobs[i];
        if (!j.completed || j.print_duration < kMinPrintSeconds || j.slicer_estimate <= 0.0 ||
            j.total_duration < j.print_duration || ++per_file[j.filename] > kMaxPerFile) {
            continue;
        }
        used.push_back(&j);

        // History has no temperatures, so the bed is taken to have cooled
        // since the job before, finished or not.
        double bed_was = kRoomC;
        if (i + 1 < jobs.size()) {
            const Job& before = jobs[i + 1];
            const double ended =
                before.end_time > 0.0 ? before.end_time : before.start_time + before.total_duration;
            const double gap = std::max(0.0, j.start_time - ended);
            bed_was +=
                std::max(0.0, before.bed_target - kRoomC) * std::exp(-gap / kBedCoolingSeconds);
        }
        model.starts_.emplace_back(static_cast<float>(std::max(0.0, j.bed_target - bed_was)),
                                   static_cast<float>(j.total_duration - j.print_duration));
    }
    if (used.size() < kMinJobs) {
        return {};
    }

    std::vector<double> weight(used.size());
    double weight_sum = 0.0;
    std::set<long> estimates;
    for (size_t i = 0; i < used.size(); ++i) {
        weight[i] = std::exp2(-static_cast<double>(i) / kHalfLifeJobs);
        weight_sum += weight[i];
        estimates.insert(std::lround(used[i]->slicer_estimate / 60.0));
    }

    // Theil-Sen: the median slope over pairs of jobs, so a print that sat
    // paused or ran out of filament cannot tilt the line.
    Weighted slopes;
    for (size_t i = 0; i < used.size(); ++i) {
        for (size_t k = i + 1; k < used.size(); ++k) {
            const double gap = used[k]->slicer_estimate - used[i]->slicer_estimate;
            if (std::abs(gap) < kMinEstimateGapSeconds) {
                continue;
            }
            slopes.emplace_back((used[k]->print_duration - used[i]->print_duration) / gap,
                                weight[i] * weight[k] * std::abs(gap));
        }
    }
    if (!slopes.empty()) {
        const double evidence = weight_sum * std::min(1.0, static_cast<double>(estimates.size()) /
                                                               kFullSpreadEstimates);
        const double slope = weighted_median(std::move(slopes));
        model.scale_ = std::clamp(1.0 + (slope - 1.0) * evidence / (evidence + kPriorJobs),
                                  kMinScale, kMaxScale);
    }

    Weighted offsets;
    for (size_t i = 0; i < used.size(); ++i) {
        offsets.emplace_back(used[i]->print_duration - model.scale_ * used[i]->slicer_estimate,
                             weight[i] / std::max(used[i]->slicer_estimate, kShortJobSeconds));
    }
    model.offset_s_ = weighted_median(std::move(offsets)) - prep_on_print_clock(used, starts);
    return model;
}

int PrintTimeModel::print_seconds(int slicer_seconds) const {
    if (slicer_seconds <= 0) {
        return slicer_seconds;
    }
    // The offset comes from ordinary jobs; on a tiny one it may not eat more
    // than half of what the slicer says.
    const double fitted = scale_ * slicer_seconds + offset_s_;
    return static_cast<int>(std::lround(std::max(fitted, slicer_seconds / 2.0)));
}

std::optional<float> PrintTimeModel::start_seconds(std::optional<float> bed_climb) const {
    if (starts_.empty()) {
        return std::nullopt;
    }
    Weighted ranked; // distance, seconds
    for (size_t i = 0; i < starts_.size(); ++i) {
        const double climb_gap =
            bed_climb ? std::abs(static_cast<double>(starts_[i].first) - *bed_climb) : 0.0;
        ranked.emplace_back(climb_gap / kClimbScaleC + static_cast<double>(i) / kAgeScaleJobs,
                            starts_[i].second);
    }
    std::sort(ranked.begin(), ranked.end());
    if (bed_climb && ranked.size() > kSimilarStarts) {
        ranked.resize(kSimilarStarts);
    }
    Weighted seconds;
    for (const auto& [_, s] : ranked) {
        seconds.emplace_back(s, 1.0);
    }
    return static_cast<float>(weighted_median(std::move(seconds)));
}

} // namespace helix
