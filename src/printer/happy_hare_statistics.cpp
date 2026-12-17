// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#if HELIX_HAS_AMS_STATISTICS // the whole file: kept off builds without statistics

#include "happy_hare_statistics.h"

#include "json_utils.h"
#include "translation_loader.h"

#include <algorithm>
#include <cctype>
#include <cmath>

#include "hv/json.hpp"

namespace helix::happy_hare {
namespace {

namespace ju = ::helix::json_util;

std::optional<int64_t> read_count(const nlohmann::json& obj, const char* key) {
    const auto v = ju::read_field<double>(obj, key);
    if (!v || !std::isfinite(*v)) {
        return std::nullopt;
    }
    return static_cast<int64_t>(std::llround(*v));
}

/// Happy Hare's swap phases, the keys of mmu_statistics_swaps, in SwapPhase order.
constexpr const char* kPhaseKeys[kSwapPhaseCount] = {
    "pre_unload", "form_tip", "unload",    "post_unload", "pre_load",
    "load",       "purge",    "post_load", "total",
};

/// The counters Happy Hare's own macros keep, by name; any other reads from its
/// id, "blade_wear" as "Blade wear". Untranslated: the screen translates it.
std::string counter_label(const std::string& id) {
    static constexpr std::pair<const char*, const char*> kBuiltIn[] = {
        {"cutter_blade", TR_NOOP("Cutter blade cuts")},
        {"servo_down", TR_NOOP("Servo down moves")},
        {"mmu_restarts", TR_NOOP("MMU restarts")},
    };
    for (const auto& [key, label] : kBuiltIn) {
        if (id == key) {
            return label;
        }
    }
    std::string out = id;
    std::replace(out.begin(), out.end(), '_', ' ');
    if (!out.empty()) {
        out[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(out[0])));
    }
    return out;
}

void read_swaps(const nlohmann::json& swaps, AmsStatistics& out) {
    out.total_swaps = read_count(swaps, "total_swaps");
    out.total_pauses = read_count(swaps, "total_pauses");
    out.swaps_since_incident = read_count(swaps, "swaps_since_pause");
    out.swaps_since_incident_record = read_count(swaps, "swaps_since_pause_record");
    out.paused_seconds = ju::read_field<double>(swaps, "pause");
    // The console's average row: a phase's lifetime total over every swap.
    const double swaps_n = static_cast<double>(std::max<int64_t>(1, out.total_swaps.value_or(1)));
    for (size_t p = 0; p < kSwapPhaseCount; ++p) {
        if (const auto total = ju::read_field<double>(swaps, kPhaseKeys[p])) {
            out.average_swap_seconds[p] = *total / swaps_n;
        }
    }
}

void read_counters(const nlohmann::json& counters, AmsStatistics& out) {
    for (const auto& [id, metric] : counters.items()) {
        if (!metric.is_object()) {
            continue;
        }
        MaintenanceCounter c;
        c.id = id;
        c.label = counter_label(id);
        c.count = read_count(metric, "count").value_or(0);
        if (const auto limit = read_count(metric, "limit"); limit && *limit >= 0) {
            c.limit = *limit;
        }
        c.limit_exclusive = true; // MMU_STATS: "above limit" is count > limit
        c.warning = ju::read_field<std::string>(metric, "warning").value_or("");
        c.pauses_print = ju::read_field<bool>(metric, "pause").value_or(false) ||
                         read_count(metric, "pause").value_or(0) != 0;
        c.resettable = !counter_reset_gcode(id).empty();
        out.counters.push_back(std::move(c));
    }
}

std::optional<double> slip_pct(const nlohmann::json& g, const char* delta, const char* dist) {
    const auto d = ju::read_field<double>(g, delta);
    const auto n = ju::read_field<double>(g, dist);
    if (!d || !n || *n == 0.0) {
        return std::nullopt;
    }
    return *d / *n * 100.0;
}

LaneHealth read_gate(const nlohmann::json& g, int lane, std::optional<bool> has_encoder) {
    LaneHealth h;
    h.lane = lane;
    h.loads = read_count(g, "loads");
    h.unloads = read_count(g, "unloads");
    h.load_failures = read_count(g, "load_failures");
    h.unload_failures = read_count(g, "unload_failures");
    h.pauses = read_count(g, "pauses");
    if (const auto q = ju::read_field<double>(g, "quality"); q && *q >= 0.0) {
        h.quality = std::min(1.0, *q);
    }
    // Slippage is an encoder's reading; a unit that does not say whether it has
    // one has one when it measured a quality.
    if (has_encoder.value_or(h.quality.has_value())) {
        h.load_slip_pct = slip_pct(g, "load_delta", "load_distance");
        h.unload_slip_pct = slip_pct(g, "unload_delta", "unload_distance");
    }
    return h;
}

void read_gates(const nlohmann::json& variables, const std::vector<MachineUnit>& units,
                AmsStatistics& out) {
    int next_first = 0;
    for (const MachineUnit& unit : units) {
        const int first = unit.first_gate >= 0 ? unit.first_gate : next_first;
        next_first = first + unit.num_gates;
        // SaveVariableManager.namespace(): "mmu_" becomes "mmu_<unit>_".
        const std::string prefix = unit.name.empty() ? std::string("mmu_statistics_gate_")
                                                     : "mmu_" + unit.name + "_statistics_gate_";
        for (int g = 0; g < unit.num_gates; ++g) {
            const auto* entry = ju::find_object(variables, prefix + std::to_string(g));
            if (entry) {
                out.lanes.push_back(read_gate(*entry, first + g, unit.has_encoder));
            }
        }
    }
}

} // namespace

std::string counter_reset_gcode(const std::string& id) {
    const bool bare_word = !id.empty() && std::all_of(id.begin(), id.end(), [](unsigned char ch) {
        return std::isalnum(ch) || ch == '_' || ch == '-';
    });
    return bare_word ? "MMU_STATS COUNTER=" + id + " RESET=1" : std::string();
}

AmsStatistics read_statistics(const nlohmann::json& variables,
                              const std::vector<MachineUnit>& units) {
    AmsStatistics out;
    if (const auto* swaps = ju::find_object(variables, "mmu_statistics_swaps")) {
        out.available = true;
        read_swaps(*swaps, out);
    }
    if (const auto* counters = ju::find_object(variables, "mmu_statistics_counters")) {
        out.available = true;
        read_counters(*counters, out);
    }
    read_gates(variables, units, out);
    out.available = out.available || !out.lanes.empty();
    return out;
}

} // namespace helix::happy_hare

#endif // HELIX_HAS_AMS_STATISTICS
