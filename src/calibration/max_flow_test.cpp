// SPDX-License-Identifier: GPL-3.0-or-later

#include "max_flow_test.h"

#include <spdlog/fmt/fmt.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <string_view>
#include <utility>

namespace helix::flow_test {

namespace {

constexpr int kColumns = 4;
constexpr double kGapMm = 3.0;
/// Narrower or shorter than this, a gap is hard to tell from the patch's own edge.
constexpr double kMinPatchWidthMm = 20.0;
constexpr double kMinPatchLengthMm = 25.0;
constexpr double kMaxPatchWidthMm = 32.0;
constexpr double kMaxPatchLengthMm = 60.0;
constexpr double kTabMm = 12.0;
/// What the prime line takes of the front edge (tuning::prime_line_lines()).
constexpr double kPrimeRoomMm = 9.0;
/// Kept clear along the front when the start macro purges: many draw a line there.
constexpr double kMacroPurgeRoomMm = 6.0;
constexpr double kEdgeMm = 2.0;

constexpr double kTravelSpeedMmS = 150.0;
constexpr double kTravelZMm = 3.0;
constexpr double kRetractMm = tuning::kPrimeRetractMm;
/// Before each patch: the melt left from the patch before it gets time to even out.
constexpr int kSettleMs = 10000;
/// Low enough that a first layer's line ends hold, on a printer of any speed.
/// A slow material gets shorter patches, so its slowest one ends in about this long.
constexpr double kSlowestPatchSeconds = 75.0;

constexpr double kLabelSpeedMmS = 20.0;
constexpr double kFlowTextMm = 6.0;
/// One layer of thin lines is hard to read on the same color.
constexpr int kLabelLayers = 2;
constexpr double kUnitTextMm = 3.0;
/// A character's width and its step to the next, as parts of its height.
constexpr double kCharWidth = 0.55;
constexpr double kCharGap = 0.27;
constexpr double kMinCharGapMm = 1.2;

/// Out of order, so slow heat drift does not look like a flow limit. The two highest go last: an
/// extruder that strips the filament on them spoils no lower patch.
constexpr std::array<int, kPatches> kPrintOrder{2, 0, 4, 1, 5, 3, 6, 7};

using Point = std::pair<double, double>;
using Stroke = std::vector<Point>;

/// A character as strokes on a grid 1 wide and 2 high.
std::vector<Stroke> strokes_of(char c) {
    switch (c) {
    case '0':
        return {{{0, 0}, {1, 0}, {1, 2}, {0, 2}, {0, 0}}};
    case '1':
        return {{{0.2, 1.6}, {0.5, 2}, {0.5, 0}}};
    case '2':
        return {{{0, 2}, {1, 2}, {1, 1}, {0, 1}, {0, 0}, {1, 0}}};
    case '3':
        return {{{0, 2}, {1, 2}, {1, 0}, {0, 0}}, {{0.2, 1}, {1, 1}}};
    case '4':
        return {{{0, 2}, {0, 1}, {1, 1}}, {{1, 2}, {1, 0}}};
    case '5':
    case 'S':
        return {{{1, 2}, {0, 2}, {0, 1}, {1, 1}, {1, 0}, {0, 0}}};
    case '6':
        return {{{1, 2}, {0, 2}, {0, 0}, {1, 0}, {1, 1}, {0, 1}}};
    case '7':
        return {{{0, 2}, {1, 2}, {0.4, 0}}};
    case '8':
        return {{{0, 0}, {1, 0}, {1, 2}, {0, 2}, {0, 0}}, {{0, 1}, {1, 1}}};
    case '9':
        return {{{1, 1}, {0, 1}, {0, 2}, {1, 2}, {1, 0}, {0, 0}}};
    case '.':
        return {{{0.4, 0}, {0.6, 0}}};
    case 'M':
        return {{{0, 0}, {0, 2}, {0.5, 1}, {1, 2}, {1, 0}}};
    case '/':
        return {{{0, 0}, {1, 2}}};
    default:
        return {};
    }
}

double text_step(double height) {
    return height * kCharWidth + std::max(kMinCharGapMm, height * kCharGap);
}

double text_width(std::string_view text, double height) {
    return text.empty()
               ? 0.0
               : static_cast<double>(text.size() - 1) * text_step(height) + height * kCharWidth;
}

void add_text(std::vector<Stroke>& out, std::string_view text, double x, double y, double height) {
    for (char c : text) {
        for (Stroke s : strokes_of(c)) {
            for (Point& pt : s) {
                pt = {x + pt.first * height * kCharWidth, y + pt.second * height / 2.0};
            }
            out.push_back(std::move(s));
        }
        x += text_step(height);
    }
}

/// The tab's flow, over its unit, both centered.
std::vector<Stroke> label_strokes(const Patch& patch) {
    constexpr std::string_view kUnit = "MM3/S";
    const std::string flow = flow_text(patch.flow);
    const double middle = (patch.x_min + patch.x_max) / 2.0;
    std::vector<Stroke> out;
    add_text(out, flow, middle - text_width(flow, kFlowTextMm) / 2.0, patch.tab_y_min + 5.1,
             kFlowTextMm);
    add_text(out, kUnit, middle - text_width(kUnit, kUnitTextMm) / 2.0, patch.tab_y_min + 1.2,
             kUnitTextMm);
    return out;
}

double stroke_length(const Stroke& s) {
    double length = 0.0;
    for (size_t i = 1; i < s.size(); ++i) {
        length += std::hypot(s[i].first - s[i - 1].first, s[i].second - s[i - 1].second);
    }
    return length;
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

std::vector<double> wide_flows(double start_mm3_s, double ceiling_mm3_s) {
    std::vector<double> flows;
    double flow = start_mm3_s / 1.2;
    for (int i = 0; i < kPatches; ++i, flow *= kWideFactor) {
        if (ceiling_mm3_s > 0.0 && rounded_flow(flow) > ceiling_mm3_s) {
            break;
        }
        add_flow(flows, flow);
    }
    return flows;
}

std::vector<double> fine_flows(double clean_mm3_s, double bad_mm3_s) {
    std::vector<double> flows;
    for (int i = 0; i < kPatches; ++i) {
        add_flow(flows, clean_mm3_s + (bad_mm3_s - clean_mm3_s) * i / (kPatches - 1));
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

std::optional<std::vector<Patch>> layout(const PrintParams& p, const std::vector<double>& flows) {
    if (flows.empty() || flows.size() > static_cast<size_t>(kPatches)) {
        return std::nullopt;
    }
    const int count = static_cast<int>(flows.size());
    const int rows = (count + kColumns - 1) / kColumns;
    const double front = p.area.y_min + (p.skip_prime ? kMacroPurgeRoomMm : kPrimeRoomMm);
    const double room_x =
        (p.area.x_max - p.area.x_min - 2.0 * kEdgeMm - (kColumns - 1) * kGapMm) / kColumns;
    const double room_y = (p.area.y_max - kEdgeMm - front - (rows - 1) * kGapMm) / rows - kTabMm;
    if (room_x < kMinPatchWidthMm || room_y < kMinPatchLengthMm) {
        return std::nullopt;
    }
    const double w = line_width_mm(p);
    const double width = std::floor(std::min(room_x, kMaxPatchWidthMm) / w) * w;
    const double timed = kSlowestPatchSeconds * *std::min_element(flows.begin(), flows.end()) /
                         (width * layer_height_mm(p));
    const double length = std::min({room_y, kMaxPatchLengthMm, std::max(timed, kMinPatchLengthMm)});
    const double block_x = kColumns * width + (kColumns - 1) * kGapMm;
    const double block_y = rows * (length + kTabMm) + (rows - 1) * kGapMm;
    const double x0 = (p.area.x_min + p.area.x_max - block_x) / 2.0;
    const double y0 = (front + p.area.y_max - kEdgeMm - block_y) / 2.0;

    std::vector<Patch> patches;
    for (int i = 0; i < count; ++i) {
        const int row = rows - 1 - i / kColumns;
        Patch patch;
        patch.flow = flows[static_cast<size_t>(i)];
        patch.x_min = x0 + (i % kColumns) * (width + kGapMm);
        patch.x_max = patch.x_min + width;
        patch.tab_y_min = y0 + row * (length + kTabMm + kGapMm);
        patch.y_min = patch.tab_y_min + kTabMm;
        patch.y_max = patch.y_min + length;
        patches.push_back(patch);
    }
    int order = 0;
    for (int i : kPrintOrder) {
        if (i < count) {
            patches[static_cast<size_t>(i)].order = ++order;
        }
    }
    return patches;
}

int estimate_print_seconds(const PrintParams& p, const std::vector<Patch>& patches) {
    double seconds = p.skip_prime ? 0.0 : 6.0;
    const double tab_speed = speed_for(p, p.safe_flow_mm3_s);
    for (const Patch& patch : patches) {
        seconds += kSettleMs / 1000.0 + 6.0;
        seconds += tuning::move_seconds(fill_length(p, patch, patch.y_min, patch.y_max),
                                        speed_for(p, patch.flow));
        seconds +=
            tuning::move_seconds(fill_length(p, patch, patch.tab_y_min, patch.y_min), tab_speed);
        for (const Stroke& s : label_strokes(patch)) {
            seconds += kLabelLayers * stroke_length(s) / kLabelSpeedMmS + 1.0;
        }
    }
    return static_cast<int>(std::lround(seconds));
}

double filament_mm(const PrintParams& p, const std::vector<Patch>& patches) {
    const double label_epm =
        tuning::e_per_mm(tuning::line_width_mm(p.nozzle_diameter_mm), p.nozzle_diameter_mm * 0.5,
                         p.filament_diameter_mm, p.flow_ratio);
    double length = 0.0;
    for (const Patch& patch : patches) {
        length += (fill_length(p, patch, patch.y_min, patch.y_max) +
                   fill_length(p, patch, patch.tab_y_min, patch.y_min)) *
                  e_per_mm(p);
        for (const Stroke& s : label_strokes(patch)) {
            length += kLabelLayers * stroke_length(s) * label_epm;
        }
    }
    return length;
}

std::string upload_filename() {
    return std::string(tuning::kMaxFlowTestFilePrefix) + ".gcode";
}

std::string generate_gcode(const PrintParams& p, const std::vector<Patch>& patches) {
    const double w = line_width_mm(p);
    const double h = layer_height_mm(p);
    const double epm = e_per_mm(p);
    const double label_h = p.nozzle_diameter_mm * 0.5;
    const double label_w = tuning::line_width_mm(p.nozzle_diameter_mm);
    const double label_epm =
        tuning::e_per_mm(label_w, label_h, p.filament_diameter_mm, p.flow_ratio);
    const double travel_f = kTravelSpeedMmS * 60.0;
    const int est = estimate_print_seconds(p, patches);
    const int count = static_cast<int>(patches.size());

    std::string out;
    auto line = [&out](const std::string& s) {
        out += s;
        out += '\n';
    };

    line("; generated by HelixScreen Max Flow Test");
    line(fmt::format("; estimated printing time (normal mode) = {}m {}s", est / 60, est % 60));
    line("; total layer number: 3");
    line(fmt::format("; layer_height = {:.2f}", h));
    line(fmt::format("; first_layer_height = {:.2f}", h));
    line(fmt::format("; max_z_height = {:.2f}", h + kLabelLayers * label_h));
    line(fmt::format("; first_layer_temperature = {}", p.nozzle_temp));
    line(fmt::format("; first_layer_bed_temperature = {}", p.bed_temp));
    line(fmt::format("; filament used [mm] = {:.1f}", filament_mm(p, patches)));
    if (!p.material.empty()) {
        line(fmt::format("; filament_type = {}", p.material));
    }
    for (const auto& l : tuning::machine_ready_lines(p)) {
        line(l);
    }
    line("M107");

    bool retracted = false;
    if (!p.skip_prime) {
        const double prime_h = p.nozzle_diameter_mm * 0.5;
        for (const auto& l : tuning::prime_line_lines(
                 p.area, static_cast<float>(prime_h), tuning::line_width_mm(p.nozzle_diameter_mm),
                 p.filament_diameter_mm, static_cast<float>(p.safe_flow_mm3_s), p.flow_ratio)) {
            line(l);
        }
        retracted = true;
    }
    if (p.max_accel_mm_s2 > 0.0) {
        line(fmt::format("SET_VELOCITY_LIMIT ACCEL={:.0f}",
                         std::min(kAccelMmS2, p.max_accel_mm_s2)));
    }

    /// Retract, lift and go to (x, y); down(z) then puts the nozzle on the part, primed.
    auto travel = [&](double x, double y) {
        if (!retracted) {
            line(fmt::format("G1 E-{} F2100", kRetractMm));
            retracted = true;
        }
        line(fmt::format("G1 Z{:.3f} F600", kTravelZMm));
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

    std::vector<const Patch*> in_order;
    for (const Patch& patch : patches) {
        in_order.push_back(&patch);
    }
    std::sort(in_order.begin(), in_order.end(),
              [](const Patch* a, const Patch* b) { return a->order < b->order; });
    for (const Patch* patch : in_order) {
        line(fmt::format("; patch {}/{}: {} mm3/s", patch->order, count, flow_text(patch->flow)));
        travel(patch->x_min + w / 2.0, patch->y_min);
        line(fmt::format("G4 P{}", kSettleMs));
        down(h);
        fill(*patch, patch->y_min, patch->y_max, speed_for(p, patch->flow));
    }
    // The tabs come after every patch, so none of them changes the melt a patch starts from.
    const double tab_speed = speed_for(p, p.safe_flow_mm3_s);
    for (const Patch& patch : patches) {
        travel(patch.x_min + w / 2.0, patch.tab_y_min);
        down(h);
        fill(patch, patch.tab_y_min, patch.y_min, tab_speed);
    }
    line("; labels");
    for (const Patch& patch : patches) {
        for (const Stroke& s : label_strokes(patch)) {
            travel(s.front().first, s.front().second);
            down(h + label_h);
            Stroke pass = s;
            for (int layer = 1; layer <= kLabelLayers; ++layer) {
                if (layer > 1) {
                    line(fmt::format("G1 Z{:.3f} F600", h + layer * label_h));
                    std::reverse(pass.begin(), pass.end());
                }
                for (size_t i = 1; i < pass.size(); ++i) {
                    const double length = std::hypot(pass[i].first - pass[i - 1].first,
                                                     pass[i].second - pass[i - 1].second);
                    line(fmt::format("G1 X{:.3f} Y{:.3f} E{:.5f} F{:.0f}", pass[i].first,
                                     pass[i].second, length * label_epm, kLabelSpeedMmS * 60.0));
                }
            }
        }
    }

    line(fmt::format("G1 E-{} F2100", kRetractMm));
    line(fmt::format("G1 Z{:.3f} F600", kTravelZMm));
    if (p.max_accel_mm_s2 > 0.0) {
        line(fmt::format("SET_VELOCITY_LIMIT ACCEL={:.0f}", p.max_accel_mm_s2));
    }
    for (const auto& l : tuning::machine_finish_lines(p)) {
        line(l);
    }
    return out;
}

} // namespace helix::flow_test
