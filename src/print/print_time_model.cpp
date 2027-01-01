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
/// With fewer jobs, one bad print is in too many of the pairs.
constexpr size_t kMinSlopeJobs = 8;
/// Two jobs closer than this in slicer time say nothing about the slope.
constexpr double kMinEstimateGapSeconds = 300.0;
/// Weight of the belief that the slicer is right, in jobs.
constexpr double kPriorJobs = 1.0;
/// Distinct estimates needed before the slope gets its full weight.
constexpr double kFullSpreadEstimates = 8.0;
/// The offset shows in short prints and drowns in long ones, so a job counts
/// for it by one over its length, down to this one.
constexpr double kShortJobSeconds = 600.0;
/// A job printed in less than this share of its sliced time did not run its
/// whole file, objects excluded or a resume partway; only its start counts.
constexpr double kMinRunShare = 0.5;
constexpr double kMinScale = 0.75;
constexpr double kMaxScale = 1.35;

constexpr double kRoomC = 25.0;
/// Time constant of a bed cooling after a job.
constexpr double kBedCoolingSeconds = 1500.0;
/// Similar starts averaged, and how climb and age trade off in "similar".
constexpr size_t kSimilarStarts = 5;
constexpr double kClimbScaleC = 25.0;
constexpr double kAgeScaleJobs = 25.0;

/// Longer than this from job start to first extrusion is a pause, such as a
/// manual filament swap, and says nothing about preparation.
constexpr double kMaxStartSeconds = 1200.0;
/// Distance of a past start whose bed climb is unknown.
constexpr double kUnknownClimbDistance = 2.0;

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
double prep_on_print_clock(const std::vector<PrintTimeModel::Job>& jobs,
                           const std::vector<PrintTimeModel::TimedStart>& starts) {
    Weighted overlaps;
    for (const auto& s : starts) {
        const auto at = static_cast<double>(s.ended_at);
        for (const auto& j : jobs) {
            if (at < j.start_time || at > j.start_time + j.total_duration) {
                continue;
            }
            // A block the app ran ahead of the job is in its timing only.
            const double in_job = std::min(static_cast<double>(s.seconds), at - j.start_time);
            const double overlap = in_job - (j.total_duration - j.print_duration);
            overlaps.emplace_back(std::clamp(overlap, 0.0, std::max(0.0, j.print_duration)), 1.0);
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
            j.total_duration < j.print_duration || per_file[j.filename] >= kMaxPerFile) {
            continue;
        }
        if (j.print_duration >= kMinRunShare * j.slicer_estimate) {
            used.push_back(&j);
            ++per_file[j.filename];
        }

        Start start;
        start.seconds = static_cast<float>(j.total_duration - j.print_duration);
        if (start.seconds > kMaxStartSeconds) {
            continue;
        }
        if (j.bed_target > 0.0) {
            // History has no temperatures, so the bed is taken to have cooled
            // since the job before, finished or not.
            double bed_was = kRoomC;
            if (i + 1 < jobs.size()) {
                const Job& before = jobs[i + 1];
                const double ended = before.end_time > 0.0
                                         ? before.end_time
                                         : before.start_time + before.total_duration;
                const double gap = std::max(0.0, j.start_time - ended);
                bed_was +=
                    std::max(0.0, before.bed_target - kRoomC) * std::exp(-gap / kBedCoolingSeconds);
            }
            start.bed_climb = static_cast<float>(std::max(0.0, j.bed_target - bed_was));
        }
        model.starts_.push_back(start);
    }
    if (used.size() < kMinJobs) {
        return model;
    }

    std::vector<double> weight(used.size());
    double weight_sum = 0.0;
    std::set<long> estimates;
    for (size_t i = 0; i < used.size(); ++i) {
        weight[i] = std::exp2(-static_cast<double>(i) / kHalfLifeJobs);
        weight_sum += weight[i];
        estimates.insert(std::lround(used[i]->slicer_estimate / 60.0));
        model.shortest_s_ = i == 0 ? used[i]->slicer_estimate
                                   : std::min(model.shortest_s_, used[i]->slicer_estimate);
    }

    // Theil-Sen: the median slope over pairs of jobs. Every pair counts alike
    // whatever its gap, or one long plate with half its objects excluded would
    // outweigh all the others.
    Weighted slopes;
    for (size_t i = 0; used.size() >= kMinSlopeJobs && i < used.size(); ++i) {
        for (size_t k = i + 1; k < used.size(); ++k) {
            const double gap = used[k]->slicer_estimate - used[i]->slicer_estimate;
            if (std::abs(gap) < kMinEstimateGapSeconds) {
                continue;
            }
            slopes.emplace_back((used[k]->print_duration - used[i]->print_duration) / gap,
                                weight[i] * weight[k]);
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
    model.offset_s_ = weighted_median(std::move(offsets));
    model.prep_on_print_clock_s_ = prep_on_print_clock(jobs, starts);
    return model;
}

int PrintTimeModel::print_seconds(int slicer_seconds) const {
    if (slicer_seconds <= 0) {
        return slicer_seconds;
    }
    // No job this short taught the model anything, so a fixed part learned on
    // longer ones is not taken at face value.
    const double learned_at = std::max<double>(slicer_seconds, shortest_s_);
    const double correction = (scale_ - 1.0) * learned_at + offset_s_ - prep_on_print_clock_s_;
    const double fitted = slicer_seconds + correction * (slicer_seconds / learned_at);
    return static_cast<int>(std::lround(std::max(fitted, slicer_seconds / 2.0)));
}

std::optional<float> PrintTimeModel::start_seconds(std::optional<float> bed_climb) const {
    if (starts_.empty()) {
        return std::nullopt;
    }
    Weighted ranked; // distance, seconds
    for (size_t i = 0; i < starts_.size(); ++i) {
        double distance = 0.0;
        if (bed_climb) {
            distance = starts_[i].bed_climb
                           ? std::abs(*starts_[i].bed_climb - *bed_climb) / kClimbScaleC
                           : kUnknownClimbDistance;
        }
        ranked.emplace_back(distance + static_cast<double>(i) / kAgeScaleJobs, starts_[i].seconds);
    }
    std::sort(ranked.begin(), ranked.end());
    if (bed_climb && ranked.size() > kSimilarStarts) {
        ranked.resize(kSimilarStarts);
    }
    Weighted seconds;
    for (const auto& [_, s] : ranked) {
        seconds.emplace_back(s, 1.0);
    }
    return static_cast<float>(weighted_median(std::move(seconds)) + prep_on_print_clock_s_);
}

} // namespace helix
