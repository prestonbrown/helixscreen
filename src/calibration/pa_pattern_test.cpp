// SPDX-License-Identifier: GPL-3.0-or-later

#include "pa_pattern_test.h"

#include <spdlog/fmt/fmt.h>

#include <algorithm>
#include <cmath>
#include <functional>

namespace helix::pa_pattern {

using tuning::Point;
using tuning::Stroke;

namespace {

constexpr int kLayers = 4;
constexpr int kWalls = 3;
constexpr double kArmMm = 30.0;
/// Shorter arms leave a fast wall no room to reach its speed.
constexpr double kMinArmMm = 18.0;
/// Bare plate between two Vs.
constexpr double kGapMm = 2.0;
constexpr double kEdgeMm = 2.0;
/// The part of a first layer line that its neighbor covers where the Vs meet the frame.
constexpr double kOverlap = 1.0 / 3.0;

constexpr double kTextMm = 6.0;
/// A number hangs like a sign: a post from its own V down to a bar, and the digits on that.
constexpr double kPostMm = 3.0;
constexpr double kPostWidthMm = 1.8;

constexpr double kFirstLayerMmS = 30.0;
constexpr double kFirstLayerAccel = 1090.0;
/// Slower walls are too gentle to tell one V from the next.
constexpr double kSlowestPaceMmS = 100.0;
constexpr double kUnknownPaceMmS = 150.0;
constexpr double kUnknownAccel = 5000.0;
constexpr double kHighestTravelMmS = 300.0;
constexpr double kHopMm = 0.4;
constexpr double kRetractMm = tuning::kPrimeRetractMm;
/// The part fan runs from the second layer on, so the first one holds.
constexpr int kFanFromLayer = 2;

const double kSin45 = std::sqrt(0.5);

double layer_mm(const PrintParams& p) {
    return p.nozzle_diameter_mm * 0.5;
}
double wall_mm(const PrintParams& p) {
    return p.nozzle_diameter_mm * 1.125;
}
double label_mm(const PrintParams& p) {
    return p.nozzle_diameter_mm * 1.75;
}
/// In front of the frame: post, bar and number.
double label_room_mm(const PrintParams& p) {
    return kPostMm + label_mm(p) + kTextMm + tuning::hanging_text_room(label_mm(p));
}
double frame_mm(const PrintParams& p) {
    return p.nozzle_diameter_mm * 1.4;
}
/// From one line to its neighbor: rounded sides overlap.
double spacing(double width, double height) {
    return width - height * (1.0 - M_PI / 4.0);
}
/// The same along X for the lines of an arm, which runs at 45 degrees.
double wall_step_x(const PrintParams& p) {
    return spacing(wall_mm(p), layer_mm(p)) / kSin45;
}
double section_mm2(double width, double height) {
    return height * spacing(width, height);
}
double frame_wide(const PrintParams& p) {
    return (kWalls - 1) * spacing(frame_mm(p), layer_mm(p));
}
double travel_mm_s(const PrintParams& p) {
    return p.max_velocity_mm_s > 0.0 ? std::min(kHighestTravelMmS, p.max_velocity_mm_s)
                                     : kHighestTravelMmS / 2.0;
}
double first_layer_mm_s(const PrintParams& p) {
    return std::min(kFirstLayerMmS, p.safe_flow_mm3_s / section_mm2(label_mm(p), layer_mm(p)));
}

double rounded(double k) {
    return std::round(k * 10000.0) / 10000.0;
}

/// The one way every line of the pattern is laid, in order.
struct Move {
    enum class Kind { Line, Travel, Layer, Value } kind = Kind::Line;
    double x = 0.0;
    double y = 0.0;
    double width = 0.0;
    double speed = 0.0;
    int layer = 0;
    size_t v = 0; ///< Value: which one prints next
};
using Lay = std::function<void(const Move&)>;

void lay_stroke(const Lay& lay, const Stroke& s, double width, double speed) {
    lay({Move::Kind::Travel, s.front().first, s.front().second});
    for (size_t i = 1; i < s.size(); ++i) {
        lay({Move::Kind::Line, s[i].first, s[i].second, width, speed});
    }
}

void lay_frame(const PrintParams& p, const Layout& at, const Lay& lay) {
    const double w = frame_mm(p);
    const double in = spacing(w, layer_mm(p));
    for (int i = 0; i < kWalls; ++i) {
        const double x0 = at.x_min + i * in, x1 = at.x_max - i * in;
        const double y0 = at.y_min + i * in, y1 = at.y_max - i * in;
        lay_stroke(lay, {{x0, y0}, {x0, y1}, {x1, y1}, {x1, y0}, {x0, y0}}, w, first_layer_mm_s(p));
    }
}

double v_middle_x(const PrintParams& p, const Layout& at, size_t i) {
    return at.first_x + static_cast<double>(i) * at.step_x + (kWalls - 1) * wall_step_x(p) / 2.0;
}

/// Each number on the bare plate, hanging on the frame's front edge right at its V.
void lay_labels(const PrintParams& p, const Layout& at, const std::vector<double>& values,
                const Lay& lay) {
    const double w = label_mm(p);
    const double speed = first_layer_mm_s(p);
    const double edge = at.y_min - frame_mm(p) / 2.0;
    const double bar_y = edge - kPostMm - w / 2.0;
    const double most = kNumberEvery * at.step_x - 1.5;
    // The digits from left to right, then what they hang on from right to left, ending where the
    // frame begins: the nozzle never crosses a number and draws no string over one.
    std::vector<std::vector<Stroke>> signs;
    for (size_t i = 0; i < values.size(); i += kNumberEvery) {
        const double x = v_middle_x(p, at, i);
        const std::string text = sign_text(values[i]);
        const double half = std::min(most, tuning::hanging_text_width(text, kTextMm, w)) / 2.0;
        // The first one reaches past the frame, which on a small bed is next to the edge.
        const double left = std::max(x - half, p.area.x_min + kEdgeMm);
        for (const Stroke& s :
             tuning::hanging_text(text, left, x + half, bar_y - w / 2.0, kTextMm, w)) {
            lay_stroke(lay, s, w, speed);
        }
        const int lines = std::max(1, static_cast<int>(std::ceil(kPostWidthMm / w - 1e-6)));
        Stroke post;
        for (int k = 0; k < lines; ++k) {
            const double line_x = x + (k - (lines - 1) / 2.0) * w;
            post.emplace_back(line_x, k % 2 == 0 ? bar_y + w / 2.0 : edge);
            post.emplace_back(line_x, k % 2 == 0 ? edge : bar_y + w / 2.0);
        }
        signs.push_back({{{x + half - w / 2.0, bar_y}, {left + w / 2.0, bar_y}}, post});
    }
    for (auto sign = signs.rbegin(); sign != signs.rend(); ++sign) {
        for (const Stroke& s : *sign) {
            lay_stroke(lay, s, w, speed);
        }
    }
}

void lay_pattern(const PrintParams& p, const Layout& at, const std::vector<double>& values,
                 const Lay& lay) {
    const double w = wall_mm(p);
    for (int layer = 1; layer <= kLayers; ++layer) {
        Move start;
        start.kind = Move::Kind::Layer;
        start.layer = layer;
        lay(start);
        double inset = 0.0;
        if (layer == 1) {
            lay_labels(p, at, values, lay);
            lay_frame(p, at, lay);
            // The Vs of this layer end inside the frame; those above it, on top.
            inset = frame_wide(p) + frame_mm(p) * (1.0 - kOverlap);
        }
        const double speed = layer == 1 ? first_layer_mm_s(p) : pace(p).mm_s;
        const double y0 = at.y_min + inset;
        const double y1 = at.y_max - inset;
        for (size_t i = 0; i < values.size(); ++i) {
            Move value;
            value.kind = Move::Kind::Value;
            value.v = i;
            lay(value);
            for (int k = 0; k < kWalls; ++k) {
                const double x =
                    at.first_x + static_cast<double>(i) * at.step_x + k * wall_step_x(p) + inset;
                lay_stroke(lay, {{x, y0}, {x + (y1 - y0) / 2.0, (y0 + y1) / 2.0}, {x, y1}}, w,
                           speed);
            }
        }
    }
}

} // namespace

double step_for(const Range& range) {
    const double span = range.high - range.low;
    for (double power = 0.0001; power < 10.0; power *= 10.0) {
        for (double nice : {1.0, 2.0, 2.5, 5.0}) {
            const double step = nice * power;
            if (step > 0.00049 && span <= step * (kMaxVs - 1) + 1e-9) {
                return step;
            }
        }
    }
    return 1.0;
}

Range clamped(Range range) {
    range.low = std::clamp(range.low, 0.0, kHighestK * 0.9);
    range.high = std::clamp(range.high, range.low, kHighestK);
    double step = step_for(range);
    range.low = std::floor(range.low / step + 1e-6) * step;
    range.high = std::max(range.high, range.low + step * (kMinVs - 1));
    step = step_for(range);
    range.high = range.low + std::ceil((range.high - range.low) / step - 1e-6) * step;
    return {rounded(range.low), rounded(range.high)};
}

std::vector<double> values_over(const Range& wanted) {
    const Range range = clamped(wanted);
    const double step = step_for(range);
    const int last = static_cast<int>(std::lround((range.high - range.low) / step));
    std::vector<double> values;
    for (int i = 0; i <= last; ++i) {
        values.push_back(rounded(range.low + i * step));
    }
    return values;
}

std::string value_text(double k) {
    std::string text = fmt::format("{:.4f}", rounded(k));
    while (text.size() > 5 && text.back() == '0') {
        text.pop_back();
    }
    return text;
}

std::string sign_text(double k) {
    std::string text = fmt::format("{:.4f}", rounded(k));
    while (text.back() == '0') {
        text.pop_back();
    }
    if (text.back() == '.') {
        text.pop_back();
    }
    return text.rfind("0.0", 0) == 0 ? text.substr(1) : text;
}

Pace pace(const PrintParams& p) {
    Pace out;
    const double wanted =
        p.outer_wall_mm_s > 0.0 ? std::max(kSlowestPaceMmS, p.outer_wall_mm_s) : kUnknownPaceMmS;
    out.mm_s = p.max_velocity_mm_s > 0.0 ? std::min(wanted, p.max_velocity_mm_s) : wanted;
    if (p.max_flow_mm3_s > 0.0) {
        const double most =
            p.max_flow_mm3_s / (p.flow_ratio * section_mm2(wall_mm(p), layer_mm(p)));
        out.held_by_flow = most < out.mm_s;
        out.mm_s = std::min(out.mm_s, most);
    }
    out.mm_s = std::max(1.0, std::floor(out.mm_s));
    double accel = p.outer_wall_accel_mm_s2 > 0.0 ? p.outer_wall_accel_mm_s2 : kUnknownAccel;
    if (p.max_accel_mm_s2 > 0.0) {
        accel = std::min(accel, p.max_accel_mm_s2);
    }
    out.accel_mm_s2 = std::max(90.0, std::round(accel / 100.0) * 100.0 - 10.0);
    return out;
}

bool is_pattern_accel(double mm_s2) {
    return mm_s2 > 0.0 && std::fabs(std::fmod(mm_s2, 100.0) - 90.0) < 1.0;
}

std::optional<Layout> layout(const PrintParams& p, size_t count) {
    if (count == 0) {
        return std::nullopt;
    }
    const double w = frame_mm(p);
    const double lead = frame_wide(p) + w + 1.0;
    Layout at;
    at.step_x = (kWalls - 1) * wall_step_x(p) + wall_mm(p) + kGapMm;
    const double vs =
        (static_cast<double>(count) - 1.0) * at.step_x + (kWalls - 1) * wall_step_x(p);
    const double labels = label_room_mm(p);
    const double room_x = p.area.x_max - p.area.x_min - 2.0 * kEdgeMm - w;
    const double front = p.area.y_min + tuning::kFrontRoomMm;
    const double room_y = p.area.y_max - kEdgeMm - front - labels - w;
    // The tips reach sin 45 of an arm past its ends, and the frame closes behind the last one.
    const double beyond = frame_wide(p) + w;
    const double arm =
        std::min({kArmMm, (room_x - lead - vs - beyond) / kSin45, room_y / (2.0 * kSin45)});
    if (arm < kMinArmMm) {
        return std::nullopt;
    }
    at.arm_mm = arm;
    const double wide = lead + vs + arm * kSin45 + beyond;
    const double deep = 2.0 * arm * kSin45;
    at.x_min = (p.area.x_min + p.area.x_max - wide) / 2.0;
    at.x_max = at.x_min + wide;
    at.y_min = (front + labels + p.area.y_max - kEdgeMm - deep) / 2.0;
    at.y_max = at.y_min + deep;
    at.first_x = at.x_min + lead;
    return at;
}

std::optional<tuning::PrintPlan> plan(const PrintParams& p, const std::vector<double>& values) {
    if (values.size() < static_cast<size_t>(kMinVs) ||
        values.size() > static_cast<size_t>(kMaxVs) ||
        !std::all_of(values.begin(), values.end(), is_plausible) ||
        std::adjacent_find(values.begin(), values.end(), std::greater_equal<>()) != values.end()) {
        return std::nullopt;
    }
    const auto at = layout(p, values.size());
    if (!at) {
        return std::nullopt;
    }
    tuning::PrintPlan out;
    double seconds = tuning::prime_seconds(p, p.filament_tool);
    double x = 0.0, y = 0.0;
    lay_pattern(p, *at, values, [&](const Move& m) {
        if (m.kind != Move::Kind::Line && m.kind != Move::Kind::Travel) {
            return;
        }
        const double length = std::hypot(m.x - x, m.y - y);
        if (m.kind == Move::Kind::Travel) {
            // Retract, hop, and back.
            seconds += length / travel_mm_s(p) + 0.35;
        } else {
            seconds += tuning::move_seconds(length, m.speed) + 0.05;
            out.filament_mm += length * section_mm2(m.width, layer_mm(p)) * p.flow_ratio /
                               (M_PI * p.filament_diameter_mm * p.filament_diameter_mm / 4.0);
        }
        x = m.x;
        y = m.y;
    });
    out.seconds = static_cast<int>(std::lround(seconds));
    return out;
}

std::string generate_gcode(const PrintParams& p, const std::vector<double>& values) {
    const auto planned = plan(p, values);
    const auto at = layout(p, values.size());
    if (!planned || !at || !p.pressure_advance) {
        return {};
    }
    const double h = layer_mm(p);
    const auto walls = pace(p);
    auto opened = tuning::opening(p, {"Pressure Advance Test", planned->seconds, kLayers, h,
                                      h * kLayers, planned->filament_mm});
    std::string out = std::move(opened.text);
    bool retracted = opened.retracted;
    const auto line = [&out](const std::string& s) {
        out += s;
        out += '\n';
    };
    const auto set_k = [&](double k) {
        line(fmt::format("SET_PRESSURE_ADVANCE EXTRUDER={} ADVANCE={:.4f}", p.heater, k));
    };
    const double e_per_mm2 =
        p.flow_ratio / (M_PI * p.filament_diameter_mm * p.filament_diameter_mm / 4.0);
    double x = 0.0, y = 0.0, z = h;
    lay_pattern(p, *at, values, [&](const Move& m) {
        switch (m.kind) {
        case Move::Kind::Layer:
            z = h * m.layer;
            line(fmt::format(";LAYER:{} Z:{:.3f}", m.layer, z));
            line(fmt::format("SET_PRINT_STATS_INFO TOTAL_LAYER={} CURRENT_LAYER={}", kLayers,
                             m.layer));
            if (m.layer <= 2) {
                out += tuning::accel_line(p, m.layer == 1 ? kFirstLayerAccel : walls.accel_mm_s2);
            }
            if (m.layer == kFanFromLayer && p.fan_percent > 0) {
                line(fmt::format("M106 S{}", std::clamp(p.fan_percent, 0, 100) * 255 / 100));
            }
            break;
        case Move::Kind::Value:
            line(fmt::format("; v {}/{}: {}", m.v + 1, values.size(), value_text(values[m.v])));
            set_k(values[m.v]);
            break;
        case Move::Kind::Travel:
            if (!retracted) {
                line(fmt::format("G1 E-{} F2100", kRetractMm));
            }
            line(fmt::format("G1 Z{:.3f} F1200", z + kHopMm));
            line(fmt::format("G1 X{:.3f} Y{:.3f} F{:.0f}", m.x, m.y, travel_mm_s(p) * 60.0));
            line(fmt::format("G1 Z{:.3f} F1200", z));
            line(fmt::format("G1 E{} F2100", kRetractMm));
            retracted = false;
            break;
        case Move::Kind::Line:
            line(fmt::format("G1 X{:.3f} Y{:.3f} E{:.5f} F{:.0f}", m.x, m.y,
                             std::hypot(m.x - x, m.y - y) * section_mm2(m.width, h) * e_per_mm2,
                             m.speed * 60.0));
            break;
        }
        if (m.kind == Move::Kind::Travel || m.kind == Move::Kind::Line) {
            x = m.x;
            y = m.y;
        }
    });
    set_k(*p.pressure_advance);
    out += tuning::closing(p, z + 3.0);
    return out;
}

std::string upload_filename() {
    return std::string(tuning::kPaPatternFilePrefix) + ".gcode";
}

bool is_plausible(double k) {
    return std::isfinite(k) && k >= 0.0 && k <= kHighestK;
}

} // namespace helix::pa_pattern
