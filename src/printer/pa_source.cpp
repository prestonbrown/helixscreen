// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#include "pa_source.h"

#include <spdlog/fmt/fmt.h>

#include <cmath>
#include <lvgl.h>

namespace helix::pa_source {

namespace {

bool is_live(const std::optional<float>& k, float live) {
    return k.has_value() && std::fabs(*k - live) < kSameK;
}

} // namespace

Source classify(const Inputs& in) {
    if (in.printing && in.job_sets_pa == std::optional<bool>(true)) {
        return {Kind::PrintFile, {}};
    }
    if (is_live(in.lane_k, in.live_k)) {
        return {Kind::Lane, in.lane_label};
    }
    if (is_live(in.filament_k, in.live_k)) {
        return {Kind::Filament, {}};
    }
    if (is_live(in.material_k, in.live_k)) {
        return {Kind::Material, in.material};
    }
    if (is_live(in.config_k, in.live_k)) {
        return {Kind::Config, {}};
    }
    const bool others_known =
        in.config_k.has_value() && (!in.printing || in.job_sets_pa.has_value());
    return {others_known ? Kind::ByHand : Kind::Unknown, {}};
}

std::string source_label(const Source& source) {
    switch (source.kind) {
    case Kind::PrintFile:
        return lv_tr("From the print file");
    case Kind::Lane:
        return source.name.empty() ? std::string(lv_tr("From the lane"))
                                   : fmt::format(fmt::runtime(lv_tr("From {}")), source.name);
    case Kind::Filament:
        return lv_tr("From the filament");
    case Kind::Material:
        return source.name.empty() ? std::string(lv_tr("From the material"))
                                   : fmt::format(fmt::runtime(lv_tr("From {}")), source.name);
    case Kind::Config:
        return lv_tr("Printer default");
    case Kind::ByHand:
        return lv_tr("Set by hand");
    case Kind::Unknown:
        break;
    }
    return {};
}

} // namespace helix::pa_source
