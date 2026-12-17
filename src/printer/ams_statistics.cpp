// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// Kept off builds without statistics or the pause countdown.
#if HELIX_HAS_AMS_STATISTICS || HELIX_HAS_PAUSE_COUNTDOWN

#include "ams_statistics.h"

#include "format_utils.h"
#include "lvgl.h"
#include "translation_loader.h"

#include <spdlog/fmt/fmt.h>

#include <algorithm>
#include <cmath>

namespace helix {

#if HELIX_HAS_AMS_STATISTICS
LaneQualityGrade grade_lane_quality(std::optional<double> quality) {
    if (!quality || *quality < 0.0) {
        return LaneQualityGrade::Unknown;
    }
    struct Step {
        double at_least;
        LaneQualityGrade grade;
    };
    static constexpr Step kSteps[] = {
        {0.985, LaneQualityGrade::Perfect},  {0.965, LaneQualityGrade::Great},
        {0.950, LaneQualityGrade::Good},     {0.925, LaneQualityGrade::Marginal},
        {0.900, LaneQualityGrade::Degraded}, {0.850, LaneQualityGrade::Poor},
    };
    for (const Step& s : kSteps) {
        if (*quality >= s.at_least) {
            return s.grade;
        }
    }
    return LaneQualityGrade::Terrible;
}

const char* lane_quality_grade_name(LaneQualityGrade grade) {
    switch (grade) {
    case LaneQualityGrade::Unknown:
        return TR_NOOP("Not measured");
    case LaneQualityGrade::Perfect:
        return TR_NOOP("Perfect");
    case LaneQualityGrade::Great:
        return TR_NOOP("Great");
    case LaneQualityGrade::Good:
        return TR_NOOP("Good");
    case LaneQualityGrade::Marginal:
        return TR_NOOP("Marginal");
    case LaneQualityGrade::Degraded:
        return TR_NOOP("Degraded");
    case LaneQualityGrade::Poor:
        return TR_NOOP("Poor");
    case LaneQualityGrade::Terrible:
        return TR_NOOP("Terrible");
    }
    return "";
}

CounterState classify_counter(const MaintenanceCounter& counter) {
    if (!counter.limit) {
        return CounterState::NoLimit;
    }
    const bool over =
        counter.limit_exclusive ? counter.count > *counter.limit : counter.count >= *counter.limit;
    if (over) {
        return CounterState::Over;
    }
    if (counter.warn_from && counter.count >= *counter.warn_from) {
        return CounterState::Approaching;
    }
    return CounterState::Ok;
}

int counters_over_limit(const AmsStatistics& stats) {
    return static_cast<int>(
        std::count_if(stats.counters.begin(), stats.counters.end(),
                      [](const auto& c) { return classify_counter(c) == CounterState::Over; }));
}

std::vector<std::string> counters_newly_over(const AmsStatistics& before,
                                             const AmsStatistics& now) {
    std::vector<std::string> out;
    if (!before.available) {
        return out; // the first statistics seen show where things stand, not a crossing
    }
    for (const MaintenanceCounter& c : now.counters) {
        if (classify_counter(c) != CounterState::Over) {
            continue;
        }
        const auto was = std::find_if(before.counters.begin(), before.counters.end(),
                                      [&](const auto& b) { return b.id == c.id; });
        if (was == before.counters.end() || classify_counter(*was) != CounterState::Over) {
            out.push_back(c.id);
        }
    }
    return out;
}

#endif // HELIX_HAS_AMS_STATISTICS

#if HELIX_HAS_PAUSE_COUNTDOWN
std::optional<int> whole_seconds_left(std::optional<double> left) {
    if (!left) {
        return std::nullopt;
    }
    const int seconds = static_cast<int>(std::ceil(*left));
    if (seconds <= 0) {
        return std::nullopt;
    }
    return seconds;
}

std::string pause_countdown_text(const PauseCountdown& countdown) {
    if (countdown.heater_off_s) {
        return fmt::format(fmt::runtime(lv_tr("Heater off in {}")),
                           format::clock(*countdown.heater_off_s));
    }
    if (countdown.idle_timeout_s) {
        return fmt::format(fmt::runtime(lv_tr("Idle timeout in {}")),
                           format::clock(*countdown.idle_timeout_s));
    }
    return {};
}

#endif // HELIX_HAS_PAUSE_COUNTDOWN

} // namespace helix

#endif // HELIX_HAS_AMS_STATISTICS || HELIX_HAS_PAUSE_COUNTDOWN
