// SPDX-License-Identifier: GPL-3.0-or-later

#include "generated_test_print.h"

#include <spdlog/fmt/fmt.h>

#include <algorithm>
#include <cmath>

namespace helix::tuning {

namespace {

/// A character's step to the next, as a part of its height.
constexpr double kCharGap = 0.27;
constexpr double kMinCharGapMm = 1.2;

void add_line(std::string& out, const std::string& line) {
    out += line;
    out += '\n';
}

void add_lines(std::string& out, const std::vector<std::string>& lines) {
    for (const auto& line : lines) {
        add_line(out, line);
    }
}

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
    default:
        return {};
    }
}

double text_step(double height) {
    return height * kCharWidth + std::max(kMinCharGapMm, height * kCharGap);
}

} // namespace

std::string accel_line(const GeneratedPrint& p, double wanted) {
    return p.max_accel_mm_s2 > 0.0 ? fmt::format("SET_VELOCITY_LIMIT ACCEL={:.0f}\n",
                                                 std::min(wanted, p.max_accel_mm_s2))
                                   : std::string();
}

Opening opening(const GeneratedPrint& p, const FileInfo& info) {
    PrintOpening o;
    o.title = info.title;
    o.seconds = info.seconds;
    o.layers = info.layers;
    o.layer_mm = o.first_layer_mm = info.layer_mm;
    o.height_mm = info.height_mm;
    o.filament_mm = info.filament_mm;
    o.area = p.area;
    o.line_width_mm = line_width_mm(p.nozzle_diameter_mm);
    o.filament_diameter_mm = p.filament_diameter_mm;
    o.max_flow_mm3_s = static_cast<float>(p.safe_flow_mm3_s);
    o.filament_tool = p.filament_tool;
    const auto opened = open_test_print(p, o);
    Opening out;
    add_lines(out.text, opened.lines);
    out.retracted = opened.retracted;
    return out;
}

std::string closing(const GeneratedPrint& p, double lift_z_mm) {
    std::string out;
    add_line(out, kPiecesEnd);
    add_line(out, fmt::format("G1 E-{} F2100", kPrimeRetractMm));
    add_line(out, fmt::format("G1 Z{:.3f} F600", lift_z_mm));
    out += accel_line(p, p.max_accel_mm_s2);
    add_lines(out, machine_finish_lines(p));
    return out;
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

std::vector<Point> stencil_bridges(char c, double x, double y, double height) {
    const double middle = x + height * kCharWidth / 2.0;
    std::vector<Point> out;
    if (c == '0' || c == '6' || c == '8') {
        out.emplace_back(middle, y);
    }
    if (c == '0' || c == '8' || c == '9') {
        out.emplace_back(middle, y + height);
    }
    return out;
}

double stroke_length(const Stroke& s) {
    double length = 0.0;
    for (size_t i = 1; i < s.size(); ++i) {
        length += std::hypot(s[i].first - s[i - 1].first, s[i].second - s[i - 1].second);
    }
    return length;
}

} // namespace helix::tuning
