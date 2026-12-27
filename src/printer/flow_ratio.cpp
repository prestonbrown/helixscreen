// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "flow_ratio.h"

#include "config.h"
#include "core/text_io.h"
#include "filament_catalog.h"
#include "filament_database.h"

#include <spdlog/fmt/fmt.h>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <string_view>

namespace helix::flow_ratio {

namespace {

bool usable(double ratio) {
    return ratio >= kMin && ratio <= kMax;
}

/// The first shipped type of @p group: the table lists each family's base material first.
double family_ratio(std::string_view group) {
    if (group.empty()) {
        return 0.0;
    }
    for (const auto& m : *filament::shipped_materials()) {
        if (group == m.compat_group) {
            return m.flow_ratio;
        }
    }
    return 0.0;
}

std::string key_for(const Config& config, const std::string& material) {
    // Every spelling of a material shares one value, and so do ABS and ASA: they are one
    // button wherever a test print offers presets.
    const auto row = filament::find_material(material);
    std::string name = row ? row->name : material;
    if (text_io::equals_ignore_case(name, "ASA")) {
        name = "ABS";
    }
    // '/' and '~' mean something in a config path.
    std::transform(name.begin(), name.end(), name.begin(), [](unsigned char c) {
        return c == '/' || c == '~' ? '_' : static_cast<char>(std::toupper(c));
    });
    return config.df() + "test_print/flow_ratio/" + name;
}

double hundredths(double ratio) {
    return std::round(ratio * 100.0) / 100.0;
}

} // namespace

double default_for(const std::string& material, const std::string& catalog_id) {
    if (material.empty()) {
        return kDefault;
    }
    if (const double product = printer::FilamentCatalog::product_flow_ratio(catalog_id, material);
        usable(product)) {
        return product;
    }
    const auto row = filament::find_material(material);
    if (row && usable(row->flow_ratio)) {
        return row->flow_ratio;
    }
    const double family = row ? family_ratio(row->compat_group) : 0.0;
    return usable(family) ? family : kDefault;
}

double ratio_for(const std::string& material, const std::string& catalog_id) {
    const Config* config = Config::get_instance();
    if (config && !material.empty()) {
        const double own = config->get<double>(key_for(*config, material), 0.0);
        if (usable(own)) {
            return own;
        }
    }
    return default_for(material, catalog_id);
}

void step(const std::string& material, const std::string& catalog_id, int steps) {
    Config* config = Config::get_instance();
    if (!config || material.empty()) {
        return;
    }
    const double wanted =
        std::clamp(hundredths(ratio_for(material, catalog_id)) + steps * kStep, kMin, kMax);
    const double rounded = hundredths(wanted);
    const bool is_default = rounded == hundredths(default_for(material, catalog_id));
    config->set<double>(key_for(*config, material), is_default ? 0.0 : rounded);
    config->save();
    spdlog::info("[FlowRatio] {} prints at {:.2f}{}", material, rounded,
                 is_default ? " (default)" : "");
}

std::string ratio_text(double ratio) {
    return fmt::format("{:.2f}", ratio);
}

} // namespace helix::flow_ratio
