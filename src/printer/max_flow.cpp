// SPDX-License-Identifier: GPL-3.0-or-later

#include "max_flow.h"

#include "config.h"
#include "core/text_io.h"
#include "filament_catalog.h"
#include "filament_database.h"
#include "material_settings_manager.h"

#include <spdlog/fmt/fmt.h>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <cmath>
#include <string_view>

namespace helix::max_flow {

Limit material_limit(const MaterialInputs& m) {
    if (m.user > 0.0f)
        return {m.user, Source::User};
    if (m.product > 0.0f)
        return {m.product, Source::Product};
    if (m.type > 0.0f)
        return {m.type, Source::Type};
    if (m.family > 0.0f)
        return {m.family, Source::Family};
    return {};
}

Limit resolve(const MaterialInputs& m, float hotend_cap) {
    const Limit material = material_limit(m);
    if (hotend_cap > 0.0f && (!material.known() || hotend_cap < material.mm3_s))
        return {hotend_cap, Source::Hotend};
    return material;
}

float volumetric_flow(float speed_mm_s, float layer_height_mm, float line_width_mm) {
    return std::max(0.0f, speed_mm_s) * std::max(0.0f, layer_height_mm) *
           std::max(0.0f, line_width_mm);
}

float speed_for_flow(float limit_mm3_s, float layer_height_mm, float line_width_mm) {
    const float area = volumetric_flow(1.0f, layer_height_mm, line_width_mm);
    return area > 0.0f ? std::max(0.0f, limit_mm3_s) / area : 0.0f;
}

float whole_speed_for_flow(float limit_mm3_s, float layer_height_mm, float line_width_mm) {
    return std::floor(speed_for_flow(limit_mm3_s, layer_height_mm, line_width_mm) + 1e-3f);
}

float feed_speed_for_flow(float limit_mm3_s, float filament_diameter_mm) {
    const float area = filament::cross_section_mm2(std::max(0.0f, filament_diameter_mm));
    return area > 0.0f ? std::max(0.0f, limit_mm3_s) / area : 0.0f;
}

int hold_feed_rate_mm_min(int requested_mm_min, float limit_mm3_s, float filament_diameter_mm) {
    if (limit_mm3_s <= 0.0f)
        return requested_mm_min;
    const float area = filament::cross_section_mm2(std::max(0.0f, filament_diameter_mm));
    if (area <= 0.0f)
        return requested_mm_min;
    // Whole mm/min, rounded down; a rate within float error of a whole number is that number.
    const float most =
        std::floor(feed_speed_for_flow(limit_mm3_s, filament_diameter_mm) * 60.0f + 1e-3f);
    if (static_cast<float>(requested_mm_min) <= most)
        return requested_mm_min;
    return std::max(1, static_cast<int>(most));
}

std::optional<float> parse_field(std::string_view text) {
    const auto begin = text.find_first_not_of(" \t");
    if (begin == std::string_view::npos)
        return std::nullopt;
    text = text.substr(begin, text.find_last_not_of(" \t") - begin + 1);
    const auto v = text_io::parse_double(text);
    if (!v || !is_settable(*v))
        return 0.0f;
    return static_cast<float>(std::round(*v * 10.0) / 10.0);
}

std::string text_for_field(float mm3_s) {
    if (mm3_s <= 0.0f)
        return {};
    const float tenths = std::round(mm3_s * 10.0f);
    if (std::fmod(tenths, 10.0f) == 0.0f)
        return fmt::format("{:.0f}", tenths / 10.0f);
    return fmt::format("{:.1f}", tenths / 10.0f);
}

namespace {
/// U+00A0 in UTF-8: the text fonts carry Latin-1, and a label breaks nowhere in it.
constexpr const char* kNoBreakSpace = "\xC2\xA0";
} // namespace

std::string flow_label(float mm3_s) {
    return text_for_field(mm3_s) + kNoBreakSpace + "mm³/s";
}

std::string speed_label(float mm_s) {
    return fmt::format("{:.0f}", mm_s) + kNoBreakSpace + "mm/s";
}

namespace {

/// The first shipped type of @p group: the table lists each family's base
/// material first (PLA, PETG, ABS, PA, ...).
float family_flow(std::string_view group) {
    if (group.empty())
        return 0.0f;
    for (const auto& m : *filament::shipped_materials()) {
        if (group == m.compat_group)
            return m.max_flow_mm3_s;
    }
    return 0.0f;
}

std::string cap_key(const Config& config, int extruder_index) {
    return config.df() + "nozzle/max_flow_" + std::to_string(extruder_index);
}

} // namespace

MaterialInputs material_inputs(const std::string& material, const std::string& catalog_id) {
    MaterialInputs in;
    if (material.empty())
        return in;
    if (const auto* ovr =
            MaterialSettingsManager::instance().find_override_for_material(material)) {
        in.user = ovr->max_flow_mm3_s.value_or(0.0f);
    }
    in.product = printer::FilamentCatalog::product_max_flow(catalog_id, material);
    if (const auto shipped = filament::find_shipped_material(material)) {
        in.type = shipped->max_flow_mm3_s;
    }
    if (const auto merged = filament::find_material(material)) {
        in.family = family_flow(merged->compat_group);
    }
    return in;
}

float hotend_cap(int extruder_index) {
    const Config* config = Config::get_instance();
    if (!config || extruder_index < 0)
        return 0.0f;
    const double v = config->get<double>(cap_key(*config, extruder_index), 0.0);
    return v > 0.0 ? static_cast<float>(v) : 0.0f;
}

void set_hotend_cap(int extruder_index, float mm3_s) {
    Config* config = Config::get_instance();
    if (!config || extruder_index < 0)
        return;
    const float v = std::clamp(mm3_s, 0.0f, kMaxSettableMm3S);
    config->set<double>(cap_key(*config, extruder_index), v);
    config->save();
    spdlog::info("[MaxFlow] extruder {} cap {:.1f} mm³/s", extruder_index, v);
}

Limit limit_for(const std::string& material, const std::string& catalog_id, int extruder_index) {
    return resolve(material_inputs(material, catalog_id), hotend_cap(extruder_index));
}

} // namespace helix::max_flow
