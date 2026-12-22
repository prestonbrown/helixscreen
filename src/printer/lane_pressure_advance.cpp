// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#include "lane_pressure_advance.h"

#include "tool_state.h"

#include <lvgl/lvgl.h>
#include <spdlog/fmt/fmt.h>

#include <utility>

namespace helix::lane_pa {

std::string format_k(float k) {
    return fmt::format("{:.{}f}", k, kKDecimals);
}

std::optional<std::string> lane_k_extruder(int slot, int tool, const std::vector<ToolFeed>& tools) {
    // A slot fixed to one tool decides, whatever G-code number that tool answers to now.
    if (slot >= 0) {
        for (const ToolFeed& feed : tools) {
            if (feed.slot == slot) {
                return feed.extruder;
            }
        }
    }
    if (tool >= 0 && static_cast<size_t>(tool) < tools.size()) {
        return tools[static_cast<size_t>(tool)].extruder;
    }
    std::optional<std::string> only;
    for (const ToolFeed& feed : tools) {
        const std::string& extruder = feed.extruder;
        if (extruder.empty() || extruder == only) {
            continue;
        }
        if (only) {
            return std::nullopt;
        }
        only = extruder;
    }
    return only.value_or("extruder");
}

std::optional<std::string> lane_extruder_now(int slot, int tool) {
    std::vector<ToolFeed> tools;
    for (const ToolInfo& info : ToolState::instance().tools()) {
        // Only the first filament system's slots share the lane's numbering.
        tools.push_back(
            {info.backend_index == 0 ? info.backend_slot : -1, info.effective_heater()});
    }
    return lane_k_extruder(slot, tool, tools);
}

std::string lane_k_note(const std::optional<float>& lane_k, std::string_view source,
                        const std::optional<double>& nozzle_mm,
                        const std::optional<float>& filament_k) {
    if (lane_k) {
        if (source == "user") {
            return lv_tr("Set by hand");
        }
        if (nozzle_mm) {
            return fmt::format(fmt::runtime(lv_tr("From calibration, {} mm")),
                               fmt::format("{:.1f}", *nozzle_mm));
        }
        return lv_tr("From calibration");
    }
    if (filament_k && valid_k(*filament_k)) {
        return fmt::format(fmt::runtime(lv_tr("Spoolman filament: {} applies")),
                           format_k(*filament_k));
    }
    return lv_tr("Config default applies");
}

namespace {

/// A nozzle diameter as the size a person reads it: hundredths of a millimeter.
long hundredths(double mm) {
    return std::lround(mm * 100.0);
}

/// The lane's K when it applies on this nozzle, else the filament's.
std::pair<std::optional<float>, Source> choose_saved(const Inputs& in) {
    if (in.lane.has_value() && valid_k(in.lane->k) &&
        nozzle_matches(in.lane->nozzle_mm, in.nozzle_mm)) {
        return {in.lane->k, Source::Lane};
    }
    if (in.filament_k.has_value() && valid_k(*in.filament_k)) {
        return {in.filament_k, Source::Filament};
    }
    return {std::nullopt, Source::None};
}

} // namespace

bool nozzle_matches(std::optional<double> tuned_mm, std::optional<double> now_mm) {
    if (!tuned_mm.has_value() || !now_mm.has_value()) {
        return true;
    }
    return hundredths(*tuned_mm) == hundredths(*now_mm);
}

Decision decide_activation(const Inputs& in) {
    Decision out;
    if (in.printing) {
        out.skip = Skip::Printing;
        return out;
    }
    if (in.owned_elsewhere) {
        out.skip = Skip::OwnedElsewhere;
        return out;
    }
    if (in.nonlinear_model) {
        out.skip = Skip::NonlinearModel;
        return out;
    }
    const auto [k, source] = choose_saved(in);
    if (!k.has_value()) {
        out.skip = Skip::NothingSaved;
        return out;
    }
    out.k = k;
    out.source = source;
    if (in.live_k.has_value() && std::fabs(*in.live_k - *k) < kSameKTolerance) {
        out.skip = Skip::AlreadyApplied;
    }
    return out;
}

std::vector<TableRow> build_table(const std::vector<TableInput>& lanes, const JobFacts& job) {
    std::vector<TableRow> rows;
    if (job.sets_pressure_advance) {
        return rows;
    }
    for (const TableInput& lane : lanes) {
        if (lane.in.owned_elsewhere || lane.in.nonlinear_model) {
            continue;
        }
        auto [k, source] = choose_saved(lane.in);
        if (!k.has_value() && lane.material_k.has_value() && valid_k(*lane.material_k)) {
            k = lane.material_k;
            source = Source::Material;
        }
        if (!k.has_value() && lane.config_k.has_value() && valid_k(*lane.config_k)) {
            k = lane.config_k;
            source = Source::Config;
        }
        if (k.has_value()) {
            rows.push_back({lane.lane, lane.extruder, *k, source_name(source)});
        }
    }
    return rows;
}

std::string source_name(Source s) {
    switch (s) {
    case Source::Lane:
        return "lane";
    case Source::Filament:
        return "filament";
    case Source::Material:
        return "material";
    case Source::Config:
        return "config";
    case Source::None:
        break;
    }
    return "none";
}

} // namespace helix::lane_pa
