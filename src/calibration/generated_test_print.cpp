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

/// Bare plate between two digits, and on each side of a decimal point.
constexpr double kDigitGapMm = 1.6;
constexpr double kPointGapMm = 1.0;
/// The legs that hold a digit to its patch: short, and two lines wide on a 0.4 mm nozzle, so the
/// digit peels off with it.
constexpr double kLegLengthMm = 2.5;
constexpr double kLegWidthMm = 1.8;

/// The digits of a hanging text, and the bare plate and line widths between its characters.
struct Spread {
    int digits = 0;
    double plates = 0.0;
};
double plate_before(std::string_view text, size_t i, double w) {
    return w + (text[i] == '.' || text[i - 1] == '.' ? kPointGapMm : kDigitGapMm);
}
Spread spread_of(std::string_view text, double w) {
    Spread out;
    for (size_t i = 0; i < text.size(); ++i) {
        out.digits += text[i] != '.' ? 1 : 0;
        out.plates += i > 0 ? plate_before(text, i, w) : 0.0;
    }
    return out;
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

double stroke_length(const Stroke& s) {
    double length = 0.0;
    for (size_t i = 1; i < s.size(); ++i) {
        length += std::hypot(s[i].first - s[i - 1].first, s[i].second - s[i - 1].second);
    }
    return length;
}

double hanging_text_room(double w) {
    return kLegLengthMm + 1.5 * w;
}

double hanging_text_width(std::string_view text, double height, double w) {
    const Spread s = spread_of(text, w);
    return s.digits * height * kCharWidth + s.plates + w;
}

std::vector<Stroke> hanging_text(std::string_view text, double x_min, double x_max, double edge_y,
                                 double height, double w) {
    const Spread spread = spread_of(text, w);
    std::vector<Stroke> out;
    if (spread.digits == 0) {
        return out;
    }
    height = std::min(height, (x_max - x_min - w - spread.plates) / (spread.digits * kCharWidth));
    const double char_w = height * kCharWidth;
    const double top = edge_y - w - kLegLengthMm;
    const double base = top - height;

    const auto leg = [&](double middle) {
        const int lines = std::max(1, static_cast<int>(std::ceil(kLegWidthMm / w - 1e-6)));
        const double low = top + w / 2.0;
        const double high = edge_y - w / 2.0;
        Stroke s;
        for (int k = 0; k < lines; ++k) {
            const double at = middle + (k - (lines - 1) / 2.0) * w;
            s.emplace_back(at, k % 2 == 0 ? low : high);
            s.emplace_back(at, k % 2 == 0 ? high : low);
        }
        out.push_back(std::move(s));
    };

    double x = (x_min + x_max - spread.digits * char_w - spread.plates) / 2.0;
    double foot = x; // where the character before ends on the base line
    for (size_t i = 0; i < text.size(); ++i) {
        const char c = text[i];
        if (i > 0) {
            x += plate_before(text, i, w);
        }
        if (c == '.') {
            // Joined to the digit before it, or the one after a leading one: loose, it would be a
            // crumb to pick off. Close to that digit's foot, or the line to it turns a 7 into a 2.
            const double at = i > 0 ? foot + w + kPointGapMm : x;
            const double to = i > 0 ? foot : x + w + kPointGapMm;
            out.push_back({{to, base}, {at, base}, {at, base + w}});
            continue;
        }
        add_text(out, {&text[i], 1}, x, base, height);
        foot = out.back().back().first;
        for (const auto& pt : out.back()) {
            if (std::abs(pt.second - base) < 1e-6) {
                foot = std::max(foot, pt.first);
            }
        }
        // A leg in the middle of a 4 would close its open top, and so would one on each side.
        leg(c == '4' ? x + char_w : x + char_w / 2.0);
        x += char_w;
    }
    return out;
}

} // namespace helix::tuning
