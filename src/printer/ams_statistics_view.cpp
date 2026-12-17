// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ams_statistics_view.h"

#include "format_utils.h"
#include "lvgl.h"

#include <spdlog/fmt/fmt.h>

namespace helix {

std::string counter_label_text(const MaintenanceCounter& counter) {
    std::string out = lv_tr(counter.label.c_str());
    if (!counter.scope.empty()) {
        out += " (" + counter.scope + ")";
    }
    return out;
}

#if !defined(                                                                                      \
    HELIX_PLATFORM_ESP32) // the Statistics screen is kept off the K-Touch image for size (#1918)
namespace {

std::string count_text(int64_t n) {
    return std::to_string(n);
}

const char* phase_label(SwapPhase phase) {
    switch (phase) {
    case SwapPhase::PreUnload:
        return lv_tr("Before unload");
    case SwapPhase::FormTip:
        return lv_tr("Tip forming");
    case SwapPhase::Unload:
        return lv_tr("Unload");
    case SwapPhase::PostUnload:
        return lv_tr("After unload");
    case SwapPhase::PreLoad:
        return lv_tr("Before load");
    case SwapPhase::Load:
        return lv_tr("Load");
    case SwapPhase::Purge:
        return lv_tr("Purge");
    case SwapPhase::PostLoad:
        return lv_tr("After load");
    case SwapPhase::Total:
        return lv_tr("Total");
    }
    return "";
}

std::string seconds_text(double s) {
    return fmt::format("{:.1f} s", s);
}

} // namespace

std::vector<StatisticLine> statistics_summary_lines(const AmsStatistics& stats) {
    std::vector<StatisticLine> out;
    const auto add = [&out](const char* label, const std::optional<int64_t>& v) {
        if (v) {
            out.push_back({label, count_text(*v)});
        }
    };
    add(lv_tr("Swaps"), stats.total_swaps);
    add(lv_tr("Loads"), stats.total_loads);
    add(lv_tr("Unloads"), stats.total_unloads);
    add(lv_tr("Load errors"), stats.load_errors);
    add(lv_tr("Unload errors"), stats.unload_errors);
    add(lv_tr("Pauses"), stats.total_pauses);
    if (stats.paused_seconds) {
        out.push_back(
            {lv_tr("Time paused"), format::duration(static_cast<int>(*stats.paused_seconds))});
    }
    if (stats.swaps_since_incident) {
        std::string value = count_text(*stats.swaps_since_incident);
        if (stats.swaps_since_incident_record) {
            value += " " + fmt::format(fmt::runtime(lv_tr("(best {})")),
                                       *stats.swaps_since_incident_record);
        }
        out.push_back({lv_tr("Swaps since a problem"), std::move(value)});
    }
    return out;
}

std::vector<StatisticLine> swap_time_lines(const AmsStatistics& stats) {
    std::vector<StatisticLine> out;
    for (size_t i = 0; i < kSwapPhaseCount; ++i) {
        if (const auto& s = stats.average_swap_seconds[i]) {
            out.push_back({phase_label(static_cast<SwapPhase>(i)), seconds_text(*s)});
        }
    }
    return out;
}

std::string lane_health_text(const LaneHealth& lane) {
    std::vector<std::string> parts;
    const LaneQualityGrade grade = grade_lane_quality(lane.quality);
    if (grade != LaneQualityGrade::Unknown) {
        parts.emplace_back(lv_tr(lane_quality_grade_name(grade)));
    }
    if (lane.load_slip_pct) {
        parts.push_back(fmt::format(fmt::runtime(lv_tr("{:.1f}% slip")), *lane.load_slip_pct));
    }
    const int64_t failures = lane.load_failures.value_or(0) + lane.unload_failures.value_or(0);
    if (failures > 0) {
        parts.push_back(fmt::format(fmt::runtime(lv_tr("{} failed")), failures));
    }
    if (parts.empty() && lane.loads.value_or(0) > 0) {
        // A system that counts loads and measures nothing else.
        return fmt::format(fmt::runtime(lv_tr("{} loads")), *lane.loads);
    }
    if (parts.empty()) {
        return lv_tr(lane_quality_grade_name(LaneQualityGrade::Unknown));
    }
    std::string out = parts.front();
    for (size_t i = 1; i < parts.size(); ++i) {
        out += " \xc2\xb7 " + parts[i];
    }
    return out;
}

std::string counter_value_text(const MaintenanceCounter& counter) {
    if (counter.limit) {
        return fmt::format("{} / {}", counter.count, *counter.limit);
    }
    return count_text(counter.count);
}

const char* counter_pill_variant(CounterState state) {
    switch (state) {
    case CounterState::Over:
        return "danger";
    case CounterState::Approaching:
        return "warning";
    case CounterState::NoLimit:
    case CounterState::Ok:
        break;
    }
    return "muted";
}
#endif // !HELIX_PLATFORM_ESP32

std::string counters_over_text(int over) {
    if (over <= 0) {
        return {};
    }
    return fmt::format(fmt::runtime(lv_tr("{} over limit")), over);
}

std::string counter_over_message(const MaintenanceCounter& counter) {
    std::string out = fmt::format(fmt::runtime(lv_tr("{} is over its service limit")),
                                  counter_label_text(counter));
    if (!counter.warning.empty()) {
        out += ": " + counter.warning;
    }
    return out;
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

} // namespace helix
