// SPDX-License-Identifier: GPL-3.0-or-later

#include "wall_speed_test.h"

#include "json_utils.h"
#include "toolpath_print.h"

#include <spdlog/fmt/fmt.h>

#include <algorithm>
#include <cmath>
#include <functional>
#include <utility>

#include "hv/json.hpp"

namespace helix::wall_test {

using tuning::GeneratedPrint;
using tuning::Point;
using tuning::Stroke;

namespace {

/// From the middle of the part to a side, and half a side as a part of that.
const double kApothemMm = kFaceMm * (1.0 + std::sqrt(2.0)) / 2.0;
const double kHalfSide = std::sqrt(2.0) - 1.0;

constexpr double kLayerMm = 0.2;
constexpr double kBrimMm = 5.0;
constexpr double kEdgeMm = 2.0;
/// Two inner walls; one where the nozzle is so wide that a third line leaves the numbers no room.
constexpr double kOneInnerWallAboveMm = 1.0;
/// The distance between two walls as a part of their width: they overlap a little.
constexpr double kWallPitch = 0.96;

/// Part of a side that the top speed holds: at standstill from both corners, the rest of it is
/// what speeding up and slowing down take. Klipper's own rule for short moves
/// (minimum_cruise_ratio, 0.5 unless set) allows this much without lowering the speed.
constexpr double kHeldPart = 0.6;

/// How deep the numbers and the grooves go, as a part of a wall's width.
constexpr double kDepth = 0.75;
constexpr double kGrooveMm = 0.4;

/// The numbers: from the middle of one stroke to the middle of the other, and the stroke itself.
constexpr double kDigitHeightMm = 4.2;
constexpr double kDigitWidthMm = 4.2;
constexpr double kPenMm = 0.7;
constexpr double kDigitGapMm = 1.8;
/// Plastic left standing in or between the numbers, at least, in wall widths.
constexpr double kMinStandingWalls = 2.4;

constexpr double kFirstLayerSpeedMmS = 30.0;
/// The first layer the part fan runs on.
constexpr int kFanFromLayer = 3;
/// A layer takes at least this long: the part is small and has to cool.
constexpr double kMinLayerSeconds = 6.0;
constexpr double kMaxInnerSpeedMmS = 200.0;
/// What a corner is taken at, for the time estimate.
constexpr double kCornerSpeedMmS = 5.0;
/// A layer's retraction, rise and return.
constexpr double kLayerChangeSeconds = 0.3;
constexpr double kTravelF = 150.0 * 60.0;
constexpr double kLiftMm = 5.0;
/// A shorter move lays no plastic.
constexpr double kShortestMoveMm = 0.01;

/// The side with the numbers, counted from the one right of it: the last one of a loop.
constexpr int kFrontSide = 7;
/// The outer wall's speed there. At a band's own speed every stroke leaves ripples that fill the
/// numbers; the side behind it runs the same way and is judged in its place.
constexpr double kFrontSpeedMmS = 50.0;

/// Part of a side, measured from its middle in reading direction.
struct Span {
    double from = 0.0;
    double to = 0.0;
};

double layer_mm(const GeneratedPrint& p) {
    return std::min(kLayerMm, p.nozzle_diameter_mm * 0.5);
}

double wall_mm(const GeneratedPrint& p) {
    return p.nozzle_diameter_mm;
}

double accel_of(const GeneratedPrint& p) {
    return p.max_accel_mm_s2 > 0.0 ? std::min(kAccelMmS2, p.max_accel_mm_s2) : kAccelMmS2;
}

/// The fastest the flow limit lets a line @p width_mm wide go; @p wanted when that is slower.
double within_flow(const GeneratedPrint& p, double wanted, double width_mm) {
    auto speed = static_cast<float>(wanted);
    tuning::hold_speed_to_flow(speed, static_cast<float>(p.max_flow_mm3_s),
                               static_cast<float>(layer_mm(p)), static_cast<float>(width_mm),
                               p.flow_ratio);
    return speed;
}

double e_per_mm(const GeneratedPrint& p, double width_mm) {
    return tuning::e_per_mm(width_mm, layer_mm(p), p.filament_diameter_mm, p.flow_ratio);
}

int layers_for(const GeneratedPrint& p, double height_mm) {
    return static_cast<int>(std::lround(height_mm / layer_mm(p)));
}

/// Sorted, with spans that touch or leave less than @p gap between them made one.
std::vector<Span> joined(std::vector<Span> spans, double gap) {
    std::sort(spans.begin(), spans.end(),
              [](const Span& a, const Span& b) { return a.from < b.from; });
    std::vector<Span> out;
    for (const Span& s : spans) {
        if (!out.empty() && s.from < out.back().to + gap) {
            out.back().to = std::max(out.back().to, s.to);
        } else {
            out.push_back(s);
        }
    }
    return out;
}

int inner_walls(const GeneratedPrint& p) {
    return p.nozzle_diameter_mm > kOneInnerWallAboveMm + 1e-3 ? 1 : 2;
}

/// How far the middle of wall @p i lies inside the surface, the outer wall being 0.
double wall_offset_mm(const GeneratedPrint& p, int i) {
    return wall_mm(p) * (0.5 + i * kWallPitch);
}

/// The widest a number may be: the innermost wall goes around it and still has a line's half
/// width of its side left before the corner.
double number_room_mm(const GeneratedPrint& p) {
    const double offset = wall_offset_mm(p, inner_walls(p));
    return 2.0 * ((kApothemMm - offset) * kHalfSide - offset - 0.5 * wall_mm(p));
}

/// The strokes of @p speed, the middle of its number at (0, 0).
std::vector<Stroke> number_strokes(const GeneratedPrint& p, double speed) {
    const std::string text = fmt::format("{:.0f}", speed);
    const auto digits = static_cast<double>(text.size());
    const double standing = kMinStandingWalls * wall_mm(p);
    double width = std::max(kDigitWidthMm, kPenMm + standing);
    double gap = std::max(kDigitGapMm, standing);
    const double room = number_room_mm(p);
    if (digits * (width + kPenMm) + (digits - 1.0) * gap > room) {
        // The plastic in and between the digits shares what the pen leaves.
        gap = std::max(0.0, (room - 2.0 * digits * kPenMm) / (2.0 * digits - 1.0));
        width = kPenMm + gap;
    }
    const double step = width + kPenMm + gap;
    std::vector<Stroke> out;
    double x = -(static_cast<double>(text.size() - 1) * step + width) / 2.0;
    for (const char c : text) {
        std::vector<Stroke> digit;
        tuning::add_text(digit, {&c, 1}, 0.0, -kDigitHeightMm / 2.0, kDigitHeightMm);
        for (Stroke& stroke : digit) {
            for (Point& pt : stroke) {
                pt.first = x + pt.first * width / (kDigitHeightMm * tuning::kCharWidth);
            }
            out.push_back(std::move(stroke));
        }
        x += step;
    }
    return out;
}

/// What a square pen moved along @p strokes covers at height @p y.
std::vector<Span> covered_at(const std::vector<Stroke>& strokes, double y) {
    constexpr double kHalf = kPenMm / 2.0;
    std::vector<Span> spans;
    for (const Stroke& s : strokes) {
        for (size_t i = 1; i < s.size(); ++i) {
            const auto [x0, y0] = s[i - 1];
            const auto [x1, y1] = s[i];
            const double low = std::max(y - kHalf, std::min(y0, y1));
            const double high = std::min(y + kHalf, std::max(y0, y1));
            if (low > high) {
                continue;
            }
            const auto x_at = [&, x0 = x0, y0 = y0, x1 = x1, y1 = y1](double at) {
                return x0 + (x1 - x0) * (at - y0) / (y1 - y0);
            };
            const bool flat = y0 == y1;
            const double a = flat ? x0 : x_at(low);
            const double b = flat ? x1 : x_at(high);
            spans.push_back({std::min(a, b) - kHalf, std::max(a, b) + kHalf});
        }
    }
    return joined(std::move(spans), 0.0);
}

/// One closed loop around the part, @p offset inside its surface, centered on (0, 0). On the front
/// it follows @p engraved, @p depth further in.
std::vector<Point> loop_path(double offset, const std::vector<Span>& engraved, double depth,
                             double wall) {
    const double h = kApothemMm - offset;
    const double c = h * kHalfSide;
    const Point corners[] = {{c, -h}, {h, -c}, {h, c},   {c, h},
                             {-c, h}, {-h, c}, {-h, -c}, {-c, -h}};
    // The loop keeps its distance from an engraving's sides as well.
    std::vector<Span> cut = engraved;
    for (Span& s : cut) {
        s.from -= offset;
        s.to += offset;
    }
    cut = joined(std::move(cut), wall);

    std::vector<Point> path{corners[0]};
    for (int side = 0; side < 8; ++side) {
        const Point& a = corners[side];
        const Point& b = corners[(side + 1) % 8];
        if (side == kFrontSide) {
            const double y = a.second;
            const double deep = y + depth;
            for (const Span& s : cut) {
                path.push_back({s.from, y});
                path.push_back({s.from, deep});
                path.push_back({s.to, deep});
                path.push_back({s.to, y});
            }
        }
        path.push_back(b);
    }
    return path;
}

/// How long @p path takes at the speed @p speed_to gives for the move to each point, stopping
/// nearly at every corner.
template <typename SpeedTo>
double path_seconds(const std::vector<Point>& path, SpeedTo speed_to, double accel) {
    double seconds = 0.0;
    for (size_t i = 1; i < path.size(); ++i) {
        const double speed = speed_to(i);
        const double corner = std::min(kCornerSpeedMmS, speed);
        const double length =
            std::hypot(path[i].first - path[i - 1].first, path[i].second - path[i - 1].second);
        const double top = std::min(speed, std::sqrt(corner * corner + accel * length));
        const double ramps = (top * top - corner * corner) / accel;
        seconds += 2.0 * (top - corner) / accel + (length - ramps) / top;
    }
    return seconds;
}

struct Loop {
    std::vector<Point> path;
    double speed = 0.0;
    double width = 0.0;
    const char* type = "";
    double front_speed = 0.0; ///< on the side with the numbers; 0: as everywhere

    /// The speed of the move to @p point of the path.
    [[nodiscard]] double speed_to(size_t point) const {
        return front_speed > 0.0 && point > static_cast<size_t>(kFrontSide)
                   ? std::min(front_speed, speed)
                   : speed;
    }
};

double seconds_of(const Loop& l, double accel) {
    return path_seconds(l.path, [&l](size_t i) { return l.speed_to(i); }, accel);
}

/// The part, one layer at a time.
class Part {
  public:
    Part(const GeneratedPrint& p, const std::vector<double>& speeds)
        : p_(p), speeds_(speeds), accel_(accel_of(p)), base_layers_(layers_for(p, kBaseMm)),
          band_layers_(layers_for(p, kBandMm)),
          groove_layers_(std::max(2, layers_for(p, kGrooveMm))),
          inner_top_(std::min(kMaxInnerSpeedMmS, speed_ceiling(p).speed)) {
        for (const double speed : speeds) {
            numbers_.push_back(number_strokes(p, speed));
        }
        layer_seconds_ = kMinLayerSeconds;
        for (int n = 1; n < layers(); ++n) {
            const auto walls = walls_of(n);
            layer_seconds_ =
                std::max(layer_seconds_, inner_seconds(walls, inner_top_) + outer_seconds(walls));
        }
    }

    [[nodiscard]] int layers() const {
        return base_layers_ + band_layers_ * kBands;
    }
    /// The band @p layer belongs to, -1 in the base, and its place in it.
    [[nodiscard]] int band_of(int layer) const {
        return layer < base_layers_ ? -1 : (layer - base_layers_) / band_layers_;
    }
    [[nodiscard]] bool starts_band(int layer) const {
        return layer >= base_layers_ && (layer - base_layers_) % band_layers_ == 0;
    }

    /// What @p layer prints, in order: the outer wall last.
    [[nodiscard]] std::vector<Loop> loops(int layer) const {
        std::vector<Loop> out;
        auto walls = walls_of(layer);
        if (layer == 0) {
            const double width = tuning::line_width_mm(p_.nozzle_diameter_mm);
            for (int i = static_cast<int>(std::ceil(kBrimMm / width)) - 1; i >= 0; --i) {
                // A little into the part, so the brim holds it.
                out.push_back({loop_path(-(i + 0.4) * width, {}, 0.0, width),
                               within_flow(p_, kFirstLayerSpeedMmS, width), width, "Brim"});
            }
            for (Loop& wall : walls) {
                wall.speed = std::min(wall.speed, kFirstLayerSpeedMmS);
            }
        } else {
            const double speed = inner_speed(walls);
            for (size_t i = 0; i + 1 < walls.size(); ++i) {
                walls[i].speed = speed;
            }
        }
        std::move(walls.begin(), walls.end(), std::back_inserter(out));
        return out;
    }

    [[nodiscard]] double seconds(int layer) const {
        if (layer > 0) {
            return layer_seconds_ + kLayerChangeSeconds;
        }
        double total = kLayerChangeSeconds;
        for (const Loop& l : loops(0)) {
            total += seconds_of(l, toolpath::kFirstLayerAccelMmS2);
        }
        return total;
    }

  private:
    /// The inner walls, the innermost first, then the outer wall; the inner ones as fast as they
    /// go.
    [[nodiscard]] std::vector<Loop> walls_of(int layer) const {
        const int band = band_of(layer);
        const double w = wall_mm(p_);
        const double depth = kDepth * w;
        double inset = 0.0;
        std::vector<Span> engraved;
        if (band >= 0) {
            const int row = (layer - base_layers_) % band_layers_;
            // The groove closes in steps, so the band's first clean lines have a line to lie on.
            inset = row < groove_layers_ ? depth * (groove_layers_ - row) / groove_layers_ : 0.0;
            const double middle = (kGrooveMm + kBandMm) / 2.0;
            const double y = (row + 0.5) * layer_mm(p_) - middle;
            engraved = covered_at(numbers_[static_cast<size_t>(band)], y);
        }
        std::vector<Loop> out;
        for (int i = inner_walls(p_); i >= 0; --i) {
            const double outer = speeds_[static_cast<size_t>(std::max(0, band))];
            out.push_back({loop_path(inset + wall_offset_mm(p_, i), engraved, depth, w),
                           i == 0 ? outer : inner_top_, w, i == 0 ? "Outer wall" : "Inner wall",
                           i == 0 && band >= 0 ? kFrontSpeedMmS : 0.0});
        }
        return out;
    }

    [[nodiscard]] double outer_seconds(const std::vector<Loop>& walls) const {
        return seconds_of(walls.back(), accel_);
    }
    [[nodiscard]] double inner_seconds(const std::vector<Loop>& walls, double speed) const {
        double total = 0.0;
        for (size_t i = 0; i + 1 < walls.size(); ++i) {
            total += path_seconds(walls[i].path, [speed](size_t) { return speed; }, accel_);
        }
        return total;
    }
    /// The inner walls' speed that makes the layer take as long as every other.
    [[nodiscard]] double inner_speed(const std::vector<Loop>& walls) const {
        const double left = layer_seconds_ - outer_seconds(walls);
        double low = 1.0;
        double high = inner_top_;
        for (int i = 0; i < 20; ++i) {
            const double middle = (low + high) / 2.0;
            (inner_seconds(walls, middle) > left ? low : high) = middle;
        }
        return high;
    }

    const GeneratedPrint& p_;
    const std::vector<double>& speeds_;
    double accel_;
    int base_layers_;
    int band_layers_;
    int groove_layers_;
    double inner_top_;
    std::vector<std::vector<Stroke>> numbers_;
    double layer_seconds_ = 0.0;
};

bool printable(const GeneratedPrint& p, const std::vector<double>& speeds) {
    return fits(p) && speeds.size() == static_cast<size_t>(kBands) && speeds.front() >= 1.0 &&
           std::adjacent_find(speeds.begin(), speeds.end(), std::greater_equal<>()) ==
               speeds.end() &&
           speeds.back() <= speed_ceiling(p).speed;
}

double filament_mm(const GeneratedPrint& p, const Part& part) {
    double total = 0.0;
    for (int n = 0; n < part.layers(); ++n) {
        for (const Loop& l : part.loops(n)) {
            total += tuning::stroke_length(l.path) * e_per_mm(p, l.width);
        }
    }
    return total;
}

int total_seconds(const GeneratedPrint& p, const Part& part) {
    const double prime = tuning::prime_seconds(p, p.filament_tool);
    return static_cast<int>(
        std::lround(prime + part.seconds(0) + (part.layers() - 1) * part.seconds(1)));
}

} // namespace

Ceiling speed_ceiling(const GeneratedPrint& p) {
    Ceiling out{std::floor(std::sqrt((1.0 - kHeldPart) * accel_of(p) * kFaceMm)),
                Ceiling::Cause::Acceleration};
    if (p.max_velocity_mm_s > 0.0 && p.max_velocity_mm_s < out.speed) {
        out = {std::floor(p.max_velocity_mm_s), Ceiling::Cause::Velocity};
    }
    if (const double flow = within_flow(p, out.speed, wall_mm(p)); flow < out.speed) {
        out = {flow, Ceiling::Cause::Flow};
    }
    return out;
}

Range clamped(Range range, double ceiling) {
    const double top = std::max(kSlowestMmS, std::floor(ceiling));
    range.low =
        std::clamp(std::round(range.low), kSlowestMmS, std::max(kSlowestMmS, top - kMinSpanMmS));
    range.high = std::clamp(std::round(range.high), std::min(top, range.low + kMinSpanMmS), top);
    return range;
}

std::vector<double> speeds_over(const Range& range) {
    std::vector<double> speeds;
    for (int i = 0; i < kBands; ++i) {
        const double speed = std::round(range.low + (range.high - range.low) * i / (kBands - 1));
        if (!speeds.empty() && speed <= speeds.back()) {
            return {};
        }
        speeds.push_back(speed);
    }
    return speeds;
}

bool fits(const GeneratedPrint& p) {
    const double half = kApothemMm + kBrimMm + tuning::line_width_mm(p.nozzle_diameter_mm);
    return (p.area.x_max - p.area.x_min) / 2.0 >= half + kEdgeMm &&
           (p.area.y_max - p.area.y_min) / 2.0 >= half + tuning::kFrontRoomMm;
}

std::optional<tuning::PrintPlan> plan(const GeneratedPrint& p, const std::vector<double>& speeds) {
    if (!printable(p, speeds)) {
        return std::nullopt;
    }
    const Part part(p, speeds);
    tuning::PrintPlan out;
    out.seconds = total_seconds(p, part);
    out.filament_mm = filament_mm(p, part);
    return out;
}

std::string upload_filename() {
    return std::string(tuning::kWallSpeedTestFilePrefix) + ".gcode";
}

std::string generate_gcode(const GeneratedPrint& p, const std::vector<double>& speeds) {
    if (!printable(p, speeds)) {
        return {};
    }
    const Part part(p, speeds);
    const double h = layer_mm(p);
    const double cx = (p.area.x_min + p.area.x_max) / 2.0;
    const double cy = (p.area.y_min + p.area.y_max) / 2.0;
    const double height = part.layers() * h;

    auto opened = tuning::opening(p, {"Wall Speed Test", total_seconds(p, part), part.layers(), h,
                                      height, filament_mm(p, part)});
    std::string out = std::move(opened.text);
    bool retracted = opened.retracted;
    out += tuning::accel_line(p, toolpath::kFirstLayerAccelMmS2);
    out += fmt::format("G1 Z{:.3f} F600\n", kLiftMm);

    for (int n = 0; n < part.layers(); ++n) {
        const auto loops = part.loops(n);
        const double z = (n + 1) * h;
        if (!retracted) {
            out += fmt::format("G1 E-{} F2100\n", tuning::kPrimeRetractMm);
        }
        out += fmt::format(";LAYER_CHANGE\n;Z:{:.2f}\n;HEIGHT:{:.2f}\n", z, h);
        if (part.starts_band(n)) {
            const int band = part.band_of(n);
            out += fmt::format("; band {}/{}: {:.0f} mm/s\n", band + 1, kBands,
                               speeds[static_cast<size_t>(band)]);
        }
        if (n == 1) {
            out += tuning::accel_line(p, kAccelMmS2);
        }
        if (n == kFanFromLayer) {
            out += fmt::format("M106 S{}\n", 255 * p.fan_percent / 100);
        }
        const Point& start = loops.front().path.front();
        const auto to = [&](const Point& pt) {
            return fmt::format("X{:.3f} Y{:.3f}", cx + pt.first, cy + pt.second);
        };
        // The first layer is reached from above, every other from the one below it.
        if (n > 0) {
            out += fmt::format("G1 Z{:.3f} F600\n", z);
        }
        out += fmt::format("G1 {} F{:.0f}\n", to(start), kTravelF);
        if (n == 0) {
            out += fmt::format("G1 Z{:.3f} F600\n", z);
        }
        out += fmt::format("G1 E{} F2100\n", tuning::kPrimeRetractMm);
        retracted = false;
        for (const Loop& l : loops) {
            out += fmt::format(";TYPE:{}\n;WIDTH:{:.2f}\n", l.type, l.width);
            if (&l != &loops.front()) {
                out += fmt::format("G1 {} F{:.0f}\n", to(l.path.front()), kTravelF);
            }
            out += fmt::format("G1 F{:.0f}\n", l.speed * 60.0);
            for (size_t i = 1; i < l.path.size(); ++i) {
                if (i > 1 && l.speed_to(i) != l.speed_to(i - 1)) {
                    out += fmt::format("G1 F{:.0f}\n", l.speed_to(i) * 60.0);
                }
                const Point& from = l.path[i - 1];
                Point end = l.path[i];
                double length = std::hypot(end.first - from.first, end.second - from.second);
                if (i + 1 == l.path.size()) {
                    // Stops short of where it began, which leaves no lump at the corner.
                    const double kept = std::max(0.0, 1.0 - l.width * 0.35 / length);
                    end = {from.first + (end.first - from.first) * kept,
                           from.second + (end.second - from.second) * kept};
                    length *= kept;
                }
                if (length > kShortestMoveMm) {
                    out += fmt::format("G1 {} E{:.5f}\n", to(end), length * e_per_mm(p, l.width));
                }
            }
        }
    }
    out += tuning::closing(p, height + kLiftMm);
    return out;
}

// The result

bool is_plausible(double mm_s) {
    return mm_s >= 1.0 && mm_s <= 1000.0;
}

Result judge(const std::vector<double>& speeds, const std::vector<bool>& clean,
             std::optional<size_t> best) {
    Result r;
    r.speeds = speeds;
    bool joins = false;
    for (size_t i = 0; i < speeds.size(); ++i) {
        if (i < clean.size() && clean[i]) {
            r.clean.push_back(speeds[i]);
            if (best == i) {
                r.best = speeds[i];
            }
            joins = false;
        } else if (joins) {
            r.avoid.back().high = speeds[i];
        } else {
            r.avoid.push_back({speeds[i], speeds[i]});
            joins = true;
        }
    }
    return r;
}

namespace {

constexpr int kSchemaVersion = 1;
constexpr size_t kMaxTextLength = 40;
/// No test prints more bands than this.
constexpr size_t kMaxStored = 32;

std::optional<double> plausible_speed(const nlohmann::json* value) {
    return value && value->is_number() && is_plausible(value->get<double>())
               ? std::optional(value->get<double>())
               : std::nullopt;
}

std::vector<double> speeds_from(const nlohmann::json& doc, const char* key) {
    std::vector<double> out;
    const auto* list = json_util::find_array(doc, key);
    if (list && list->size() <= kMaxStored) {
        for (const auto& item : *list) {
            if (const auto speed = plausible_speed(&item)) {
                out.push_back(*speed);
            }
        }
    }
    return out;
}

std::string text_from(const nlohmann::json& doc, const char* key) {
    std::string text = json_util::safe_string(doc, key);
    return text.size() <= kMaxTextLength ? text : std::string();
}

} // namespace

nlohmann::json to_json(const Result& r) {
    nlohmann::json avoid = nlohmann::json::array();
    for (const Range& range : r.avoid) {
        avoid.push_back({{"lo", range.low}, {"hi", range.high}});
    }
    nlohmann::json doc = {{"version", kSchemaVersion}, {"date", r.date},
                          {"material", r.material},    {"avoid", std::move(avoid)},
                          {"speeds", r.speeds},        {"clean", r.clean}};
    if (r.best) {
        doc["best"] = *r.best;
    }
    return doc;
}

std::optional<Result> from_json(const nlohmann::json& doc) {
    if (!doc.is_object() || json_util::safe_int(doc, "version", kSchemaVersion) != kSchemaVersion) {
        return std::nullopt;
    }
    Result r;
    r.date = text_from(doc, "date");
    r.material = text_from(doc, "material");
    r.best = plausible_speed(json_util::find_member(doc, "best"));
    r.speeds = speeds_from(doc, "speeds");
    r.clean = speeds_from(doc, "clean");
    const auto* avoid = json_util::find_array(doc, "avoid");
    if (avoid && avoid->size() <= kMaxStored) {
        for (const auto& item : *avoid) {
            const auto low = plausible_speed(json_util::find_member(item, "lo"));
            const auto high = plausible_speed(json_util::find_member(item, "hi"));
            if (low && high && *low <= *high) {
                r.avoid.push_back({*low, *high});
            }
        }
    }
    return r.best || !r.avoid.empty() ? std::optional(std::move(r)) : std::nullopt;
}

} // namespace helix::wall_test
