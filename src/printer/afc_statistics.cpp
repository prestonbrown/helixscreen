// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#if HELIX_HAS_AMS_STATISTICS // the whole file: kept off builds without statistics

#include "afc_statistics.h"

#include "json_utils.h"
#include "translation_loader.h"

#include <algorithm>
#include <cctype>

#include "hv/json.hpp"

namespace helix::afc {
namespace {

namespace ju = ::helix::json_util;

/// A blade counter's id: the extruder it belongs to, behind a fixed prefix.
constexpr const char* kBladePrefix = "blade:";
/// AFC's first extruder, whose counts sit under the names AFC first used.
constexpr const char* kFirstExtruder = "extruder";

struct ToolCounts {
    std::optional<int64_t> total;
    std::optional<int64_t> loads;
    std::optional<int64_t> unloads;
};

ToolCounts read_tool_counts(const nlohmann::json& group) {
    return {ju::read_field<int64_t>(group, "total"), ju::read_field<int64_t>(group, "tool_load"),
            ju::read_field<int64_t>(group, "tool_unload")};
}

void add(std::optional<int64_t>& sum, std::optional<int64_t> v) {
    if (v) {
        sum = sum.value_or(0) + *v;
    }
}

bool is_extruder_entry(const std::string& key, const nlohmann::json& value) {
    return key != "cut" && value.is_object() && ju::find_object(value, "cut") != nullptr;
}

MaintenanceCounter blade_counter(const std::string& extruder, const nlohmann::json& cut,
                                 int64_t threshold, bool scoped) {
    MaintenanceCounter c;
    c.id = kBladePrefix + extruder;
    c.label = TR_NOOP("Cutter blade cuts");
    if (scoped) {
        c.scope = extruder;
    }
    c.count = ju::read_field<int64_t>(cut, "cut_total_since_changed").value_or(0);
    if (threshold > 0) {
        c.limit = threshold;
        c.warn_from = std::max<int64_t>(0, threshold - 1000);
    }
    c.limit_exclusive = false; // AFC: the blade is due at the threshold itself
    c.resettable = !counter_reset_gcode(c.id).empty();
    return c;
}

} // namespace

std::string counter_reset_gcode(const std::string& id) {
    const std::string prefix = kBladePrefix;
    if (id.rfind(prefix, 0) != 0) {
        return {};
    }
    const std::string extruder = id.substr(prefix.size());
    const bool bare_word =
        !extruder.empty() && std::all_of(extruder.begin(), extruder.end(), [](unsigned char ch) {
            return std::isalnum(ch) || ch == '_' || ch == '-';
        });
    return bare_word ? "AFC_CHANGE_BLADE EXTRUDER=" + extruder : std::string();
}

void hold_pending_resets(AmsStatistics& stats, PendingResets& pending) {
    for (auto it = pending.begin(); it != pending.end();) {
        auto counter = std::find_if(stats.counters.begin(), stats.counters.end(),
                                    [&](const MaintenanceCounter& c) { return c.id == it->first; });
        if (counter != stats.counters.end() && counter->count >= it->second) {
            counter->count = 0;
            ++it;
        } else {
            it = pending.erase(it);
        }
    }
}

AmsStatistics read_statistics(const nlohmann::json& afc_stats, const StatisticsContext& context) {
    AmsStatistics out;
    if (!afc_stats.is_object() || afc_stats.empty()) {
        return out;
    }
    out.available = true;

    std::vector<std::string> extruders;
    for (const auto& [key, value] : afc_stats.items()) {
        if (is_extruder_entry(key, value)) {
            extruders.push_back(key);
        }
    }
    std::sort(extruders.begin(), extruders.end());
    const auto* legacy_cut = ju::find_object(afc_stats, "cut");
    const bool scoped = extruders.size() > 1;

    std::optional<int64_t> total, loads, unloads;
    for (const std::string& name : extruders) {
        const auto* entry = ju::find_object(afc_stats, name);
        const auto* cut_entry = entry ? ju::find_object(*entry, "cut") : nullptr;
        if (!cut_entry) {
            continue;
        }
        const nlohmann::json& cut = *cut_entry;
        out.counters.push_back(blade_counter(name, cut, context.cut_threshold, scoped));
        const auto* counts =
            name == kFirstExtruder ? ju::find_object(*entry, "change_count") : &cut;
        if (counts) {
            const ToolCounts tc = read_tool_counts(*counts);
            add(total, tc.total);
            add(loads, tc.loads);
            add(unloads, tc.unloads);
        }
    }
    if (extruders.empty()) {
        if (legacy_cut) {
            out.counters.push_back(
                blade_counter(kFirstExtruder, *legacy_cut, context.cut_threshold, false));
        }
        if (const auto* tc = ju::find_object(afc_stats, "toolchange_count")) {
            const ToolCounts c = read_tool_counts(*tc);
            total = c.total;
            loads = c.loads;
            unloads = c.unloads;
        }
    }
    out.total_swaps = total;
    out.total_loads = loads;
    out.total_unloads = unloads;

    if (const auto* errors = ju::find_object(afc_stats, "error_stats")) {
        out.swaps_since_incident = ju::read_field<int64_t>(*errors, "changes_without_error");
        out.load_errors = ju::read_field<int64_t>(*errors, "total_load_errors");
        out.unload_errors = ju::read_field<int64_t>(*errors, "total_unload_errors");
    }

    // new_average_calc 1: each time is a running total, averaged over its own count
    // when shown; otherwise AFC kept a running average.
    if (const auto* times = ju::find_object(afc_stats, "average_time")) {
        const bool summed = ju::read_field<int64_t>(*times, "new_average_calc").value_or(0) == 1;
        const auto average = [&](const char* key, std::optional<int64_t> n) {
            std::optional<double> v = ju::read_field<double>(*times, key);
            if (v && summed) {
                v = *v / static_cast<double>(std::max<int64_t>(1, n.value_or(1)));
            }
            return v && *v > 0.0 ? v : std::nullopt;
        };
        out.average_swap_seconds[static_cast<size_t>(SwapPhase::Load)] =
            average("tool_load", loads);
        out.average_swap_seconds[static_cast<size_t>(SwapPhase::Unload)] =
            average("tool_unload", unloads);
        out.average_swap_seconds[static_cast<size_t>(SwapPhase::Total)] =
            average("tool_change", total);
    }

    for (const auto& [name, index] : context.lanes) {
        const auto* lane = ju::find_object(afc_stats, name);
        if (!lane) {
            continue;
        }
        if (const auto n = ju::read_field<int64_t>(*lane, "load_count")) {
            LaneHealth h;
            h.lane = index;
            h.loads = n;
            out.lanes.push_back(h);
        }
    }
    std::sort(out.lanes.begin(), out.lanes.end(),
              [](const LaneHealth& a, const LaneHealth& b) { return a.lane < b.lane; });
    return out;
}

} // namespace helix::afc

#endif // HELIX_HAS_AMS_STATISTICS
