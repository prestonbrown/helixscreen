// SPDX-License-Identifier: GPL-3.0-or-later

#include "max_flow_test.h"

#include <spdlog/fmt/fmt.h>

#include <algorithm>
#include <cmath>

namespace helix::flow_test {

using tuning::Stroke;

namespace {

constexpr int kColumns = 4;
constexpr double kGapMm = 3.0;
/// Narrower or shorter than this, a gap is hard to tell from the patch's own edge.
constexpr double kMinPatchWidthMm = 20.0;
constexpr double kMinPatchLengthMm = 25.0;
constexpr double kMaxPatchWidthMm = 32.0;
constexpr double kMaxPatchLengthMm = 60.0;
constexpr double kLabelRoomMm = 16.0;
constexpr double kEdgeMm = 2.0;

constexpr double kTravelSpeedMmS = 150.0;
constexpr double kTravelZMm = 3.0;
/// Kept between a travel and the top of the labels.
constexpr double kTravelClearanceMm = 2.0;
constexpr double kRetractMm = tuning::kPrimeRetractMm;
/// Before each patch: the melt left from its number gets time to even out.
constexpr int kSettleMs = 2000;
/// Low enough that a first layer's line ends hold, on a printer of any speed.
/// A slow material gets shorter patches, so its slowest one ends in about this long.
constexpr double kSlowestPatchSeconds = 75.0;

constexpr double kTagSpeedMmS = 40.0;
/// Short: a tag takes only a few millimeters of filament, and more would grind them.
constexpr double kTagRetractMm = 0.5;
/// Wider lines leave none between two digits.
constexpr double kMaxTagLineMm = 0.9;
constexpr double kFlowTextMm = 10.0;
/// How wide the open digits of a tag are, and the plastic beside them. Line ends swell into a
/// gap from both sides: 1.2 mm closes on a 0.4 mm nozzle.
constexpr double kDigitGapMm = 2.2;
constexpr double kTagSideMm = 2.0;
constexpr double kDigitPitchMm = 9.0;
/// From a digit to a decimal point, which is narrow: a small bed's patch still fits "6.7".
constexpr double kPointPitchMm = 6.6;

/// How far a range goes below and above the limit it is set around.
constexpr double kBelowLimit = 1.2;
constexpr double kAboveStockLimit = 2.5;
constexpr double kAboveMeasuredLimit = 1.4;
constexpr double kAboveTopPatch = 1.5;
/// About where a hotend that is not built for high flow gives up, whatever the material.
constexpr double kStandardHotendTopMm3S = 30.0;

/// The tag's own lines: thinner than the patch's, so its digits have clean edges.
double tag_height_mm(const PrintParams& p) {
    return std::min(layer_height_mm(p), std::max(0.2, layer_height_mm(p) / 2.0));
}

double tag_line_mm(const PrintParams& p) {
    return std::min(p.nozzle_diameter_mm * 1.1, kMaxTagLineMm);
}

double tag_e_per_mm(const PrintParams& p) {
    return tuning::e_per_mm(tag_line_mm(p), tag_height_mm(p), p.filament_diameter_mm, p.flow_ratio);
}

double distance(const tuning::Point& at, const tuning::Point& a, const tuning::Point& b) {
    const double dx = b.first - a.first;
    const double dy = b.second - a.second;
    const double t = std::clamp(((at.first - a.first) * dx + (at.second - a.second) * dy) /
                                    std::max(dx * dx + dy * dy, 1e-9),
                                0.0, 1.0);
    return std::hypot(at.first - a.first - t * dx, at.second - a.second - t * dy);
}

/// The tag on the front edge of a patch, with the patch's flow left open in it: the plate shows
/// through where plastic of one color would hide a number. Its lines run into the patch, so both
/// come off the plate as one piece.
std::vector<Stroke> tag_strokes(const PrintParams& p, const Patch& patch) {
    const std::string flow = flow_text(patch.flow);
    const double line = tag_line_mm(p);
    const double middle = (patch.x_min + patch.x_max) / 2.0;
    const double bottom = patch.label_y_min + line / 2.0;
    const double seen_top = patch.y_min - line_width_mm(p) / 2.0;
    const double text_y = (patch.label_y_min + seen_top - kFlowTextMm) / 2.0;
    const double reach = (kDigitGapMm + line) / 2.0;
    const double char_w = kFlowTextMm * tuning::kCharWidth;
    // Each digit's middle is on a line, so a wide line still leaves every digit its shape.
    std::vector<double> centers{0.0};
    for (size_t i = 1; i < flow.size(); ++i) {
        const bool point = flow[i] == '.' || flow[i - 1] == '.';
        const double pitch = point ? kPointPitchMm : kDigitPitchMm;
        centers.push_back(centers.back() + std::ceil(pitch / line) * line);
    }
    const double text_w = centers.back();
    std::vector<Stroke> digits;
    std::vector<tuning::Point> bridges;
    for (size_t i = 0; i < flow.size(); ++i) {
        const double x = middle - text_w / 2.0 + centers[i] - char_w / 2.0;
        tuning::add_text(digits, {&flow[i], 1}, x, text_y, kFlowTextMm);
        const auto more = tuning::stencil_bridges(flow[i], x, text_y, kFlowTextMm);
        bridges.insert(bridges.end(), more.begin(), more.end());
    }

    const auto open = [&](const tuning::Point& at) {
        for (const auto& bridge : bridges) {
            if (std::abs(at.first - bridge.first) < line / 2.0 &&
                std::abs(at.second - bridge.second) <= reach) {
                return false;
            }
        }
        for (const Stroke& s : digits) {
            for (size_t i = 1; i < s.size(); ++i) {
                if (distance(at, s[i - 1], s[i]) < reach) {
                    return true;
                }
            }
        }
        return false;
    };

    const double beside = std::min((char_w + kDigitGapMm) / 2.0 + kTagSideMm,
                                   (patch.x_max - patch.x_min - text_w - line) / 2.0);
    const int columns = static_cast<int>(std::lround(text_w / line)) +
                        2 * std::max(1, static_cast<int>(std::floor(beside / line + 1e-6))) + 1;
    const int steps = static_cast<int>(std::lround((patch.y_min - bottom) / 0.1));
    const double step = (patch.y_min - bottom) / steps;
    std::vector<Stroke> out;
    for (int c = 0; c < columns; ++c) {
        const double x = middle + (c - (columns - 1) / 2.0) * line;
        const bool up = c % 2 == 0;
        // The line before ended beside where this one starts: one line with a turn.
        bool printing =
            !out.empty() && std::abs(out.back().back().second - (up ? bottom : patch.y_min)) < 1e-6;
        if (printing) {
            out.back().emplace_back(x, up ? bottom : patch.y_min);
        }
        tuning::Point last;
        for (int i = 0; i <= steps; ++i) {
            const tuning::Point at{x, up ? bottom + i * step : patch.y_min - i * step};
            if (open(at)) {
                if (printing) {
                    out.back().push_back(last);
                }
                printing = false;
            } else if (!printing) {
                out.push_back({at});
                printing = true;
            }
            last = at;
        }
        if (printing) {
            out.back().push_back(last);
        }
    }
    return out;
}

double travel_z_mm(const PrintParams& p) {
    return std::max(kTravelZMm, layer_height_mm(p) + kTravelClearanceMm);
}

double tag_speed_mm_s(const PrintParams& p) {
    return std::min(kTagSpeedMmS, p.safe_flow_mm3_s / (tag_line_mm(p) * tag_height_mm(p)));
}

int lines_across(const PrintParams& p, const Patch& patch) {
    return std::max(
        1, static_cast<int>(std::floor((patch.x_max - patch.x_min) / line_width_mm(p) + 1e-6)));
}

double e_per_mm(const PrintParams& p) {
    return tuning::e_per_mm(line_width_mm(p), layer_height_mm(p), p.filament_diameter_mm,
                            p.flow_ratio);
}

/// The length of the one line that fills @p patch from @p y0 to @p y1.
double fill_length(const PrintParams& p, const Patch& patch, double y0, double y1) {
    const int lines = lines_across(p, patch);
    return lines * (y1 - y0) + (lines - 1) * line_width_mm(p);
}

double rounded_flow(double mm3_s) {
    return mm3_s >= 10.0 ? std::round(mm3_s) : std::round(mm3_s * 10.0) / 10.0;
}

void add_flow(std::vector<double>& flows, double mm3_s) {
    const double flow = rounded_flow(mm3_s);
    if (flows.empty() || flow > flows.back() + 0.05) {
        flows.push_back(flow);
    }
}

} // namespace

Range range_around(double limit_mm3_s, bool measured) {
    double high = limit_mm3_s * kAboveMeasuredLimit;
    if (!measured) {
        high = std::max(high, std::min(limit_mm3_s * kAboveStockLimit, kStandardHotendTopMm3S));
    }
    return {rounded_flow(limit_mm3_s / kBelowLimit), rounded_flow(high)};
}

Range range_above(double top_mm3_s) {
    return {rounded_flow(top_mm3_s), rounded_flow(top_mm3_s * kAboveTopPatch)};
}

Range clamped(Range range, double ceiling_mm3_s) {
    range.low = std::clamp(range.low, 1.0, ceiling_mm3_s / kMinReach);
    range.high = std::clamp(range.high, range.low * kMinReach, ceiling_mm3_s);
    return range;
}

std::vector<double> flows_over(const Range& range) {
    std::vector<double> flows;
    for (int i = 0; i < kPatches; ++i) {
        add_flow(flows, range.low * std::pow(range.high / range.low,
                                             static_cast<double>(i) / (kPatches - 1)));
    }
    return flows.size() > 2 ? flows : std::vector<double>{};
}

std::string flow_text(double mm3_s) {
    const double tenths = std::round(mm3_s * 10.0);
    return std::fmod(tenths, 10.0) == 0.0 ? fmt::format("{:.0f}", tenths / 10.0)
                                          : fmt::format("{:.1f}", tenths / 10.0);
}

double layer_height_mm(const PrintParams& p) {
    return p.nozzle_diameter_mm;
}

double line_width_mm(const PrintParams& p) {
    return p.nozzle_diameter_mm * 2.25;
}

double speed_for(const PrintParams& p, double mm3_s) {
    const double r = p.filament_diameter_mm / 2.0;
    return mm3_s / (e_per_mm(p) * M_PI * r * r);
}

double flow_ceiling(const PrintParams& p, double max_velocity_mm_s) {
    const double accel =
        p.max_accel_mm_s2 > 0.0 ? std::min(kAccelMmS2, p.max_accel_mm_s2) : kAccelMmS2;
    // At least half of the shortest line at its full speed.
    double speed = std::sqrt(accel * kMinPatchLengthMm / 2.0);
    if (max_velocity_mm_s > 0.0) {
        speed = std::min(speed, max_velocity_mm_s);
    }
    return std::floor(speed / speed_for(p, 1.0));
}

std::optional<std::vector<Patch>> layout(const PrintParams& p, const std::vector<double>& flows) {
    if (flows.empty() || flows.size() > static_cast<size_t>(kPatches)) {
        return std::nullopt;
    }
    const int count = static_cast<int>(flows.size());
    const int rows = (count + kColumns - 1) / kColumns;
    const double front = p.area.y_min + tuning::kFrontRoomMm;
    const double room_x =
        (p.area.x_max - p.area.x_min - 2.0 * kEdgeMm - (kColumns - 1) * kGapMm) / kColumns;
    const double room_y =
        (p.area.y_max - kEdgeMm - front - (rows - 1) * kGapMm) / rows - kLabelRoomMm;
    if (room_x < kMinPatchWidthMm || room_y < kMinPatchLengthMm) {
        return std::nullopt;
    }
    const double w = line_width_mm(p);
    const double width = std::floor(std::min(room_x, kMaxPatchWidthMm) / w) * w;
    const double timed = kSlowestPatchSeconds * *std::min_element(flows.begin(), flows.end()) /
                         (width * layer_height_mm(p));
    const double length = std::min({room_y, kMaxPatchLengthMm, std::max(timed, kMinPatchLengthMm)});
    const double block_x = kColumns * width + (kColumns - 1) * kGapMm;
    const double block_y = rows * (length + kLabelRoomMm) + (rows - 1) * kGapMm;
    const double x0 = (p.area.x_min + p.area.x_max - block_x) / 2.0;
    const double y0 = (front + p.area.y_max - kEdgeMm - block_y) / 2.0;

    std::vector<Patch> patches;
    for (int i = 0; i < count; ++i) {
        const int row = rows - 1 - i / kColumns;
        Patch patch;
        patch.flow = flows[static_cast<size_t>(i)];
        patch.x_min = x0 + (i % kColumns) * (width + kGapMm);
        patch.x_max = patch.x_min + width;
        patch.label_y_min = y0 + row * (length + kLabelRoomMm + kGapMm);
        patch.y_min = patch.label_y_min + kLabelRoomMm;
        patch.y_max = patch.y_min + length;
        patches.push_back(patch);
    }
    return patches;
}

int estimate_print_seconds(const PrintParams& p, const std::vector<Patch>& patches) {
    double seconds = tuning::prime_seconds(p, p.filament_tool);
    for (const Patch& patch : patches) {
        seconds += kSettleMs / 1000.0 + 6.0;
        seconds += tuning::move_seconds(fill_length(p, patch, patch.y_min, patch.y_max),
                                        speed_for(p, patch.flow));
        for (const Stroke& s : tag_strokes(p, patch)) {
            seconds += tuning::stroke_length(s) / tag_speed_mm_s(p) + 0.1;
        }
    }
    return static_cast<int>(std::lround(seconds));
}

double filament_mm(const PrintParams& p, const std::vector<Patch>& patches) {
    double length = 0.0;
    for (const Patch& patch : patches) {
        length += fill_length(p, patch, patch.y_min, patch.y_max) * e_per_mm(p);
        for (const Stroke& s : tag_strokes(p, patch)) {
            length += tuning::stroke_length(s) * tag_e_per_mm(p);
        }
    }
    return length;
}

int first_patch_seconds(const PrintParams& p, const std::vector<Patch>& patches) {
    return patches.empty() ? 0 : estimate_print_seconds(p, {patches.front()});
}

std::string upload_filename() {
    return std::string(tuning::kMaxFlowTestFilePrefix) + ".gcode";
}

std::string generate_gcode(const PrintParams& p, const std::vector<Patch>& patches) {
    const double w = line_width_mm(p);
    const double h = layer_height_mm(p);
    const double epm = e_per_mm(p);
    const double tag_f = tag_speed_mm_s(p) * 60.0;
    const double tag_epm = tag_e_per_mm(p);
    const double travel_z = travel_z_mm(p);
    const double travel_f = kTravelSpeedMmS * 60.0;
    const int est = estimate_print_seconds(p, patches);

    auto opened = tuning::opening(p, {"Max Flow Test", est, 1, h, h, filament_mm(p, patches)});
    std::string out = std::move(opened.text);
    auto line = [&out](const std::string& s) {
        out += s;
        out += '\n';
    };
    bool retracted = opened.retracted;
    out += tuning::accel_line(p, kAccelMmS2);

    /// Retract, lift and go to (x, y); down(z) then puts the nozzle on the part, primed.
    auto travel = [&](double x, double y) {
        if (!retracted) {
            line(fmt::format("G1 E-{} F2100", kRetractMm));
            retracted = true;
        }
        line(fmt::format("G1 Z{:.3f} F600", travel_z));
        line(fmt::format("G1 X{:.3f} Y{:.3f} F{:.0f}", x, y, travel_f));
    };
    auto down = [&](double z) {
        line(fmt::format("G1 Z{:.3f} F600", z));
        line(fmt::format("G1 E{} F2100", kRetractMm));
        retracted = false;
    };
    auto fill = [&](const Patch& patch, double y0, double y1, double speed) {
        const double f = speed * 60.0;
        const int lines = lines_across(p, patch);
        for (int k = 0; k < lines; ++k) {
            if (k > 0) {
                line(fmt::format("G1 X{:.3f} E{:.5f} F{:.0f}", patch.x_min + w * (k + 0.5), w * epm,
                                 f));
            }
            line(fmt::format("G1 Y{:.3f} E{:.5f} F{:.0f}", k % 2 == 0 ? y1 : y0, (y1 - y0) * epm,
                             f));
        }
    };

    auto label = [&](const Patch& patch) {
        bool on_tag = false;
        for (const Stroke& s : tag_strokes(p, patch)) {
            if (on_tag) {
                // Across an open digit: melt drawn over it would close it again.
                line(fmt::format("G1 E-{} F2100", kTagRetractMm));
                line(fmt::format("G1 X{:.3f} Y{:.3f} F{:.0f}", s.front().first, s.front().second,
                                 travel_f));
                line(fmt::format("G1 E{} F2100", kTagRetractMm));
            } else {
                travel(s.front().first, s.front().second);
                down(tag_height_mm(p));
                on_tag = true;
            }
            for (size_t i = 1; i < s.size(); ++i) {
                const double length =
                    std::hypot(s[i].first - s[i - 1].first, s[i].second - s[i - 1].second);
                line(fmt::format("G1 X{:.3f} Y{:.3f} E{:.5f} F{:.0f}", s[i].first, s[i].second,
                                 length * tag_epm, tag_f));
            }
        }
    };

    for (size_t i = 0; i < patches.size(); ++i) {
        const Patch& patch = patches[i];
        line(fmt::format("; label {}/{}", i + 1, patches.size()));
        label(patch);
        line(fmt::format("; patch {}/{}: {} mm3/s", i + 1, patches.size(), flow_text(patch.flow)));
        travel(patch.x_min + w / 2.0, patch.y_min);
        line(fmt::format("G4 P{}", kSettleMs));
        down(h);
        fill(patch, patch.y_min, patch.y_max, speed_for(p, patch.flow));
    }

    out += tuning::closing(p, travel_z);
    return out;
}

} // namespace helix::flow_test
