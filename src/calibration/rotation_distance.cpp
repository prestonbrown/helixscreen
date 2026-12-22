// SPDX-License-Identifier: GPL-3.0-or-later

#include "rotation_distance.h"

#include "core/text_io.h"
#include "gcode_response_lines.h"
#include "json_utils.h"

#include <spdlog/fmt/fmt.h>

#include <algorithm>
#include <cmath>

#include "hv/json.hpp"

namespace helix::rotation_distance {

namespace {

bool is_extruder_section(const std::string& name) {
    constexpr const char* kPrefix = "extruder";
    if (name.rfind(kPrefix, 0) != 0) {
        return false;
    }
    return std::all_of(name.begin() + 8, name.end(), [](char c) { return c >= '0' && c <= '9'; });
}

double percent_off(double value, double of) {
    return (value / of - 1.0) * 100.0;
}

double rounded(double distance) {
    return std::round(distance * 1000.0) / 1000.0;
}

} // namespace

std::vector<Drive> drives_from(const nlohmann::json& settings) {
    std::vector<Drive> out;
    if (!settings.is_object()) {
        return out;
    }
    for (const auto& [name, body] : settings.items()) {
        if (!is_extruder_section(name) || !body.is_object()) {
            continue;
        }
        const auto distance = json_util::read_field<double>(body, "rotation_distance");
        if (!distance || !(*distance > 0.0)) {
            continue;
        }
        Drive d;
        d.section = name;
        d.rotation_distance = *distance;
        if (const auto max = json_util::read_field<double>(body, "max_extrude_only_distance");
            max && *max > 0.0) {
            d.max_extrude_mm = *max;
        }
        if (const auto* gears = json_util::find_array(body, "gear_ratio")) {
            for (const auto& pair : *gears) {
                if (!pair.is_array() || pair.size() != 2 || !pair[0].is_number() ||
                    !pair[1].is_number() || !(pair[0].get<double>() > 0.0) ||
                    !(pair[1].get<double>() > 0.0)) {
                    continue;
                }
                const double driven = pair[0].get<double>();
                const double driving = pair[1].get<double>();
                d.gear_ratio *= driven / driving;
                d.gear_text +=
                    fmt::format("{}{:g}:{:g}", d.gear_text.empty() ? "" : ", ", driven, driving);
            }
        }
        out.push_back(std::move(d));
    }
    return out;
}

double extrude_length_for(double mark_mm, bool coarse) {
    if (mark_mm < kMinMarkMm) {
        return 0.0;
    }
    if (coarse) {
        return kCoarseLengthMm;
    }
    const double steps = std::floor(mark_mm / (kLengthStepMm * kFullMarkMm / kFullLengthMm));
    return std::clamp(steps * kLengthStepMm, kShortLengthMm, kFullLengthMm);
}

Result evaluate(const Drive& drive, double requested_mm, double mark_mm, double remaining_mm,
                bool coarse) {
    Result r;
    r.requested_mm = requested_mm;
    r.actual_mm = mark_mm - remaining_mm;
    if (!(requested_mm > 0.0) || r.actual_mm < requested_mm * kNoFeedPercent / 100.0) {
        r.verdict = Verdict::NoFeed;
        r.error_percent = requested_mm > 0.0 ? percent_off(r.actual_mm, requested_mm) : 0.0;
        return r;
    }
    const double ratio = r.actual_mm / requested_mm;
    r.error_percent = percent_off(r.actual_mm, requested_mm);
    r.rotation_distance = rounded(drive.rotation_distance * ratio);
    r.mm_per_motor_turn = drive.rotation_distance * ratio / drive.gear_ratio;
    const double off = std::fabs(r.error_percent);
    if (off > kTrimPercent) {
        r.verdict = Verdict::GearSuspect;
    } else if (coarse) {
        r.verdict = Verdict::Recheck;
    } else {
        r.verdict = off <= kAccuratePercent ? Verdict::Accurate : Verdict::Trim;
    }
    return r;
}

Result mark_gone(double requested_mm) {
    Result r;
    r.verdict = Verdict::MarkGone;
    r.requested_mm = requested_mm;
    return r;
}

const std::vector<KnownExtruder>& known_extruders() {
    // Each maker's or project's published Klipper block, or Klipper's own sample config.
    static const std::vector<KnownExtruder> kExtruders = {
        {"Clockwork 1 / BMG", 22.6789511, "50:17", 50.0 / 17.0},
        {"Clockwork 2", 22.6789511, "50:10", 5.0},
        {"Galileo 2", 47.088, "9:1", 9.0},
        {"Bondtech LGX", 8.0, "", 1.0},
        {"LGX Lite", 5.7, "", 1.0},
        {"LGX Lite PRO", 3.99, "", 1.0},
        {"Orbiter 2", 4.637, "", 1.0},
        {"Sherpa Mini / Micro", 22.67895, "50:8", 6.25},
        {"BIQU H2", 24.031, "7:1", 7.0},
        {"ProtoXtruder", 53.494165, "44:10, 37:17", (44.0 / 10.0) * (37.0 / 17.0)},
        {"Titan", 22.478, "66:22", 3.0},
        {"Creality Sprite", 26.359, "42:12", 3.5},
    };
    return kExtruders;
}

std::vector<GearMatch> gear_matches(const Drive& drive, const Result& result) {
    std::vector<GearMatch> out;
    if (result.verdict != Verdict::GearSuspect || !(result.mm_per_motor_turn > 0.0)) {
        return out;
    }
    std::vector<std::pair<double, const KnownExtruder*>> fits;
    for (const auto& k : known_extruders()) {
        const double off =
            std::fabs(percent_off(k.rotation_distance / k.gear_ratio, result.mm_per_motor_turn));
        const bool same_gearing = std::fabs(percent_off(k.gear_ratio, drive.gear_ratio)) < 1.0;
        if (off <= kGearMatchPercent && !same_gearing) {
            fits.emplace_back(off, &k);
        }
    }
    std::stable_sort(fits.begin(), fits.end(),
                     [](const auto& a, const auto& b) { return a.first < b.first; });
    for (const auto& [off, k] : fits) {
        if (out.size() == kMaxGearMatches) {
            break;
        }
        out.push_back({k->name, k->gear_text, rounded(result.mm_per_motor_turn * k->gear_ratio)});
    }
    return out;
}

std::string format_distance(double rotation_distance) {
    return fmt::format("{:.3f}", rotation_distance);
}

std::optional<double> parse_live_reply(const std::string& line, const std::string& extruder) {
    const std::string text(strip_respond_info_prefix(line));
    const std::string lead = "Extruder '" + extruder + "' rotation distance set to ";
    if (text.rfind(lead, 0) != 0) {
        return std::nullopt;
    }
    const auto value = text_io::parse_leading<double>(text.substr(lead.size()));
    return value && *value > 0.0 ? value : std::nullopt;
}

} // namespace helix::rotation_distance
