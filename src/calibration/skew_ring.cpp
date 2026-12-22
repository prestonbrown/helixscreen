// SPDX-License-Identifier: GPL-3.0-or-later

#include "skew_ring.h"

#include <algorithm>
#include <cmath>

namespace helix::skew_ring {

namespace {

std::optional<double> middle(const Spot& spot) {
    if (spot.readings_mm.empty()) {
        return std::nullopt;
    }
    std::vector<double> sorted = spot.readings_mm;
    std::sort(sorted.begin(), sorted.end());
    const size_t half = sorted.size() / 2;
    return sorted.size() % 2 == 1 ? sorted[half] : (sorted[half - 1] + sorted[half]) / 2.0;
}

} // namespace

std::optional<int> pick_ring(const tuning::PrintArea& area) {
    const double room = std::min(area.x_max - area.x_min, area.y_max - area.y_min);
    for (const int size : kRingSizesMm) {
        if (size + kTabsMm <= room) {
            return size;
        }
    }
    return std::nullopt;
}

double nominal_mm(int ring_mm, Side side) {
    return side == Side::Outside ? ring_mm : ring_mm - kWallsMm;
}

bool plausible(int ring_mm, Side side, double reading_mm) {
    const double nominal = nominal_mm(ring_mm, side);
    return std::abs(reading_mm - nominal) <= nominal * kPlausiblePercent / 100.0;
}

bool worth_repeating(const Spot& spot) {
    if (spot.readings_mm.size() < 2) {
        return false;
    }
    const auto [low, high] = std::minmax_element(spot.readings_mm.begin(), spot.readings_mm.end());
    return *high - *low > kSpreadMm;
}

std::optional<Result> solve(const Readings& readings) {
    const double outside_nominal = nominal_mm(readings.ring_mm, Side::Outside);
    const double inside_nominal = nominal_mm(readings.ring_mm, Side::Inside);
    const double both_nominal = outside_nominal + inside_nominal;

    std::array<double, kDirections> scale{};
    double offsets = 0.0;
    for (size_t i = 0; i < kDirections; ++i) {
        const auto d = static_cast<Direction>(i);
        const auto outside = middle(readings.at(d, Side::Outside));
        const auto inside = middle(readings.at(d, Side::Inside));
        if (!outside || !inside || !plausible(readings.ring_mm, Side::Outside, *outside) ||
            !plausible(readings.ring_mm, Side::Inside, *inside)) {
            return std::nullopt;
        }
        // The wall offset cancels in the sum, and the scale in the weighted difference.
        scale[i] = (*outside + *inside) / both_nominal;
        offsets += (*outside * inside_nominal - *inside * outside_nominal) / both_nominal;
    }

    const double right_back = scale[static_cast<size_t>(Direction::RightBack)];
    const double left_back = scale[static_cast<size_t>(Direction::LeftBack)];
    Result r;
    r.skew = 2.0 * (right_back - left_back) / (right_back + left_back);
    r.scale_x = scale[static_cast<size_t>(Direction::LeftRight)];
    r.scale_y = scale[static_cast<size_t>(Direction::FrontBack)];
    r.mismatch = std::abs((right_back + left_back) - (r.scale_x + r.scale_y)) / 2.0;
    r.wall_offset_mm = offsets / static_cast<double>(kDirections);
    return r;
}

bool consistent(const Result& result) {
    return result.mismatch <= kMaxMismatch;
}

TurnedCheck compare_turned(const Result& normal, const Result& turned) {
    return {(normal.skew - turned.skew) / 2.0, (normal.skew + turned.skew) / 2.0};
}

} // namespace helix::skew_ring
