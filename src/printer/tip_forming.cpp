// SPDX-License-Identifier: GPL-3.0-or-later
#include "tip_forming.h"

#include "json_utils.h"

#include <spdlog/fmt/fmt.h>

#include <algorithm>
#include <cmath>

#include "hv/json.hpp"

namespace helix::tip {

namespace {

/// Every float value, in the order the firmware lists them, with its config key.
struct FloatField {
    const char* key;
    float TipFormValues::*member;
};

// clang-format off
constexpr FloatField kFloatFields[] = {
    {"ramming_volume",        &TipFormValues::ramming_volume},
    {"toolchange_temp",       &TipFormValues::toolchange_temp},
    {"unloading_speed_start", &TipFormValues::unloading_speed_start},
    {"unloading_speed",       &TipFormValues::unloading_speed},
    {"cooling_tube_position", &TipFormValues::cooling_tube_position},
    {"cooling_tube_length",   &TipFormValues::cooling_tube_length},
    {"initial_cooling_speed", &TipFormValues::initial_cooling_speed},
    {"final_cooling_speed",   &TipFormValues::final_cooling_speed},
    {"skinnydip_distance",    &TipFormValues::skinnydip_distance},
    {"dip_insertion_speed",   &TipFormValues::dip_insertion_speed},
    {"dip_extraction_speed",  &TipFormValues::dip_extraction_speed},
    {"melt_zone_pause",       &TipFormValues::melt_zone_pause},
    {"cooling_zone_pause",    &TipFormValues::cooling_zone_pause},
};
// clang-format on

constexpr const char* kCoolingMovesKey = "cooling_moves";
constexpr const char* kSkinnydipKey = "use_skinnydip";

/// Values closer than this are the same value: the config keeps a few decimals.
constexpr float kSameEpsilon = 0.0005f;

bool same_setting(float a, float b) {
    return std::fabs(a - b) < kSameEpsilon;
}

std::string number_text(float v) {
    return fmt::format("{:g}", v);
}

std::string upper_key(const char* key) {
    std::string out(key);
    std::transform(out.begin(), out.end(), out.begin(),
                   [](unsigned char c) { return static_cast<char>(std::toupper(c)); });
    return out;
}

// The pull skinny dip pushes back down from the top of the cooling span: far enough
// to reach this far past the heater block's top into the melt zone.
constexpr float kDipPastBlockTopMm = 2.0f;
constexpr float kDipInsertionSpeed = 30.0f;
constexpr float kDipExtractionSpeed = 70.0f;
constexpr float kRammingStep = 5.0f;
constexpr float kPositionStepMm = 2.0f;
constexpr int kCoolingMovesStep = 2;
constexpr int kToolchangeStepC = 5;
/// The first cool-down a blob asks for when none is set.
constexpr int kFirstToolchangeDropC = 10;

// suggest(): the cooling stroke takes this share of the heatsink.
constexpr float kStrokeShareOfHeatsink = 0.65f;

} // namespace

bool same_values(const TipFormValues& a, const TipFormValues& b) {
    for (const auto& f : kFloatFields) {
        if (!same_setting(a.*(f.member), b.*(f.member))) {
            return false;
        }
    }
    return a.cooling_moves == b.cooling_moves && a.use_skinnydip == b.use_skinnydip;
}

const std::vector<HotendProfile>& hotend_profiles() {
    // Measured on a V0 Mini Stealthburner: block top 24.5 mm under the heatsink top,
    // a 19 mm heatsink over a 6 mm neck, the nozzle tip about 21 mm under the block top.
    static const std::vector<HotendProfile> kProfiles = {
        {"tz_v6_2", "TZ V6 2.0", {21.0f, 24.5f, 19.0f}},
    };
    return kProfiles;
}

std::optional<HotendProfile> find_hotend_profile(std::string_view id) {
    for (const auto& p : hotend_profiles()) {
        if (id == p.id) {
            return p;
        }
    }
    return std::nullopt;
}

std::optional<HotendZones> hotend_zones(const HotendGeometry& g) {
    if (g.nozzle_to_block_top_mm <= 0.0f || g.block_top_to_sink_top_mm <= 0.0f ||
        g.heatsink_mm <= 0.0f || g.heatsink_mm > g.block_top_to_sink_top_mm) {
        return std::nullopt;
    }
    HotendZones z;
    z.block_top_mm = g.nozzle_to_block_top_mm;
    z.sink_top_mm = g.nozzle_to_block_top_mm + g.block_top_to_sink_top_mm;
    z.sink_bottom_mm = z.sink_top_mm - g.heatsink_mm;
    return z;
}

CoolingSpan cooling_span(const TipFormValues& v) {
    return {v.cooling_tube_position, v.cooling_tube_position + v.cooling_tube_length};
}

TipFormValues suggest(const HotendZones& zones, int print_temp_c, const TipFormValues& current) {
    TipFormValues v = current;
    const float heatsink = zones.sink_top_mm - zones.sink_bottom_mm;
    v.cooling_tube_position = std::ceil(zones.sink_bottom_mm);
    const float room = std::max(0.0f, std::floor(zones.sink_top_mm - v.cooling_tube_position));
    v.cooling_tube_length = std::min(std::round(kStrokeShareOfHeatsink * heatsink), room);
    v.toolchange_temp = print_temp_c > kToolchangeDropC
                            ? static_cast<float>(print_temp_c - kToolchangeDropC)
                            : 0.0f;
    v.ramming_volume = 0.0f;
    v.unloading_speed_start = 80.0f;
    v.unloading_speed = 40.0f;
    v.cooling_moves = 8;
    return v;
}

bool tip_shape_valid(int value) {
    return value >= static_cast<int>(TipShape::CleanTaper) &&
           value <= static_cast<int>(TipShape::Blob);
}

TipAdjustment adjust(const TipFormValues& v, TipShape shape, const HotendZones& zones,
                     int print_temp_c, int min_temp_c) {
    TipAdjustment r;
    r.next = v;
    auto change = [&r](TipKey key, float from, float to) { r.changes.push_back({key, from, to}); };

    switch (shape) {
    case TipShape::CleanTaper:
        break;
    case TipShape::LongHair:
        // The hair is pulled out at the print temperature, before any cool-down, so a
        // dip back into the melt zone is what burns it off.
        if (v.use_skinnydip) {
            r.at_limit = true;
            break;
        }
        r.next.use_skinnydip = true;
        r.next.skinnydip_distance =
            std::round(cooling_span(v).high_mm - zones.block_top_mm + kDipPastBlockTopMm);
        r.next.dip_insertion_speed = kDipInsertionSpeed;
        r.next.dip_extraction_speed = kDipExtractionSpeed;
        change(TipKey::UseSkinnydip, 0.0f, 1.0f);
        change(TipKey::SkinnydipDistance, v.skinnydip_distance, r.next.skinnydip_distance);
        break;
    case TipShape::FatRibbed:
        if (v.ramming_volume > 0.0f) {
            r.next.ramming_volume = std::max(0.0f, v.ramming_volume - kRammingStep);
            change(TipKey::RammingVolume, v.ramming_volume, r.next.ramming_volume);
        } else if (v.cooling_tube_position + kPositionStepMm + v.cooling_tube_length <=
                   zones.sink_top_mm) {
            r.next.cooling_tube_position = v.cooling_tube_position + kPositionStepMm;
            change(TipKey::CoolingTubePosition, v.cooling_tube_position,
                   r.next.cooling_tube_position);
        } else {
            r.at_limit = true;
        }
        break;
    case TipShape::Blob: {
        if (v.cooling_moves < kMaxCoolingMoves) {
            r.next.cooling_moves = std::min(v.cooling_moves + kCoolingMovesStep, kMaxCoolingMoves);
            change(TipKey::CoolingMoves, static_cast<float>(v.cooling_moves),
                   static_cast<float>(r.next.cooling_moves));
        }
        const int wanted =
            v.toolchange_temp <= 0.0f
                ? print_temp_c - kFirstToolchangeDropC
                : static_cast<int>(std::lround(v.toolchange_temp)) - kToolchangeStepC;
        const int temp = std::max(wanted, min_temp_c);
        if (v.toolchange_temp <= 0.0f || static_cast<float>(temp) < v.toolchange_temp) {
            r.next.toolchange_temp = static_cast<float>(temp);
            change(TipKey::ToolchangeTemp, v.toolchange_temp, r.next.toolchange_temp);
        }
        r.at_limit = r.changes.empty();
        break;
    }
    }
    return r;
}

std::string set_command(const TipFormValues& v) {
    std::string out = "SET_TIP_FORMING";
    for (const auto& f : kFloatFields) {
        out += fmt::format(" {}={}", upper_key(f.key), number_text(v.*(f.member)));
    }
    out += fmt::format(" {}={}", upper_key(kCoolingMovesKey), v.cooling_moves);
    out += fmt::format(" {}={}", upper_key(kSkinnydipKey), v.use_skinnydip ? "true" : "false");
    return out;
}

std::vector<std::pair<std::string, std::string>> config_lines(const TipFormValues& v,
                                                              const TipFormValues& loaded) {
    std::vector<std::pair<std::string, std::string>> out;
    for (const auto& f : kFloatFields) {
        if (!same_setting(v.*(f.member), loaded.*(f.member))) {
            out.emplace_back(f.key, number_text(v.*(f.member)));
        }
    }
    if (v.cooling_moves != loaded.cooling_moves) {
        out.emplace_back(kCoolingMovesKey, std::to_string(v.cooling_moves));
    }
    if (v.use_skinnydip != loaded.use_skinnydip) {
        out.emplace_back(kSkinnydipKey, v.use_skinnydip ? "True" : "False");
    }
    return out;
}

std::string config_text(const TipFormValues& v, std::string_view key) {
    for (const auto& f : kFloatFields) {
        if (key == f.key) {
            return number_text(v.*(f.member));
        }
    }
    if (key == kCoolingMovesKey) {
        return std::to_string(v.cooling_moves);
    }
    if (key == kSkinnydipKey) {
        return v.use_skinnydip ? "True" : "False";
    }
    return {};
}

TipFormValues values_from_settings(const nlohmann::json& section) {
    TipFormValues v;
    if (!section.is_object()) {
        return v;
    }
    for (const auto& f : kFloatFields) {
        v.*(f.member) = json_util::safe_float(section, f.key, v.*(f.member));
    }
    v.cooling_moves = json_util::safe_int(section, kCoolingMovesKey, v.cooling_moves);
    v.use_skinnydip = json_util::safe_bool(section, kSkinnydipKey, v.use_skinnydip);
    return v;
}

} // namespace helix::tip
